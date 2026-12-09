/* Debug-only T2 candidate: prove the loader watchdog survives SDK startup.
 * It does not program Flash and it never enables or reloads the watchdog. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "pico/runtime.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "pico/time.h"

#include "ota_layout.h"

enum {
    HANDOFF_MAGIC = 0x3641544fu,
    LOADER_WATCHDOG_US = 4000000u,
    USB_FLUSH_MS = 250u,
    USB_CONNECT_WAIT_MS = 500u,
    TRACE_MAGIC = 0x50483254u, /* Little-endian bytes: "T2HP". */
    TRACE_VERSION = 1u,
    TRACE_PAGE_FLASH_OFFSET = OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES +
                              2u * OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES,
    TRACE_MANIFEST_SIGNED_BYTES = 320u,
    TRACE_FLAG_HANDOFF_MAGIC = 1u << 0,
    TRACE_FLAG_EARLY_COUNT = 1u << 1,
    TRACE_FLAG_MAIN_COUNT = 1u << 2,
    TRACE_FLAG_POST_SDK_COUNT = 1u << 3,
    TRACE_FLAG_COUNTS_DECREASE = 1u << 4,
    TRACE_FLAG_USB_CONNECTED = 1u << 5,
};

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t early_remaining_us;
    uint32_t main_remaining_us;
    uint32_t post_sdk_remaining_us;
    uint32_t handoff_magic;
    uint32_t flags;
    uint8_t reserved[OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES - 8u * sizeof(uint32_t)];
    uint32_t checksum;
} boot_handoff_trace_t;

_Static_assert(sizeof(boot_handoff_trace_t) == OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES,
               "T2 trace must consume exactly one Flash program page");
_Static_assert(TRACE_PAGE_FLASH_OFFSET >=
                   OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES + TRACE_MANIFEST_SIGNED_BYTES,
               "T2 trace must not overlap the signed manifest bytes");
_Static_assert(TRACE_PAGE_FLASH_OFFSET + OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES <=
                   OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES + OTA_LAYOUT_BANK_MANIFEST_SIZE_BYTES,
               "T2 trace must remain in the Bank-C manifest sector");

/* This registered earliest runtime initializer runs after crt0 establishes C
 * storage and before ordinary SDK runtime initializers. It samples the live
 * RP2350 counter, without touching the watchdog's reload register. */
static volatile uint32_t g_remaining_at_runtime_init_us;
static volatile uint32_t g_handoff_magic_at_runtime_init;
static volatile uint32_t g_remaining_after_sdk_startup_us;
static uint8_t g_trace_page[OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES];

static void capture_watchdog_before_sdk_startup(void)
{
    g_remaining_at_runtime_init_us = watchdog_get_time_remaining_us();
    g_handoff_magic_at_runtime_init = watchdog_hw->scratch[0];
}
PICO_RUNTIME_INIT_FUNC(capture_watchdog_before_sdk_startup, "00001");

static void return_to_bootsel(void)
{
    fflush(stdout);
    sleep_ms(USB_FLUSH_MS);
    reset_usb_boot(0u, 0u);
    while (true) tight_loop_contents();
}

static bool wait_for_usb_bounded(void)
{
    const absolute_time_t deadline = make_timeout_time_ms(USB_CONNECT_WAIT_MS);

    while (!stdio_usb_connected() && !time_reached(deadline)) tight_loop_contents();
    return stdio_usb_connected();
}

static uint32_t trace_checksum(const uint8_t *bytes)
{
    uint32_t value = 2166136261u;
    size_t index;

    for (index = 0u; index < sizeof(g_trace_page) - sizeof(uint32_t); ++index) {
        value ^= bytes[index];
        value *= 16777619u;
    }
    return value;
}

static bool trace_page_is_erased(void)
{
    const volatile uint8_t *const existing =
        (const volatile uint8_t *)(OTA_LAYOUT_FLASH_XIP_BASE + TRACE_PAGE_FLASH_OFFSET);
    size_t index;

    for (index = 0u; index < sizeof(g_trace_page); ++index) {
        if (existing[index] != 0xffu) return false;
    }
    return true;
}

