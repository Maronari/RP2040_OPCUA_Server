#include "peak.h"

/* Included only by the native loader harness linked to the real verifier.
 * Flash persists. Clear loader RAM before entering the next simulated boot. */
static void t6_cold_reset(void)
{
    memset(&g_bootloader_transaction_watchdog, 0, sizeof(g_bootloader_transaction_watchdog));
    memset(g_bootloader_copy_page, 0, sizeof(g_bootloader_copy_page));
    g_bootloader_launch_candidate_crc32_valid = false;
    g_bootloader_launch_candidate_crc32 = 0;
    g_now_us = 1000000u;
    g_watchdog_fed_us = 0;
    g_state_writes = t6_copies = t6_copy_at = t6_cut_at = 0;
}

static void t6_interrupt(bool restore, unsigned state_write, unsigned copy, unsigned bytes)
{
    ota_boot_state_v2_record_t stored;
    t6_cold_reset();
    prepare(restore ? OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED : OTA_BOOT_STATE_V2_PHASE_BACKUP);
    t6_cut_at = state_write;
    t6_copy_at = copy;
    t6_written = bytes;
    if (setjmp(t6_reset) == 0) {
        (void)run_board(&stored);
        CHECK(false);
    }
    t6_cold_reset();
    CHECK(ota_flash_read_boot_state_v2(&stored));
    /* A cold boot after BACKUP may retain the staged descriptor in
     * VERIFIED. INSTALL or a consumed attempt must restore the old image. */
    const bool backup = stored.phase == OTA_BOOT_STATE_V2_PHASE_BACKUP;
    CHECK(run_board(&stored) == VERSION_OLD);
    CHECK(stored.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED ||
          (backup && stored.phase == OTA_BOOT_STATE_V2_PHASE_VERIFIED));
    CHECK(stored.confirmed_version_floor == VERSION_OLD);
    CHECK(!memcmp(stored.confirmed, t6_version_5, OTA_MANIFEST_BYTES));
    CHECK(!memcmp(g_flash + PAYLOAD, t6_version_5, OTA_MANIFEST_BYTES));
    for (unsigned i = 0; i < SECTOR; ++i)
        CHECK(g_flash[i] == VERSION_OLD);
}

/* Use the application's descriptor construction with a simulated write.
 * Watchdog/health permission to enter confirmation is tested separately. */
static void t6_confirm_cut(unsigned bytes)
{
    ota_boot_state_v2_record_t launched, stored;
    t6_cold_reset();
    prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    CHECK(run_board(&launched) == VERSION_NEW);
    CHECK(launched.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED);
    const ota_boot_state_v2_record_t *current = &launched;
#include "confirmation.inc"
    t6_cut_at = g_state_writes + 1u;
    t6_written = bytes;
    if (setjmp(t6_reset) == 0) {
        (void)ota_flash_write_boot_state_v2(current, &confirmed);
        CHECK(false);
    }
    t6_cold_reset();
    const unsigned expected = bytes == SECTOR ? VERSION_NEW : VERSION_OLD;
    CHECK(run_board(&stored) == expected);
    CHECK(stored.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED);
    CHECK(stored.confirmed_version_floor == expected);
    CHECK(!memcmp(stored.confirmed, expected == VERSION_NEW ? t6_version_6 : t6_version_5,
                  OTA_MANIFEST_BYTES));
}

void t6_signed_power_cuts(const ota_verifier_policy_t *policy)
{
    t6_policy = *policy;
    memcpy(t6_policy.public_key_sec1[0], t6_public, sizeof(t6_public));
    test_no_fault();
    test_faults();
    test_permanent_write_failure_stops();
    g_case = "reject damaged signed bank";
    ota_boot_state_v2_record_t stored;
    t6_cold_reset();
    prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    g_flash[SECTOR - 1] ^= 1u;
    CHECK(run_board(&stored) == 0u);
    t6_cold_reset();
    prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    g_flash[OTA_LAYOUT_BANK_C_OFFSET_BYTES + 31] ^= 1u;
    CHECK(run_board(&stored) == VERSION_OLD);
    g_case = "signed power loss";
    unsigned cases = 0;
    const unsigned lengths[] = {0, 1, 255, 256, 3840, 3841, 4095, 4096};
    for (unsigned restore = 0; restore < 2; ++restore) {
        for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
            for (unsigned at = 1; at <= (restore ? 2u : 3u); ++at) {
                t6_interrupt(restore, at, 0, lengths[i]);
                ++cases;
            }
            for (unsigned at = 1; at <= (restore ? 2u : 4u); ++at) {
                t6_interrupt(restore, 0, at, lengths[i]);
                ++cases;
            }
        }
    }
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        t6_confirm_cut(lengths[i]);
        ++cases;
    }
    t6_evidence("signed", cases, sizeof(g_flash) + sizeof(g_state));
}
