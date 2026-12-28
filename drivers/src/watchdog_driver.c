/**
 * @file
 * @brief Thin wrapper around the RP2350 hardware watchdog (safety-critical).
 *
 * Responsibilities:
 * - Enable the hardware watchdog with a clamped, bounded timeout.
 * - Feed it (watchdog_driver_kick()) so callers control exactly when the
 *   MCU is allowed to reset for missed liveness.
 *
 * The loader marker reserves the inherited timer for OtaBootWindow.
 * g_watchdog_enabled tracks only the application's runtime timer.
 *
 * Concurrency: no internal locking. watchdog_driver_kick() is expected to be
 * called from WatchdogTask (see docs/code/freertos.md); reads
 * (is_enabled/get_timeout_ms) are safe from any task since they are simple
 * word-sized loads of values written once at init.
 */
#include "drivers/watchdog_driver.h"

#include <stddef.h>

#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/address_mapped.h"

#define WATCHDOG_DRIVER_MAX_TIMEOUT_MS 16000u

static bool g_watchdog_enabled = false;
static uint32_t g_watchdog_timeout_ms = 0u;

/* Loader owns 0..3, SDK owns 4. Never combine with reboot-to-PC (5..7).
 * Publish the tag last. Interrupted updates lose attribution, never block reset. */
#define EVIDENCE_TAG UINT32_C(0x31474457)
/* Single core. Task writers update under a critical section. Terminal
 * fault paths may preempt them but never resume the interrupted task. */
static watchdog_evidence_t current;

static void publish_evidence(void)
{
    const uint32_t word = current.reason | ((uint32_t)current.expired << 8) |
                          ((uint32_t)current.fault << 16);
    watchdog_hw->scratch[5] = 0;
    watchdog_hw->scratch[6] = word;
    watchdog_hw->scratch[7] = ~word;
    watchdog_hw->scratch[5] = EVIDENCE_TAG;
}

watchdog_evidence_t watchdog_driver_take_evidence(bool watchdog_reset)
{
    watchdog_evidence_t result = {.reason = watchdog_reset ? RESET_WATCHDOG : RESET_UNKNOWN};
    if (watchdog_hw->scratch[5] == EVIDENCE_TAG)
    {
        const uint32_t word = watchdog_hw->scratch[6];
        watchdog_hw->scratch[5] = 0;
        if (watchdog_reset && watchdog_hw->scratch[7] == ~word && !(word & 0xff008000u) &&
            (uint8_t)word >= RESET_WATCHDOG && (uint8_t)word <= RESET_REQUESTED &&
            (((uint8_t)word == RESET_DEADLINE) == ((word & 0xff00u) != 0)))
        {
            result = (watchdog_evidence_t){(uint8_t)word, (uint8_t)(word >> 8),
                                           (uint8_t)(word >> 16), 1};
        }
    }
    current = (watchdog_evidence_t){.reason = RESET_WATCHDOG};
    return result;
}

void watchdog_driver_note_fault(uint8_t fault)
{
    current.fault = fault;
    publish_evidence();
}

void watchdog_driver_note_deadline(uint8_t expired)
{
    if (current.reason == RESET_FATAL || current.reason == RESET_REQUESTED ||
        current.expired == expired)
        return;
    current.reason = expired ? RESET_DEADLINE : RESET_WATCHDOG;
    current.expired = expired;
    publish_evidence();
}

void watchdog_driver_note_fatal(void)
{
    current.reason = RESET_FATAL;
    current.expired = 0;
    publish_evidence();
}

static bool ota_owns_watchdog(void)
{
    return watchdog_hw->scratch[0] == UINT32_C(0x3641544f);
}

bool watchdog_driver_read_ota_handoff(uint64_t *generation, uint32_t *remaining_us,
                                      uint32_t *image_crc32)
{
    if (!ota_owns_watchdog())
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
    if (!ota_owns_watchdog() || g_watchdog_enabled ||
        period_us == 0u || period_us > WATCHDOG_DRIVER_OTA_PERIOD_US ||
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

void watchdog_driver_reboot(uint32_t delay_ms)
{
    if (ota_owns_watchdog())
    {
        /* Fail the candidate without rearming the inherited countdown. */
        watchdog_driver_reset_ota();
        return;
    }
    /* A software restart includes both operator and recovery requests. */
    current.reason = RESET_REQUESTED;
    current.expired = 0;
    publish_evidence();
    watchdog_reboot(0, 0, delay_ms);
}

void watchdog_driver_init(uint32_t timeout_ms)
{
    if (timeout_ms == 0u || ota_owns_watchdog())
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
    if (!g_watchdog_enabled || ota_owns_watchdog())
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
