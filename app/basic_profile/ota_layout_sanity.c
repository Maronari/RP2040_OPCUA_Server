/**
 * @file
 * @brief Compile-time-only `_Static_assert` battery validating the
 *        generated OTA Flash-layout geometry (`ota_layout.h`, produced by
 *        `ota/cmake/ota_layout.cmake` from `PICO_FLASH_SIZE_BYTES`).
 *
 * Checks, for the concrete build configuration: every region's size is
 * Flash-erase-block aligned; every region's offset is erase-block aligned;
 * every region's computed XIP origin matches `FLASH_XIP_BASE + offset`;
 * regions do not overlap and appear in the expected order (bootloader,
 * Bank A, Bank B, Bank C, maintenance journal, history, config slots x2, security
 * identity slots x2, security trust slots x2, security state, OTA state);
 * the reference target's geometry constants have not silently drifted; the
 * layout exactly covers the configured Flash size with no gap or overrun;
 * and `ota_state_record_t` fits within its reserved region. Produces no
 * runtime code — a build failure here means the generated layout is
 * internally inconsistent before any firmware image is even linked.
 */

#include "ota_layout.h"
#include "ota/ota_state.h"
#include "drivers/audit_journal_backend.h"

_Static_assert(OTA_LAYOUT_BOOTLOADER_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Bootloader region must be erase aligned");
_Static_assert(OTA_LAYOUT_BANK_A_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Bank A must be erase aligned");
_Static_assert(OTA_LAYOUT_BANK_B_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Bank B must be erase aligned");
_Static_assert(OTA_LAYOUT_MAINTENANCE_JOURNAL_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Maintenance journal must be erase aligned");
_Static_assert(OTA_LAYOUT_HISTORY_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "History region must be erase aligned");
_Static_assert(OTA_LAYOUT_CONFIG_SLOT_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Config slots must be erase aligned");
_Static_assert(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Security identity slots must be erase aligned");
_Static_assert(OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Security trust slots must be erase aligned");
_Static_assert(OTA_LAYOUT_SECURITY_STATE_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "Security state region must be erase aligned");
_Static_assert(OTA_LAYOUT_STATE_SIZE_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES == 0u,
               "State region must be erase aligned");
_Static_assert(OTA_LAYOUT_BANK_A_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_BANK_A_OFFSET_BYTES),
               "Bank A origin/offset mismatch");
_Static_assert(OTA_LAYOUT_BANK_B_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_BANK_B_OFFSET_BYTES),
               "Bank B origin/offset mismatch");
_Static_assert(OTA_LAYOUT_MAINTENANCE_JOURNAL_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_MAINTENANCE_JOURNAL_OFFSET_BYTES),
               "Maintenance journal origin/offset mismatch");
_Static_assert(OTA_LAYOUT_HISTORY_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_HISTORY_OFFSET_BYTES),
               "History origin/offset mismatch");
_Static_assert(OTA_LAYOUT_BANK_A_OFFSET_BYTES == 0x040000u &&
                   OTA_LAYOUT_BANK_A_SIZE_BYTES == 0x508000u &&
                   OTA_LAYOUT_BANK_B_OFFSET_BYTES == 0x548000u &&
                   OTA_LAYOUT_BANK_B_SIZE_BYTES == 0x508000u &&
                   OTA_LAYOUT_BANK_C_OFFSET_BYTES == 0xA50000u &&
                   OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES == 0x507000u &&
                   OTA_LAYOUT_MAINTENANCE_JOURNAL_OFFSET_BYTES == 0xF58000u &&
                   OTA_LAYOUT_MAINTENANCE_JOURNAL_SIZE_BYTES == 0x8000u &&
                   OTA_LAYOUT_HISTORY_OFFSET_BYTES == 0xF60000u &&
                   OTA_LAYOUT_HISTORY_SIZE_BYTES == 0x20000u,
               "Reference Flash bank/journal/history geometry changed");
_Static_assert(OTA_LAYOUT_BANK_A_MANIFEST_OFFSET_BYTES == 0x547000u &&
                   OTA_LAYOUT_BANK_B_MANIFEST_OFFSET_BYTES == 0xA4F000u &&
                   OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES == 0xF57000u &&
                   OTA_LAYOUT_BANK_MANIFEST_SIZE_BYTES == OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES,
               "Signed manifests must each occupy the last sector of their bank");
_Static_assert(OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES == 0xFF0000u &&
                   OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES == 0xFF1000u,
               "Persistent OTA transaction sectors must stay at their frozen offsets");
#define OTA_LAYOUT_END(_offset, _size) ((_offset) + (_size))
#define OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(_name) \
    _Static_assert((_name##_OFFSET_BYTES % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES) == 0u, \
                   #_name " offset must be erase aligned")
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_BOOTLOADER);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_BANK_A);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_BANK_B);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_MAINTENANCE_JOURNAL);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_HISTORY);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_CONFIG_SLOT_0);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_CONFIG_SLOT_1);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_0);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_1);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_SECURITY_TRUST_SLOT_0);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_SECURITY_TRUST_SLOT_1);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_SECURITY_STATE);
OTA_LAYOUT_ASSERT_OFFSET_ALIGNED(OTA_LAYOUT_STATE);
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_BOOTLOADER_OFFSET_BYTES, OTA_LAYOUT_BOOTLOADER_SIZE_BYTES) <=
                   OTA_LAYOUT_BANK_A_OFFSET_BYTES,
               "Bootloader overlaps Bank A");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_BANK_A_OFFSET_BYTES, OTA_LAYOUT_BANK_A_SIZE_BYTES) <=
                   OTA_LAYOUT_BANK_B_OFFSET_BYTES,
               "Bank A overlaps Bank B");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_BANK_B_OFFSET_BYTES, OTA_LAYOUT_BANK_B_SIZE_BYTES) ==
                   OTA_LAYOUT_BANK_C_OFFSET_BYTES,
               "Bank B must end at Bank C");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_BANK_C_OFFSET_BYTES, OTA_LAYOUT_BANK_C_SIZE_BYTES) ==
                   OTA_LAYOUT_MAINTENANCE_JOURNAL_OFFSET_BYTES,
               "Bank C overlaps maintenance journal");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_MAINTENANCE_JOURNAL_OFFSET_BYTES,
                             OTA_LAYOUT_MAINTENANCE_JOURNAL_SIZE_BYTES) <=
                   OTA_LAYOUT_HISTORY_OFFSET_BYTES,
               "Maintenance journal overlaps history");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_HISTORY_OFFSET_BYTES, OTA_LAYOUT_HISTORY_SIZE_BYTES) <=
                   OTA_LAYOUT_CONFIG_SLOT_0_OFFSET_BYTES,
               "History overlaps configuration");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_CONFIG_SLOT_0_OFFSET_BYTES, OTA_LAYOUT_CONFIG_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_CONFIG_SLOT_1_OFFSET_BYTES,
               "Configuration slots overlap");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_CONFIG_SLOT_1_OFFSET_BYTES, OTA_LAYOUT_CONFIG_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_SECURITY_IDENTITY_SLOT_0_OFFSET_BYTES,
               "Configuration overlaps identity");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_0_OFFSET_BYTES,
                             OTA_LAYOUT_SECURITY_IDENTITY_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_SECURITY_IDENTITY_SLOT_1_OFFSET_BYTES,
               "Identity slots overlap");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_1_OFFSET_BYTES,
                             OTA_LAYOUT_SECURITY_IDENTITY_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_SECURITY_TRUST_SLOT_0_OFFSET_BYTES,
               "Identity overlaps trust");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_SECURITY_TRUST_SLOT_0_OFFSET_BYTES,
                             OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES,
               "Trust slots overlap");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES,
                             OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES) <=
                   OTA_LAYOUT_SECURITY_STATE_OFFSET_BYTES,
               "Trust overlaps security state");
