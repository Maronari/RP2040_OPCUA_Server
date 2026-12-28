#include "ota/ota_state_v2.h"

#include <stdint.h>
#include "../fault_campaign/peak.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "check failed: %s at %s:%d\n", #expression, __FILE__, __LINE__); return false; \
} } while (0)

static void put16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8u);
}

static void put32(uint8_t *bytes, uint32_t value)
{
    for (uint32_t index = 0u; index < 4u; ++index)
        bytes[index] = (uint8_t)(value >> (index * 8u));
}

static void put_id(uint8_t destination[32], const char *text)
{
    const size_t length = strlen(text);
    memset(destination, 0, 32u);
    memcpy(destination, text, length);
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
    put32(manifest + 40u, 10u);
    put32(manifest + 44u, 1u);
    put_id(manifest + 48u, "waveshare_core2350b_16m8m");
    put_id(manifest + 80u, "firmware.1");
    put_id(manifest + 112u, "base");
    manifest[144u] = 0x5au;
    manifest[256u + 31u] = 1u;
    manifest[288u + 31u] = 1u;
}

static ota_boot_state_v2_record_t make_record(ota_boot_state_v2_phase_t phase, uint64_t generation)
{
    ota_boot_state_v2_record_t record;
    memset(&record, 0, sizeof(record));
    record.generation = generation;
    record.phase = phase;
    record.confirmed_version_floor = 5u;
    record.policy_id = OTA_BOOT_STATE_V2_POLICY_ID;
    record.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED;
    make_manifest(record.confirmed, 5u);
    if (phase != OTA_BOOT_STATE_V2_PHASE_CONFIRMED) {
        record.presence_bits |= OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE;
        make_manifest(record.candidate, 6u);
    }
    if (phase >= OTA_BOOT_STATE_V2_PHASE_INSTALL) {
        record.presence_bits |= OTA_BOOT_STATE_V2_PRESENCE_BACKUP;
        memcpy(record.backup, record.confirmed, OTA_MANIFEST_BYTES);
        record.backup[256u + 31u] = 2u;
    }
    return record;
}

static bool selected_first(const uint8_t first[OTA_BOOT_STATE_V2_SECTOR_BYTES],
                           const uint8_t second[OTA_BOOT_STATE_V2_SECTOR_BYTES], uint64_t generation)
{
    ota_boot_state_v2_record_t selected;
    return ota_boot_state_v2_select_sectors(first, second, &selected) ==
               OTA_BOOT_STATE_V2_SELECT_FIRST && selected.generation == generation;
}

static bool test_round_trip_and_conflict(void)
{
    uint8_t first[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    uint8_t second[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    ota_boot_state_v2_record_t first_record = make_record(OTA_BOOT_STATE_V2_PHASE_CONFIRMED, 1u);
    ota_boot_state_v2_record_t second_record = make_record(OTA_BOOT_STATE_V2_PHASE_VERIFIED, 2u);
    ota_boot_state_v2_record_t decoded;

    CHECK(ota_boot_state_v2_encode_sector(&first_record, first));
    CHECK(ota_boot_state_v2_decode_sector(first, sizeof(first), &decoded));
    CHECK(memcmp(&decoded, &first_record, sizeof(decoded)) == 0);
    CHECK(ota_boot_state_v2_encode_successor(&first_record, &second_record, second));
    CHECK(ota_boot_state_v2_select_sectors(first, second, &decoded) == OTA_BOOT_STATE_V2_SELECT_SECOND);
    CHECK(decoded.generation == 2u);
    memcpy(first, second, sizeof(first));
    first[24u] ^= 1u;
    CHECK(ota_boot_state_v2_select_sectors(first, second, &decoded) == OTA_BOOT_STATE_V2_SELECT_SECOND);
    CHECK(!ota_boot_state_v2_encode_successor(&second_record, &second_record, first));
    return true;
}

static bool test_torn_successor_leaves_old_selected(void)
{
    uint8_t old_sector[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    uint8_t new_sector[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    uint8_t interrupted[OTA_BOOT_STATE_V2_SECTOR_BYTES];
    const ota_boot_state_v2_record_t old_record = make_record(OTA_BOOT_STATE_V2_PHASE_CONFIRMED, 1u);
    const ota_boot_state_v2_record_t new_record = make_record(OTA_BOOT_STATE_V2_PHASE_VERIFIED, 2u);

    CHECK(ota_boot_state_v2_encode_sector(&old_record, old_sector));
    CHECK(ota_boot_state_v2_encode_successor(&old_record, &new_record, new_sector));
    for (size_t written = 0u; written < OTA_BOOT_STATE_V2_COMMIT_OFFSET + OTA_BOOT_STATE_V2_COMMIT_BYTES; ++written) {
        memset(interrupted, 0xff, sizeof(interrupted));
        memcpy(interrupted, new_sector, written);
        CHECK(selected_first(old_sector, interrupted, 1u));
    }
    memcpy(interrupted, new_sector, sizeof(interrupted));
    CHECK(ota_boot_state_v2_select_sectors(old_sector, interrupted, NULL) == OTA_BOOT_STATE_V2_SELECT_SECOND);
    return true;
}

static bool run_checks(void)
{
    CHECK(ota_boot_state_v2_crc32((const uint8_t *)"123456789", 9u) == UINT32_C(0xcbf43926));
    CHECK(test_round_trip_and_conflict());
    CHECK(test_torn_successor_leaves_old_selected());
    return true;
}

int main(void)
{
    if (!run_checks())
        return 1;
    t6_evidence("metadata",
           (unsigned)(OTA_BOOT_STATE_V2_COMMIT_OFFSET + OTA_BOOT_STATE_V2_COMMIT_BYTES),
           (unsigned)(3u * OTA_BOOT_STATE_V2_SECTOR_BYTES));
    puts("ota_state_v2: PASS");
    return 0;
}
