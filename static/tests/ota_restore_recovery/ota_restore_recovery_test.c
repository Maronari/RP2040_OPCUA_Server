#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ota/ota_state_v2.h"

typedef struct {
    uint8_t sectors[2][OTA_BOOT_STATE_V2_SECTOR_BYTES];
    ota_boot_state_v2_record_t current;
    unsigned int selected_sector;
} restore_fixture_t;

static void put16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8u);
}

static void put32(uint8_t *bytes, uint32_t value)
{
    for (unsigned int index = 0u; index < 4u; ++index)
    {
        bytes[index] = (uint8_t)(value >> (index * 8u));
    }
}

static void put_id(uint8_t destination[32], const char *text)
{
    memset(destination, 0, 32u);
    memcpy(destination, text, strlen(text));
}

static void make_manifest(uint8_t manifest[OTA_MANIFEST_BYTES], uint32_t version)
{
    memset(manifest, 0, OTA_MANIFEST_BYTES);
    memcpy(manifest, "RP2OTA06", 8u);
    put16(manifest + 8u, 1u);
    put16(manifest + 10u, OTA_MANIFEST_SIGNED_BYTES);
    put32(manifest + 12u, OTA_MANIFEST_BYTES);
    put32(manifest + 16u, 1u);
    put32(manifest + 20u, 7u);
    put32(manifest + 24u, 4096u);
    put32(manifest + 28u, version);
    put32(manifest + 32u, UINT32_C(0x10040000));
    put32(manifest + 36u, 1u);
    put32(manifest + 40u, 1u);
    put32(manifest + 44u, 1u);
    put_id(manifest + 48u, "reference");
    put_id(manifest + 80u, "basic");
    put_id(manifest + 112u, "base");
    manifest[144u] = 1u;
    manifest[256u + 31u] = 1u;
    manifest[288u + 31u] = 1u;
}

static ota_boot_state_v2_record_t make_restore_record(uint64_t generation)
{
    ota_boot_state_v2_record_t record;

    memset(&record, 0, sizeof(record));
    record.generation = generation;
    record.phase = OTA_BOOT_STATE_V2_PHASE_RESTORE;
    record.confirmed_version_floor = 5u;
    record.failure_reason = OTA_BOOT_STATE_V2_REASON_HEALTH_FAILED;
    record.policy_id = OTA_BOOT_STATE_V2_POLICY_ID;
    record.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED |
                           OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE |
                           OTA_BOOT_STATE_V2_PRESENCE_BACKUP;
    make_manifest(record.confirmed, 5u);
    make_manifest(record.candidate, 6u);
    memcpy(record.backup, record.confirmed, sizeof(record.backup));
    record.backup[256u + 31u] = 2u;
    return record;
}

static bool fixture_select(restore_fixture_t *fixture)
{
    const ota_boot_state_v2_select_t selection = ota_boot_state_v2_select_sectors(
        fixture->sectors[0], fixture->sectors[1], &fixture->current);

    if (selection == OTA_BOOT_STATE_V2_SELECT_FIRST)
    {
        fixture->selected_sector = 0u;
        return true;
    }
    if (selection == OTA_BOOT_STATE_V2_SELECT_SECOND)
    {
        fixture->selected_sector = 1u;
        return true;
    }
    return false;
}

static bool fixture_commit(restore_fixture_t *fixture,
                           const ota_boot_state_v2_record_t *next,
                           bool fail_write)
{
    uint8_t encoded[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    const unsigned int target = fixture->selected_sector ^ 1u;

    if (fail_write || !ota_boot_state_v2_encode_successor(&fixture->current, next, encoded))
    {
        return false;
    }
    memcpy(fixture->sectors[target], encoded, sizeof(encoded));
    return fixture_select(fixture);
}

static bool persist_restore_failure(restore_fixture_t *fixture, bool fail_write)
{
    ota_boot_state_v2_record_t marker = fixture->current;

    marker.generation++;
    marker.failure_reason = OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED;
    /* Mirrors bootloader_restore_confirmed: marker success never grants a
     * jump in the current boot. */
    (void)fixture_commit(fixture, &marker, fail_write);
    return false;
}

static bool startup_may_execute(const restore_fixture_t *fixture)
{
    return fixture->current.phase != OTA_BOOT_STATE_V2_PHASE_RESTORE ||
           fixture->current.failure_reason != OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED;
}

int main(void)
{
    restore_fixture_t fixture;
    ota_boot_state_v2_record_t initial = make_restore_record(1u);

    memset(&fixture, 0xff, sizeof(fixture));
    assert(ota_boot_state_v2_encode_successor(NULL, &initial, fixture.sectors[0]));
    assert(fixture_select(&fixture));
    assert(!persist_restore_failure(&fixture, false));
    assert(fixture.current.generation == 2u);
    assert(fixture.current.failure_reason == OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED);
    assert(!startup_may_execute(&fixture));

    memset(&fixture, 0xff, sizeof(fixture));
    assert(ota_boot_state_v2_encode_successor(NULL, &initial, fixture.sectors[0]));
    assert(fixture_select(&fixture));
    assert(!persist_restore_failure(&fixture, true));
    assert(fixture.current.generation == 1u);
    assert(fixture.current.failure_reason == OTA_BOOT_STATE_V2_REASON_HEALTH_FAILED);
    puts("ota restore recovery flow: PASS");
    return 0;
}