_Static_assert(OTA_LAYOUT_END(OTA_LAYOUT_SECURITY_STATE_OFFSET_BYTES,
                             OTA_LAYOUT_SECURITY_STATE_SIZE_BYTES) <=
                   OTA_LAYOUT_STATE_OFFSET_BYTES,
               "Security state overlaps OTA state");
_Static_assert(OTA_LAYOUT_CONFIG_SLOT_0_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_CONFIG_SLOT_0_OFFSET_BYTES),
               "Config slot 0 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_CONFIG_SLOT_1_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_CONFIG_SLOT_1_OFFSET_BYTES),
               "Config slot 1 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_0_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_SECURITY_IDENTITY_SLOT_0_OFFSET_BYTES),
               "Security identity slot 0 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_SECURITY_IDENTITY_SLOT_1_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_SECURITY_IDENTITY_SLOT_1_OFFSET_BYTES),
               "Security identity slot 1 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_SECURITY_TRUST_SLOT_0_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_SECURITY_TRUST_SLOT_0_OFFSET_BYTES),
               "Security trust slot 0 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES),
               "Security trust slot 1 origin/offset mismatch");
_Static_assert(OTA_LAYOUT_SECURITY_STATE_ORIGIN ==
                   (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_SECURITY_STATE_OFFSET_BYTES),
               "Security state origin/offset mismatch");
_Static_assert(OTA_LAYOUT_STATE_ORIGIN == (OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_STATE_OFFSET_BYTES),
               "State origin/offset mismatch");
_Static_assert((OTA_LAYOUT_STATE_OFFSET_BYTES + OTA_LAYOUT_STATE_SIZE_BYTES) == OTA_LAYOUT_FLASH_TOTAL_SIZE_BYTES,
               "OTA layout must span the configured flash size exactly");
_Static_assert(OTA_LAYOUT_SECURITY_STORE_SIZE_BYTES >= sizeof(uint32_t),
               "Legacy security store region must remain available during migration");
_Static_assert(sizeof(ota_state_record_t) <= OTA_LAYOUT_STATE_SIZE_BYTES,
               "OTA state record must fit into the reserved state region");
/* v0.6.1 audit journal (docs/releases/v0.6.1-audit-journal-design.md D1):
 * exactly trust slot 1, after the security transaction region (identity
 * slot 1 + trust slot 0) and before the security-state region. */
_Static_assert(AUDIT_JOURNAL_REGION_SIZE == OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES,
               "Audit journal must fill trust slot 1 exactly");
_Static_assert(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES >=
                   OTA_LAYOUT_SECURITY_TRUST_SLOT_0_OFFSET_BYTES + OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES,
               "Audit journal overlaps the security transaction region");
_Static_assert(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES == 0xFD0000u,
               "Reference audit journal offset changed");