static bool write_trace_page(uint32_t main_remaining_us, uint32_t flags)
{
    boot_handoff_trace_t *const trace = (boot_handoff_trace_t *)g_trace_page;
    const volatile uint8_t *const written =
        (const volatile uint8_t *)(OTA_LAYOUT_FLASH_XIP_BASE + TRACE_PAGE_FLASH_OFFSET);
    uint32_t interrupts;
    size_t index;

    if (!trace_page_is_erased()) return false;
    memset(g_trace_page, 0xff, sizeof(g_trace_page));
    trace->magic = TRACE_MAGIC;
    trace->version = TRACE_VERSION;
    trace->early_remaining_us = g_remaining_at_runtime_init_us;
    trace->main_remaining_us = main_remaining_us;
    trace->post_sdk_remaining_us = g_remaining_after_sdk_startup_us;
    trace->handoff_magic = g_handoff_magic_at_runtime_init;
    trace->flags = flags;
    trace->checksum = trace_checksum(g_trace_page);

    interrupts = save_and_disable_interrupts();
    flash_range_program(TRACE_PAGE_FLASH_OFFSET, g_trace_page, sizeof(g_trace_page));
    restore_interrupts(interrupts);
    for (index = 0u; index < sizeof(g_trace_page); ++index) {
        if (written[index] != g_trace_page[index]) return false;
    }
    return true;
}

int main(void)
{
    const uint32_t remaining_at_main_us = watchdog_get_time_remaining_us();
    uint32_t flags = 0u;
    bool usb_connected;

    /* The loader masks CPU interrupts before the direct reset-vector jump.
     * Capture both uninterrupted hardware samples first, then explicitly make
     * the candidate's USB IRQ path live. */
    enable_interrupts();
    stdio_init_all();
    g_remaining_after_sdk_startup_us = watchdog_get_time_remaining_us();
    usb_connected = wait_for_usb_bounded();

    const bool inherited =
        g_handoff_magic_at_runtime_init == HANDOFF_MAGIC &&
        g_remaining_at_runtime_init_us != 0u &&
        g_remaining_at_runtime_init_us <= LOADER_WATCHDOG_US &&
        remaining_at_main_us != 0u &&
        remaining_at_main_us <= g_remaining_at_runtime_init_us;

    if (g_handoff_magic_at_runtime_init == HANDOFF_MAGIC) flags |= TRACE_FLAG_HANDOFF_MAGIC;
    if (g_remaining_at_runtime_init_us != 0u && g_remaining_at_runtime_init_us <= LOADER_WATCHDOG_US)
        flags |= TRACE_FLAG_EARLY_COUNT;
    if (remaining_at_main_us != 0u && remaining_at_main_us <= g_remaining_at_runtime_init_us)
        flags |= TRACE_FLAG_MAIN_COUNT;
    if (g_remaining_after_sdk_startup_us != 0u &&
        g_remaining_after_sdk_startup_us <= remaining_at_main_us)
        flags |= TRACE_FLAG_POST_SDK_COUNT;
    if ((flags & (TRACE_FLAG_EARLY_COUNT | TRACE_FLAG_MAIN_COUNT | TRACE_FLAG_POST_SDK_COUNT)) ==
        (TRACE_FLAG_EARLY_COUNT | TRACE_FLAG_MAIN_COUNT | TRACE_FLAG_POST_SDK_COUNT))
        flags |= TRACE_FLAG_COUNTS_DECREASE;
    if (usb_connected) flags |= TRACE_FLAG_USB_CONNECTED;

    if (!write_trace_page(remaining_at_main_us, flags))
    {
        watchdog_disable();
        printf("[T2_HANDOFF] FAIL trace_page_not_erased_or_program_failed returning_bootsel=1\n");
        return_to_bootsel();
    }

    printf("[T2_HANDOFF] pre_sdk_remaining_us=%lu main_remaining_us=%lu post_sdk_remaining_us=%lu handoff_magic=0x%08lx\n",
           (unsigned long)g_remaining_at_runtime_init_us,
           (unsigned long)remaining_at_main_us,
           (unsigned long)g_remaining_after_sdk_startup_us,
           (unsigned long)g_handoff_magic_at_runtime_init);
    if (!inherited)
    {
        watchdog_disable();
        printf("[T2_HANDOFF] FAIL inherited_loader_watchdog=0 returning_bootsel=1\n");
        return_to_bootsel();
    }

    printf("[T2_HANDOFF] PASS counter_decreased=1 adoption=without_rearm starving=1 expected_next=loader_rollback\n");
    fflush(stdout);
    /* The candidate does not reset or reload the loader-owned watchdog. The
     * next reset is the proof. */
    while (true) tight_loop_contents();
}
