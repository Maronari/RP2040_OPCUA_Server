/*
 * Runs the production loader state machine (extracted from bootloader/main.c
 * by test_bootloader_recovery.py) over simulated Flash, with the real v2 state
 * codec. Faults: a state commit that finishes late, one that reports an error
 * after it became durable, one that never becomes durable, and an exhausted
 * transaction budget. After every fault the board must end in an application
 * or in a stop that the stored state justifies, within a bounded reset count.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ota/ota_state_v2.h"
#include "ota/ota_verifier.h"

#define CHECK(condition) \
    do { if (!(condition)) { fprintf(stderr, "FAIL %d: %s (%s)\n", __LINE__, #condition, g_case); exit(1); } } while (0)

enum { SECTOR = 4096, PAYLOAD = 2 * SECTOR, BANK = PAYLOAD + SECTOR, VERSION_OLD = 5, VERSION_NEW = 6 };
static uint8_t g_flash[3 * BANK];
static const char *g_case = "";

#define OTA_LAYOUT_FLASH_XIP_BASE ((uintptr_t)g_flash)
#define OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES ((uint32_t)SECTOR)
#define OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES 256u
#define OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES ((uint32_t)PAYLOAD)
#define OTA_LAYOUT_BANK_A_OFFSET_BYTES 0u
#define OTA_LAYOUT_BANK_B_OFFSET_BYTES ((uint32_t)BANK)
#define OTA_LAYOUT_BANK_C_OFFSET_BYTES ((uint32_t)(2 * BANK))
#define OTA_LAYOUT_BANK_A_ORIGIN ((uintptr_t)g_flash)
#define OTA_LAYOUT_BANK_B_ORIGIN ((uintptr_t)g_flash + BANK)
#define OTA_LAYOUT_BANK_C_ORIGIN ((uintptr_t)g_flash + 2 * BANK)
#define OTA_LAYOUT_BANK_A_MANIFEST_OFFSET_BYTES ((uint32_t)PAYLOAD)
#define OTA_LAYOUT_BANK_B_MANIFEST_OFFSET_BYTES ((uint32_t)(BANK + PAYLOAD))
#define OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES ((uint32_t)(2 * BANK + PAYLOAD))

typedef enum { OTA_FLASH_STATUS_OK, OTA_FLASH_STATUS_ERROR } ota_flash_status_t;

/* ---- faults, by the index of the state write in the whole scenario ---- */
typedef enum { FAULT_NONE, FAULT_LATE, FAULT_ERROR_AFTER_DURABLE, FAULT_NOT_DURABLE,
               FAULT_BUDGET, FAULT_ALL_WRITES } fault_t;
static fault_t g_fault;
static unsigned g_fault_at;
static unsigned g_state_writes;
static uint64_t g_now_us;
static uint8_t g_state[2][OTA_BOOT_STATE_V2_SECTOR_BYTES];

#ifdef T6_SIGNED_CUTS
#if defined(PICO_ON_DEVICE) || defined(__arm__) || defined(__thumb__) || defined(__riscv)
#error "Signed fault campaign requires a native host"
#endif
#include <setjmp.h>
#include "signed_banks.h"
static jmp_buf t6_reset;
static unsigned t6_cut_at, t6_written, t6_copy_at, t6_copies;
static ota_verifier_policy_t t6_policy;
#endif

#ifdef WATCHDOG_RECOVERY_TEST
/* The combined application/loader harness supplies an independent timer. */
static void advance_us(uint32_t us);
#else
static uint64_t g_watchdog_fed_us;
static void advance_us(uint32_t us) { g_now_us += us; }
static uint64_t time_us_64(void) { return g_now_us; }
static void watchdog_update(void) { g_watchdog_fed_us = g_now_us; }
static void watchdog_enable(uint32_t delay_ms, bool pause) { (void)delay_ms; (void)pause; watchdog_update(); }
#endif

static int state_select(ota_boot_state_v2_record_t *out)
{
    const ota_boot_state_v2_select_t selected = ota_boot_state_v2_select_sectors(g_state[0], g_state[1], out);
    return selected == OTA_BOOT_STATE_V2_SELECT_FIRST ? 0 : selected == OTA_BOOT_STATE_V2_SELECT_SECOND ? 1 : -1;
}

static bool ota_flash_read_boot_state_v2(ota_boot_state_v2_record_t *out) { return state_select(out) >= 0; }

