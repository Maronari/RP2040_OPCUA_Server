/**
 * @file
 * @brief Thin wrapper around the RP2350 hardware watchdog (safety-critical).
 *
 * Responsibilities:
 * - Enable the hardware watchdog with a clamped, bounded timeout.
 * - Feed it (watchdog_driver_kick()) so callers control exactly when the
 *   MCU is allowed to reset for missed liveness.
 *
 * Ownership: g_watchdog_enabled/g_watchdog_timeout_ms are process-lifetime
 * globals mirroring hardware state; there is no way to disable the watchdog
 * once enabled (matches the RP2350 hardware, which cannot be soft-disabled).
 *
 * Concurrency: no internal locking. watchdog_driver_kick() is expected to be
 * called from WatchdogTask (see docs/code/freertos.md); reads
 * (is_enabled/get_timeout_ms) are safe from any task since they are simple
 * word-sized loads of values written once at init.
 */
#include "drivers/watchdog_driver.h"

#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/address_mapped.h"

#define WATCHDOG_DRIVER_MAX_TIMEOUT_MS 16000u

static bool g_watchdog_enabled = false;
static uint32_t g_watchdog_timeout_ms = 0u;

bool watchdog_driver_read_ota_handoff(uint64_t *generation, uint32_t *remaining_us,
                                      uint32_t *image_crc32)
{
    if (watchdog_hw->scratch[0] != UINT32_C(0x3641544f))
    {
        return false;
    }
    *generation = (uint64_t)watchdog_hw->scratch[2] |
                  ((uint64_t)watchdog_hw->scratch[3] << 32u);
    *remaining_us = (watchdog_hw->ctrl & WATCHDOG_CTRL_ENABLE_BITS) != 0u
                        ? watchdog_get_time_remaining_us() : 0u;
    if (image_crc32 != NULL)
    {
        *image_crc32 = watchdog_hw->scratch[1];
    }
    return true;
}

bool watchdog_driver_feed_ota(uint32_t period_us)
{
    if (period_us == 0u || period_us > WATCHDOG_DRIVER_OTA_PERIOD_US ||
        (watchdog_hw->ctrl & WATCHDOG_CTRL_ENABLE_BITS) == 0u)
    {
        return false;
    }
    /* RP2350 ticks in microseconds. SDK watchdog_update() uses a reload
     * variable in the application's BSS and cannot feed an inherited timer. */
    watchdog_hw->load = period_us;
    return true;
}

void watchdog_driver_clear_ota_handoff(void)
{
    for (unsigned word = 0u; word < 4u; ++word)
    {
        watchdog_hw->scratch[word] = 0u;
    }
}

void watchdog_driver_reset_ota(void)
{
    hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_TRIGGER_BITS);
}

void watchdog_driver_init(uint32_t timeout_ms)
{
    if (timeout_ms == 0u)
    {
        return;
    }

    g_watchdog_timeout_ms = timeout_ms > WATCHDOG_DRIVER_MAX_TIMEOUT_MS
                                ? WATCHDOG_DRIVER_MAX_TIMEOUT_MS
                                : timeout_ms;
    watchdog_enable(g_watchdog_timeout_ms, true);
    g_watchdog_enabled = true;
}

void watchdog_driver_kick(void)
{
    if (!g_watchdog_enabled)
    {
        return;
    }

    watchdog_update();
}

bool watchdog_driver_is_enabled(void)
{
    return g_watchdog_enabled;
}

uint32_t watchdog_driver_get_timeout_ms(void)
{
    return g_watchdog_timeout_ms;
}
