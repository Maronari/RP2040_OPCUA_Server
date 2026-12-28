#ifndef DRIVERS_WATCHDOG_DRIVER_H
#define DRIVERS_WATCHDOG_DRIVER_H

#include <stdbool.h>
#include <stdint.h>

/* Stable diagnostic encoding. Zero mask means no identified owner.
 * The fault byte is meaningful only when evidence survived reset. */
typedef enum {
    RESET_UNKNOWN = 0, RESET_WATCHDOG = 1, RESET_DEADLINE = 2,
    RESET_FATAL = 3, RESET_REQUESTED = 4
} watchdog_reset_reason_t;

typedef struct {
    uint8_t reason;
    uint8_t expired;
    uint8_t fault;
    uint8_t available;
} watchdog_evidence_t;

watchdog_evidence_t watchdog_driver_take_evidence(bool watchdog_reset);
void watchdog_driver_note_fault(uint8_t fault);
void watchdog_driver_note_deadline(uint8_t expired);
void watchdog_driver_note_fatal(void);

enum {
    WATCHDOG_DRIVER_OTA_PERIOD_US = 4000000u,
    WATCHDOG_DRIVER_OTA_ADOPTION_US = 1000000u,
};

/* Read the loader's handoff before changing clocks or feeding the watchdog.
 * A present marker with zero remaining time is an invalid handoff. */
bool watchdog_driver_read_ota_handoff(uint64_t *generation, uint32_t *remaining_us,
                                      uint32_t *image_crc32);
/* Only OtaBootWindow may reload the inherited timer. Clear the marker
 * only after durable confirmation, before enabling runtime service. */
bool watchdog_driver_feed_ota(uint32_t period_us);
void watchdog_driver_clear_ota_handoff(void);
void watchdog_driver_reset_ota(void);
/* An unconfirmed candidate resets immediately without an SDK rearm. */
void watchdog_driver_reboot(uint32_t delay_ms);

/**
 * @brief Enable the RP2350 hardware watchdog with the given timeout.
 *
 * Clamps @p timeout_ms to the hardware maximum of 16000 ms. Passing 0 is
 * treated as "do not enable" (no-op, watchdog stays disabled) rather than
 * as an immediate-reset request. Ignored while the OTA marker is present.
 *
 * @param timeout_ms Requested timeout in milliseconds; silently clamped to
 *        16000 ms; 0 is a no-op.
 * @post On success, an unfed watchdog will reset the MCU once the timeout
 *       elapses -- callers must arrange periodic watchdog_driver_kick()
 *       calls before enabling it.
 * @note Not reentrant/synchronized; call once during system init.
 */
void watchdog_driver_init(uint32_t timeout_ms);

/**
 * @brief Feed the hardware watchdog to defer the next reset.
 *
 * No-op if watchdog_driver_init() was never called or was called with a
 * timeout of 0 (watchdog left disabled).
 *
 * @note WatchdogTask is the only runtime caller. Ignored during OTA.
 */
void watchdog_driver_kick(void);

/**
 * @brief Report whether the hardware watchdog is currently enabled.
 *
 * @return true if watchdog_driver_init() successfully enabled the watchdog.
 */
bool watchdog_driver_is_enabled(void);

/**
 * @brief Return the clamped timeout, in milliseconds, passed to the hardware.
 *
 * @return The effective (post-clamp) timeout, or 0 if the watchdog was
 *         never enabled.
 */
uint32_t watchdog_driver_get_timeout_ms(void);

#endif
