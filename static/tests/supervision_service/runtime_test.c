/* Run the application watchdog entry points with one scheduled poll at a
 * time. Each process starts with fresh service and driver state. */
#include "services/supervision_service.h"
#include "task.h"
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
#include "drivers/tps3851_watchdog_driver.h"
#include "hardware/gpio.h"
#define POLL_MS 50u
static uint32_t last_fall;
#else
#define POLL_MS 250u
#endif

static bool locked, candidate, created;
static volatile bool g_watchdog_kick_enabled = true;
static uint32_t now = UINT32_MAX - 1000;
static unsigned kicks;
static jmp_buf sleep_point;

void test_enter(void) { assert(!locked); locked = true; }
void test_exit(void) { assert(locked); locked = false; }
TickType_t xTaskGetTickCount(void) { assert(locked); return now; }
static bool ota_boot_window_is_unconfirmed(void) { return candidate; }
static bool watchdog_driver_is_enabled(void) { return true; }
static uint32_t watchdog_driver_get_timeout_ms(void) { return 1000; }
static void watchdog_driver_note_deadline(uint8_t expired) { (void)expired; }
static void watchdog_driver_kick(void) { assert(!candidate && !locked); ++kicks; }
static void app_stop_watchdog_kicks(const char *reason)
{
    assert(reason != NULL);
    g_watchdog_kick_enabled = false;
}

#define pdMS_TO_TICKS(ms) (ms)
#define WATCHDOG_TASK_STACK_SIZE 256
#define WATCHDOG_TASK_PRIORITY 3
typedef void *TaskHandle_t;
static void create_task(void (*entry)(void *), const char *name, unsigned stack,
                        unsigned priority, TaskHandle_t *handle)
{
    assert(!created && entry && !strcmp(name, "WatchdogTask") && stack && priority && handle);
    created = true;
}
static void vTaskDelay(TickType_t ticks)
{
    assert(ticks == POLL_MS);
    longjmp(sleep_point, 1);
}
#include "watchdog_task.inc"

static void poll(bool permitted)
{
    const unsigned before = kicks;
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    const bool level = g_gpio_stub_pins[2].driven_level;
    const bool enabled = g_gpio_stub_pins[3].driven_level;
#endif
    if (setjmp(sleep_point) == 0)
        watchdog_task(NULL);
    assert(kicks == before + (unsigned)permitted);
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    assert(g_gpio_stub_pins[2].driven_level == (level != permitted));
    assert(g_gpio_stub_pins[3].driven_level == (enabled || permitted));
    if (permitted && level)
    {
        assert(now - last_fall <= 100);
        last_fall = now;
    }
#endif
}

static void advance(unsigned ms, unsigned silent, bool expect_stop)
{
    assert(ms % 250 == 0);
    while (ms)
    {
        now += POLL_MS;
        ms -= POLL_MS;
        for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
            if (i != silent)
                assert(supervision_report((supervision_owner_t)i, false));
        poll(ms != 0 || !expect_stop);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    poll(false);
    assert(!supervision_begin_opcua_restart());
    if (!strcmp(argv[1], "ota"))
    {
        candidate = true;
        app_start_watchdog_task();
        assert(!created && !g_watchdog_kick_enabled);
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
        assert(!g_gpio_stub_pins[2].out_enabled && !g_gpio_stub_pins[3].out_enabled);
#endif
        assert(!supervision_evaluate().feed_permitted);
        return 0;
    }
    if (!strcmp(argv[1], "confirmed"))
    {
        candidate = true;
        poll(false);
        candidate = false;
    }
    app_start_watchdog_task();
    assert(created);
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    assert(g_gpio_stub_pins[2].out_enabled && g_gpio_stub_pins[3].out_enabled);
    assert(!g_gpio_stub_pins[3].driven_level && !g_gpio_stub_pins[2].driven_level);
    last_fall = now;
#endif
    poll(true);
    if (!strcmp(argv[1], "confirmed"))
    {
        advance(5000, SUPERVISION_COUNT, false);
        return 0;
    }
    if (!strcmp(argv[1], "diagnostic"))
    {
        assert(!supervision_report(SUPERVISION_OPCUA, false));
        assert(!supervision_begin_opcua_restart());
        advance(60000, SUPERVISION_OPCUA, false);
        assert(!supervision_evaluate().expired && !supervision_evaluate().pending);
        return 0;
    }
    if (!strcmp(argv[1], "startup"))
    {
        assert(!supervision_begin_opcua_restart());
        advance(32000, SUPERVISION_OPCUA, true);
        return 0;
    }
    for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
        assert(supervision_report((supervision_owner_t)i, true));
    assert(supervision_evaluate().degraded == (1u << SUPERVISION_COUNT) - 1);
    poll(true);
    if (!strcmp(argv[1], "veto"))
    {
        candidate = true;
        poll(false);
        candidate = false;
        app_stop_watchdog_kicks("fault");
        poll(false);
    }
    else if (!strcmp(argv[1], "restart"))
    {
        assert(supervision_begin_opcua_restart());
        advance(39750, SUPERVISION_OPCUA, false);
        assert(!supervision_begin_opcua_restart());
        assert(supervision_report(SUPERVISION_OPCUA, false));
        assert(!supervision_evaluate().pending);
        advance(250, SUPERVISION_COUNT, false);
        assert(supervision_begin_opcua_restart());
        advance(20000, SUPERVISION_OPCUA, false);
        assert(!supervision_begin_opcua_restart());
        advance(20000, SUPERVISION_OPCUA, true);
        assert(!supervision_begin_opcua_restart());
    }
    else
    {
        const unsigned deadline[] = {2000, 5000, 5000, 3000, 5000, 5000, 16000};
        const unsigned owner = (unsigned)strtoul(argv[1], NULL, 10);
        assert(owner < SUPERVISION_COUNT);
        advance(deadline[owner], owner, true);
        assert(supervision_evaluate().expired == (1u << owner));
        assert(!supervision_report((supervision_owner_t)owner, false));
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
        /* A late heartbeat cannot rearm a latched veto. Keep enable high
         * past the model's 170 ms minimum external timeout. */
        for (unsigned i = 0; i < 4; ++i)
        {
            now += POLL_MS;
            poll(false);
        }
        assert(now - last_fall >= 170 && g_gpio_stub_pins[3].driven_level);
#endif
        poll(false);
    }
    return 0;
}
