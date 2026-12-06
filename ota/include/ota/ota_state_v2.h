/**
 * @file ota_state_v2.h
 * @brief Durable v0.6.0 OTA boot transaction record.
 *
 * Two independent 4 KiB Flash sectors hold this record.  A sector becomes
 * selectable only after its final 256-byte commit page has been programmed.
 * The writer must always program the inactive sector, read it back, then
 * program the commit page.  The types in this header contain no Flash I/O so
 * they are shared by the application and bootloader.
 */
#ifndef OTA_STATE_V2_H
#define OTA_STATE_V2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ota/ota_verifier.h"

enum {
    OTA_BOOT_STATE_V2_SECTOR_BYTES = 4096u,
    OTA_BOOT_STATE_V2_RECORD_BYTES = 1024u,
    OTA_BOOT_STATE_V2_COMMIT_OFFSET = 3840u,
    OTA_BOOT_STATE_V2_COMMIT_BYTES = 256u,
    OTA_BOOT_STATE_V2_POLICY_ID = 0x06000001u,
    OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED = 1u << 0,
    OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE = 1u << 1,
    OTA_BOOT_STATE_V2_PRESENCE_BACKUP = 1u << 2,
};

typedef enum {
    OTA_BOOT_STATE_V2_PHASE_CONFIRMED = 0u,
    OTA_BOOT_STATE_V2_PHASE_VERIFIED = 1u,
    OTA_BOOT_STATE_V2_PHASE_BACKUP = 2u,
    OTA_BOOT_STATE_V2_PHASE_INSTALL = 3u,
    OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED = 4u,
    OTA_BOOT_STATE_V2_PHASE_RESTORE = 5u,
} ota_boot_state_v2_phase_t;

typedef enum {
    OTA_BOOT_STATE_V2_REASON_NONE = 0u,
    OTA_BOOT_STATE_V2_REASON_MANIFEST_REQUIRED = 1u,
    OTA_BOOT_STATE_V2_REASON_MANIFEST_INVALID = 2u,
    OTA_BOOT_STATE_V2_REASON_UNKNOWN_KEY = 3u,
    OTA_BOOT_STATE_V2_REASON_SIGNATURE_INVALID = 4u,
    OTA_BOOT_STATE_V2_REASON_IMAGE_HASH_MISMATCH = 5u,
    OTA_BOOT_STATE_V2_REASON_INCOMPATIBLE = 6u,
    OTA_BOOT_STATE_V2_REASON_VERSION_REJECTED = 7u,
    OTA_BOOT_STATE_V2_REASON_STORAGE_ERROR = 8u,
    OTA_BOOT_STATE_V2_REASON_STATE_INVALID = 9u,
    OTA_BOOT_STATE_V2_REASON_BACKUP_INVALID = 10u,
    OTA_BOOT_STATE_V2_REASON_CANDIDATE_INVALID = 11u,
    OTA_BOOT_STATE_V2_REASON_HEALTH_TIMEOUT = 12u,
    OTA_BOOT_STATE_V2_REASON_HEALTH_FAILED = 13u,
    OTA_BOOT_STATE_V2_REASON_ALLOCATION_FAILED = 14u,
    OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED = 15u,
} ota_boot_state_v2_reason_t;

typedef enum {
    OTA_BOOT_STATE_V2_SELECT_NONE = 0,
    OTA_BOOT_STATE_V2_SELECT_FIRST = 1,
    OTA_BOOT_STATE_V2_SELECT_SECOND = 2,
    OTA_BOOT_STATE_V2_SELECT_CONFLICT = 3,
} ota_boot_state_v2_select_t;

typedef struct {
    uint64_t generation;
    uint32_t phase;
    uint32_t confirmed_version_floor;
    uint32_t failure_reason;
    uint32_t policy_id;
    uint32_t presence_bits;
    uint8_t confirmed[OTA_MANIFEST_BYTES];
    uint8_t candidate[OTA_MANIFEST_BYTES];
    uint8_t backup[OTA_MANIFEST_BYTES];
} ota_boot_state_v2_record_t;

bool ota_boot_state_v2_encode_sector(const ota_boot_state_v2_record_t *record,
                                     uint8_t sector[OTA_BOOT_STATE_V2_SECTOR_BYTES]);
bool ota_boot_state_v2_encode_record(const ota_boot_state_v2_record_t *record,
                                     uint8_t bytes[OTA_BOOT_STATE_V2_RECORD_BYTES]);
bool ota_boot_state_v2_encode_commit(const ota_boot_state_v2_record_t *record,
                                     const uint8_t record_bytes[OTA_BOOT_STATE_V2_RECORD_BYTES],
                                     uint8_t commit[OTA_BOOT_STATE_V2_COMMIT_BYTES]);
bool ota_boot_state_v2_encode_successor_record(
    const ota_boot_state_v2_record_t *current_or_null,
    const ota_boot_state_v2_record_t *next,
    uint8_t bytes[OTA_BOOT_STATE_V2_RECORD_BYTES]);
bool ota_boot_state_v2_decode_sector(const uint8_t *sector, size_t sector_bytes,
                                     ota_boot_state_v2_record_t *out_record);
ota_boot_state_v2_select_t ota_boot_state_v2_select_sectors(
    const uint8_t first[OTA_BOOT_STATE_V2_SECTOR_BYTES],
    const uint8_t second[OTA_BOOT_STATE_V2_SECTOR_BYTES],
    ota_boot_state_v2_record_t *out_record);
bool ota_boot_state_v2_encode_successor(const ota_boot_state_v2_record_t *current_or_null,
                                        const ota_boot_state_v2_record_t *next,
                                        uint8_t sector[OTA_BOOT_STATE_V2_SECTOR_BYTES]);
uint32_t ota_boot_state_v2_crc32(const uint8_t *bytes, size_t byte_count);

#endif
