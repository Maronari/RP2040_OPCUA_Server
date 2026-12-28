#include <assert.h>
#include <string.h>
#include "drivers/watchdog_driver.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "services/ota_boot_window.h"

/* The runner extracts the actual port helpers without the UA stack. */
typedef uint32_t UA_UInt32;
#include "port_checkpoints.inc"

static mock_watchdog_t timer;
mock_watchdog_t *watchdog_hw = &timer;
static unsigned enables, updates, reboots;
static uint64_t now;

uint64_t time_us_64(void) { return now; }
uint32_t watchdog_get_time_remaining_us(void) { return timer.load; }
void watchdog_update(void) { ++updates; }
void watchdog_enable(uint32_t ms, bool pause)
{
    assert(ms == 16000 && pause);
    ++enables;
}
void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t ms)
{
    assert(!pc && !sp && ms == 10);
    ++reboots;
}

static void construct_server(void)
{
    uint32_t before = rp2_init_progress.sequence;
    rp2_open62541_init_checkpoint("initNS0");
    rp2_open62541_debug_step("add");
    for (unsigned i = 0; i < 10000; ++i)
    {
        rp2_open62541_ns0_tick(0, i, 'b');
        rp2_open62541_progress();
        rp2_open62541_ns0_tick(0, i, 'f');
    }
    assert(rp2_init_progress.sequence - before == 30002);
    assert(!strcmp(rp2_init_progress.stage, "initNS0"));
    assert(!strcmp(rp2_init_progress.step, "add"));
    assert(rp2_init_progress.node == 9999 && rp2_init_progress.kind == 'f');
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    timer.ctrl = WATCHDOG_CTRL_ENABLE_BITS;
    assert(!watchdog_driver_feed_ota(1));
    timer.scratch[0] = 0x3641544fu;
    timer.scratch[1] = 123;
    timer.scratch[2] = 42;
    timer.scratch[3] = 1;
    timer.scratch[4] = 99;
    timer.load = 3900000;
    uint64_t generation;
    uint32_t remaining, crc;
    assert(watchdog_driver_read_ota_handoff(&generation, &remaining, &crc));
    assert(generation == (UINT64_C(1) << 32) + 42 && remaining == timer.load && crc == 123);
    ota_boot_window_enter();
    watchdog_driver_init(8000);
    watchdog_driver_kick();
    construct_server();
    assert(!enables && !updates && !watchdog_driver_is_enabled());
    assert(timer.load == 3900000);
    assert(!watchdog_driver_feed_ota(0));
    assert(!watchdog_driver_feed_ota(WATCHDOG_DRIVER_OTA_PERIOD_US + 1));
    timer.ctrl = 0;
    assert(!watchdog_driver_feed_ota(1));
    assert(timer.load == 3900000);
    timer.ctrl = WATCHDOG_CTRL_ENABLE_BITS;
    assert(watchdog_driver_feed_ota(WATCHDOG_DRIVER_OTA_PERIOD_US));

    ota_boot_health_snapshot_t owners[OTA_BOOT_HEALTH_OWNER_COUNT];
    ota_boot_window_progress_t progress = {0};
    for (unsigned i = 0; i < OTA_BOOT_HEALTH_OWNER_COUNT; ++i)
        ota_boot_window_publish((ota_boot_health_owner_t)i, OTA_BOOT_HEALTH_READY, 0);
    ota_boot_window_snapshot(owners);
    assert(ota_boot_window_evaluate(&progress, now, now, owners) == OTA_BOOT_WINDOW_WAIT);
    if (!strcmp(argv[1], "confirm"))
    {
        for (now = 1000000; now <= 3000000; now += 1000000)
        {
            ota_boot_window_publish(OTA_BOOT_HEALTH_NETWORK, OTA_BOOT_HEALTH_READY, 0);
            ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA, OTA_BOOT_HEALTH_READY, 0);
            ota_boot_window_snapshot(owners);
            assert(ota_boot_window_evaluate(&progress, now, now, owners) ==
                   (now == 3000000 ? OTA_BOOT_WINDOW_CONFIRM : OTA_BOOT_WINDOW_WAIT));
        }
        assert(watchdog_driver_feed_ota(OTA_BOOT_WINDOW_COMMIT_BUDGET_US));
        construct_server();
        assert(timer.load == OTA_BOOT_WINDOW_COMMIT_BUDGET_US && !updates);
        /* Simulate a durable commit. Flash recovery has a separate suite. */
        watchdog_driver_clear_ota_handoff();
        assert(!timer.scratch[0] && !timer.scratch[1] && !timer.scratch[2] && !timer.scratch[3]);
        assert(timer.scratch[4] == 99);
        watchdog_driver_init(80000);
        assert(enables == 1 && watchdog_driver_is_enabled());
        ota_boot_window_release();
        assert(!watchdog_driver_feed_ota(1));
        construct_server();
        assert(!updates);
        watchdog_driver_kick();
        assert(updates == 1);
        watchdog_driver_reboot(10);
        assert(reboots == 1);
        return 0;
    }
    assert(!strcmp(argv[1], "stalled"));
    now = 2000001;
    ota_boot_window_publish(OTA_BOOT_HEALTH_NETWORK, OTA_BOOT_HEALTH_READY, 0);
    construct_server();
    ota_boot_window_snapshot(owners);
    assert(owners[OTA_BOOT_HEALTH_OPCUA].generation == 1);
    assert(ota_boot_window_evaluate(&progress, now, now, owners) == OTA_BOOT_WINDOW_FAILED);
    watchdog_driver_reboot(10);
    assert((timer.ctrl & WATCHDOG_CTRL_TRIGGER_BITS) && !reboots);
    assert(!updates && !enables && timer.load == WATCHDOG_DRIVER_OTA_PERIOD_US);

    assert(ota_boot_window_is_unconfirmed());
    return 0;
}
