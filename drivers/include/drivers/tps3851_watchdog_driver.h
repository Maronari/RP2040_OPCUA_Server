/**
 * @file
 * @brief Thin wrapper around the `TPS3851H33EDRBR` **external** supervisor/
 *        watchdog (`RP2350_INDUSTRIAL_MVP_V1`, `HARDWARE_MVP.md` section
 *        5.5, `GPIO2`/`GPIO3`). Pre-hardware: source-complete and
 *        host/mock-tested, but not hardware qualified -- see `ROADMAP.md`
 *        section 5.2.
 *
 * Industrial runtime only. WatchdogTask services both layers on the
 * same permitted decision. GPIO2/3 are W5500 pins on the reference pack.
 * WDI accepts falling edges, so two toggles make one service period.
 * CWD strapping determines the timeout. RESET_N and WDO_N share SYS_RESET_N,
 * which does not identify a unique cause to software after reset.
 *
 * Hardware-safe default: both `WD_ENABLE` and `WD_KICK` have `100k`
 * pull-downs (`HARDWARE_MVP.md`), so an uninitialized/reset MCU already
 * presents a hardware-safe (watchdog disabled) state before firmware
 * runs; `tps3851_watchdog_driver_init()` explicitly drives the same safe
 * level rather than relying on the external pull-downs alone, matching
 * every other board-safe-state convention this release established.
 *
 * Ownership: two file-static GPIO-state booleans (kick level, enabled
 * flag) -- there is exactly one `TPS3851` in scope for this board.
 *
 * Concurrency: none; intended to be called only from a single
 * watchdog-servicing task context (see the internal watchdog's own
 * concurrency note in `drivers/watchdog_driver.h`).
 */
#ifndef DRIVERS_TPS3851_WATCHDOG_DRIVER_H
#define DRIVERS_TPS3851_WATCHDOG_DRIVER_H

#include <stdbool.h>

/**
 * @brief Initializes `WD_ENABLE`/`WD_KICK` as outputs driven to their safe
 *        (disabled/low) level. Call once at startup, before
 *        tps3851_watchdog_driver_enable().
 */
void tps3851_watchdog_driver_init(void);
/**
 * @brief Asserts `WD_ENABLE` (arms the external supervisor's watchdog
 *        monitoring). Call only once firmware is fully initialized and
 *        ready to be supervised -- mirrors `DO_ENABLE_REQ`/`AO_ENABLE_REQ`'s
 *        "assert only after init complete" convention
 *        (`drivers/ips2050_driver.h`). Idempotent.
 */
void tps3851_watchdog_driver_enable(void);
/**
 * @brief Services the watchdog by toggling `WD_KICK`'s driven level (an
 *        edge-based service signal, not level-based -- each call flips
 *        it). Has no supervisory effect on real hardware until
 *        tps3851_watchdog_driver_enable() has been called, but is always
 *        safe to call (toggles the pin regardless).
 */
void tps3851_watchdog_driver_kick(void);
/** @brief Whether tps3851_watchdog_driver_enable() has been called. */
bool tps3851_watchdog_driver_is_enabled(void);

#endif