static bool ota_flash_read_boot_state_v2_predecessor(const ota_boot_state_v2_record_t *current,
                                                     ota_boot_state_v2_record_t *out)
{
    for (unsigned index = 0u; index < 2u; ++index)
    {
        if (ota_boot_state_v2_decode_sector(g_state[index], sizeof(g_state[0]), out) &&
            out->generation + 1u == current->generation)
        {
            return true;
        }
    }
    return false;
}

static ota_flash_status_t ota_flash_write_boot_state_v2(const ota_boot_state_v2_record_t *current,
                                                        const ota_boot_state_v2_record_t *next)
{
    uint8_t encoded[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    ota_boot_state_v2_record_t selected;
    const int index = state_select(&selected);
    const bool hit = ++g_state_writes == g_fault_at;

    CHECK(index >= 0);
    /* As ota_flash.c: a caller holding an older state than Flash is refused
     * before the erase; a write that fails later has erased the other sector. */
    if (selected.generation != current->generation || !ota_boot_state_v2_encode_successor(current, next, encoded))
    {
        return OTA_FLASH_STATUS_ERROR;
    }
    if (g_fault == FAULT_ALL_WRITES || (hit && g_fault == FAULT_NOT_DURABLE))
    {
        memset(g_state[index ^ 1], 0xff, sizeof(g_state[0]));
        return OTA_FLASH_STATUS_ERROR;
    }
#ifdef T6_SIGNED_CUTS
    if (t6_cut_at && g_state_writes == t6_cut_at) {
        memset(g_state[index ^ 1], 0xff, sizeof(encoded));
        memcpy(g_state[index ^ 1], encoded, t6_written);
        longjmp(t6_reset, 1);
    }
#endif
    memcpy(g_state[index ^ 1], encoded, sizeof(encoded));
    advance_us(50000u);
    if (hit && g_fault == FAULT_LATE)
    {
        advance_us(3000000u); /* past the 2 s checkpoint, before the 4 s watchdog */
    }
    if (hit && g_fault == FAULT_BUDGET)
    {
        advance_us(651000000u);
    }
    return hit && g_fault == FAULT_ERROR_AFTER_DURABLE ? OTA_FLASH_STATUS_ERROR : OTA_FLASH_STATUS_OK;
}

static ota_flash_status_t ota_flash_copy_sector(uint32_t source, uint32_t destination, uint8_t *page, size_t size)
{
    (void)page;
    (void)size;
#ifdef T6_SIGNED_CUTS
    if (t6_copy_at && ++t6_copies == t6_copy_at) {
        memset(g_flash + destination, 0xff, SECTOR);
        memcpy(g_flash + destination, g_flash + source, t6_written);
        longjmp(t6_reset, 1);
    }
#endif
    memcpy(g_flash + destination, g_flash + source, SECTOR);
    advance_us(40000u);
    return OTA_FLASH_STATUS_OK;
}

static uint32_t version_of(const uint8_t *manifest) { return manifest[28]; }

#ifndef T6_SIGNED_CUTS
ota_verify_result_t ota_verify_candidate(const ota_verifier_policy_t *policy, const uint8_t *manifest,
                                         size_t manifest_size, ota_image_reader_fn reader, void *context,
                                         uint32_t available, ota_verified_candidate_snapshot_t *out)
{
    uint8_t block[256];

    (void)manifest_size;
    memset(out, 0, sizeof(*out));
    if (version_of(manifest) < policy->confirmed_version_floor)
    {
        return OTA_VERIFY_MANIFEST_INVALID;
    }
    for (uint32_t offset = 0u; offset < available; offset += sizeof(block))
    {
        advance_us(1000u);
        if (!reader(context, offset, block, sizeof(block)) || block[0] != version_of(manifest) ||
            memcmp(block, block + 1u, sizeof(block) - 1u) != 0)
        {
            return OTA_VERIFY_MANIFEST_INVALID;
        }
    }
    out->authenticated.content_identity[0] = (uint8_t)version_of(manifest);
    out->image_crc32 = version_of(manifest);
    return OTA_VERIFY_OK;
}

#endif
#include "bootloader_state_machine.inc"

/* ---- scenarios ---- */
#ifdef T6_SIGNED_CUTS
static void make_manifest(uint8_t manifest[OTA_MANIFEST_BYTES], uint32_t version)
{
    CHECK(version == VERSION_OLD || version == VERSION_NEW);
    memcpy(manifest, version == VERSION_OLD ? t6_version_5 : t6_version_6, OTA_MANIFEST_BYTES);
}
#else
static void put32(uint8_t *bytes, uint32_t value)
{
    for (unsigned index = 0u; index < 4u; ++index)
    {
        bytes[index] = (uint8_t)(value >> (index * 8u));
    }
}

static void make_manifest(uint8_t manifest[OTA_MANIFEST_BYTES], uint32_t version)
{
    memset(manifest, 0, OTA_MANIFEST_BYTES);
    memcpy(manifest, "RP2OTA06", 8u);
    manifest[8] = 1u;
    manifest[10] = (uint8_t)OTA_MANIFEST_SIGNED_BYTES;
    manifest[11] = (uint8_t)(OTA_MANIFEST_SIGNED_BYTES >> 8u);
    put32(manifest + 12u, OTA_MANIFEST_BYTES);
    put32(manifest + 16u, 1u);
    put32(manifest + 20u, 7u);
    put32(manifest + 24u, SECTOR);
    put32(manifest + 28u, version);
    put32(manifest + 32u, UINT32_C(0x10040000));
    put32(manifest + 36u, 1u);
    put32(manifest + 40u, 1u);
    put32(manifest + 44u, 1u);
    strcpy((char *)manifest + 48u, "reference");
    strcpy((char *)manifest + 80u, "basic");
    strcpy((char *)manifest + 112u, "base");
    manifest[144u] = 1u;
    manifest[256u + 31u] = 1u;
    manifest[288u + 31u] = 1u;
}

#endif
static void put_bank(uint32_t offset, uint32_t version)
{
    memset(g_flash + offset, 0xff, BANK);
    if (version != 0u)
    {
        memset(g_flash + offset, (int)version, SECTOR);
        make_manifest(g_flash + offset + PAYLOAD, version);
    }
}

/* Device state right after ActivateFirmwareUpdate, or a later phase. */
static void prepare(ota_boot_state_v2_phase_t phase)
{
    ota_boot_state_v2_record_t record;
    ota_boot_state_v2_record_t next;
    uint8_t encoded[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    const bool has_backup = phase == OTA_BOOT_STATE_V2_PHASE_INSTALL ||
                            phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED;

    memset(g_state, 0xff, sizeof(g_state));
    memset(&record, 0, sizeof(record));
    record.generation = 1u;
    record.phase = has_backup ? phase : OTA_BOOT_STATE_V2_PHASE_VERIFIED;
    record.confirmed_version_floor = VERSION_OLD;
    record.policy_id = OTA_BOOT_STATE_V2_POLICY_ID;
    record.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED | OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE |
                           (has_backup ? OTA_BOOT_STATE_V2_PRESENCE_BACKUP : 0u);
    make_manifest(record.confirmed, VERSION_OLD);
    make_manifest(record.candidate, VERSION_NEW);
    if (has_backup)
    {
        memcpy(record.backup, record.confirmed, sizeof(record.backup));
    }
    CHECK(ota_boot_state_v2_encode_successor(NULL, &record, encoded));
    memcpy(g_state[0], encoded, sizeof(encoded));
    if (phase == OTA_BOOT_STATE_V2_PHASE_BACKUP)
    {
        next = record;
        next.generation = 2u;
        next.phase = OTA_BOOT_STATE_V2_PHASE_BACKUP;
        CHECK(ota_boot_state_v2_encode_successor(&record, &next, encoded));
        memcpy(g_state[1], encoded, sizeof(encoded));
    }
    put_bank(OTA_LAYOUT_BANK_A_OFFSET_BYTES, phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED ? VERSION_NEW : VERSION_OLD);
    put_bank(OTA_LAYOUT_BANK_B_OFFSET_BYTES, has_backup ? VERSION_OLD : 0u);
    put_bank(OTA_LAYOUT_BANK_C_OFFSET_BYTES, VERSION_NEW);
    g_state_writes = 0u;
    g_now_us = 1000000u;
}

#ifndef WATCHDOG_RECOVERY_TEST
/* The boot decision of main(): returns the started version, or 0 for a stop. */
static uint32_t run_board(ota_boot_state_v2_record_t *stored)
{
#ifdef T6_SIGNED_CUTS
    const ota_verifier_policy_t policy = t6_policy;
#else
    const ota_verifier_policy_t policy = {0};
#endif
    bool watchdog_reset = false;

    for (unsigned resets = 0u; resets < 4u; ++resets)
    {
        ota_boot_state_v2_record_t state;
        uint64_t generation;

        CHECK(ota_flash_read_boot_state_v2(&state) && bootloader_arm_transaction_watchdog());
        generation = state.generation;
        if (bootloader_run_boot_state(&state, &policy, watchdog_reset))
        {
            CHECK(ota_flash_read_boot_state_v2(stored));
            CHECK(memcmp(stored, &state, sizeof(state)) == 0);
            CHECK(stored->phase != OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED || g_bootloader_launch_candidate_crc32_valid);
            CHECK(version_of(g_flash + PAYLOAD) == g_flash[0]); /* Bank A is one complete image */
            return g_flash[0];
        }
        CHECK(ota_flash_read_boot_state_v2(stored));
        if (!bootloader_reset_can_recover(generation))
        {
            return 0u;
        }
        watchdog_reset = true;
    }
    CHECK(!"unbounded resets");
    return 0u;
}

static void test_no_fault(void)
{
    ota_boot_state_v2_record_t stored;

    g_case = "no fault";
    g_fault = FAULT_NONE;
    prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    CHECK(run_board(&stored) == VERSION_NEW && stored.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED);
    CHECK(g_state_writes == 3u); /* backup stamp, INSTALL, LAUNCH_CONSUMED */
    prepare(OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED);
    CHECK(run_board(&stored) == VERSION_OLD && stored.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED);
    CHECK(g_state_writes == 2u); /* RESTORE, CONFIRMED */
}

static void test_faults(void)
{
    static const struct { fault_t fault; const char *name; } faults[] = {
        {FAULT_LATE, "late commit"}, {FAULT_ERROR_AFTER_DURABLE, "error after durable"},
        {FAULT_BUDGET, "budget exhausted"}, {FAULT_NOT_DURABLE, "not durable"}};
    static const struct { ota_boot_state_v2_phase_t phase; unsigned writes; } starts[] = {
        {OTA_BOOT_STATE_V2_PHASE_BACKUP, 3u}, {OTA_BOOT_STATE_V2_PHASE_INSTALL, 2u},
        {OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED, 2u}};
    static char name[96];
    unsigned stops = 0u;

    for (size_t f = 0u; f < sizeof(faults) / sizeof(faults[0]); ++f)
    {
        for (size_t s = 0u; s < sizeof(starts) / sizeof(starts[0]); ++s)
        {
            for (unsigned at = 1u; at <= starts[s].writes; ++at)
            {
                ota_boot_state_v2_record_t stored;
                uint32_t started;

                (void)snprintf(name, sizeof(name), "%s, start phase %u, state write %u", faults[f].name,
                               (unsigned)starts[s].phase, at);
                g_case = name;
                g_fault = faults[f].fault;
                g_fault_at = at;
                prepare(starts[s].phase);
                started = run_board(&stored);
                printf("  %-58s -> %s %u, stored phase %u\n", name, started ? "starts" : "stops", (unsigned)started,
                       (unsigned)stored.phase);
                if (faults[f].fault == FAULT_LATE)
                {
                    CHECK(started != 0u); /* a slow commit never costs availability */
                }
                if (started == 0u)
                {
                    /* Allowed stops: nothing newer was stored, or RESTORE. A
                     * power cycle then continues from the stored state. */
                    ++stops;
                    CHECK(stored.phase == OTA_BOOT_STATE_V2_PHASE_RESTORE || faults[f].fault == FAULT_NOT_DURABLE);
                    g_fault = FAULT_NONE;
                    if (stored.failure_reason != OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED)
                    {
                        CHECK(run_board(&stored) != 0u);
                    }
                }
            }
        }
    }
    CHECK(stops > 0u);
}

static void test_permanent_write_failure_stops(void)
{
    ota_boot_state_v2_record_t stored;

    g_case = "every state write fails";
    g_fault = FAULT_ALL_WRITES;
    prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    CHECK(run_board(&stored) == 0u);
    prepare(OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED);
    CHECK(run_board(&stored) == 0u);
    g_fault = FAULT_NONE;
}

#ifdef T6_SIGNED_CUTS
#include "../fault_campaign/signed_cuts.inc"
#else
int main(void)
{
    test_no_fault();
    test_faults();
    test_permanent_write_failure_stops();
    puts("bootloader recovery: PASS");
    return 0;
}
#endif
#endif
