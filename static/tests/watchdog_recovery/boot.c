/* One host process per boot. Only simulated media and scratch survive.
 * The loader fixture supplies small banks and a deterministic image verifier. */
#include <setjmp.h>
#include "task.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "drivers/watchdog_driver.h"
#include "services/ota_boot_window.h"
#include "services/supervision_service.h"
#include "pico/time.h"

#define WATCHDOG_RECOVERY_TEST
#include "../bootloader_recovery/bootloader_recovery_test.c"

static mock_watchdog_t timer;
mock_watchdog_t *watchdog_hw = &timer;
static uint32_t reload_us;
static bool locked, created, application;
static unsigned polls, samples;
static uint64_t window_start, expected_expiry;
static jmp_buf poll_done;
enum { TIMEOUT = 1, TRIGGER };
static _Noreturn void after_reset(int cause);

static bool scenario(const char *name) { return strcmp(g_case, name) == 0; }
uint64_t time_us_64(void) { return g_now_us; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(g_now_us / 1000u); }
void test_enter(void) { CHECK(!locked); locked = true; }
void test_exit(void) { CHECK(locked); locked = false; }

/* The mock LOAD field doubles as the remaining count. Hardware writes
 * from the OTA driver take effect without going through the SDK mock. */
uint32_t watchdog_get_time_remaining_us(void) { return timer.load; }
void watchdog_update(void)
{
    CHECK(reload_us && (!application || !ota_boot_window_is_unconfirmed()));
    timer.load = reload_us;
}
void watchdog_enable(uint32_t ms, bool pause)
{
    CHECK(ms && ms <= 16000 && pause == application);
    CHECK(!application || !timer.scratch[0]);
    reload_us = timer.load = ms * 1000u;
    timer.ctrl = WATCHDOG_CTRL_ENABLE_BITS;
}
static void watchdog_disable(void) { timer.ctrl = 0; }
void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay)
{
    CHECK(!pc && !sp && delay == 10 && !ota_boot_window_is_unconfirmed());
    timer.load = reload_us = delay * 1000u;
}
static void tight_loop_contents(void)
{
    CHECK(timer.ctrl & WATCHDOG_CTRL_TRIGGER_BITS);
    after_reset(TRIGGER);
}
static void advance_us(uint32_t us)
{
    CHECK(g_now_us < UINT64_C(120000000));
    if (timer.ctrl & WATCHDOG_CTRL_ENABLE_BITS)
    {
        if (scenario("interrupt-restore") && g_state_writes == 1)
            us = timer.load; /* RESTORE is durable, copy has not started. */
        if (us >= timer.load)
        {
            g_now_us += timer.load;
            timer.load = 0;
            after_reset(TIMEOUT);
        }
        timer.load -= us;
    }
    g_now_us += us;
}
static void starve(void)
{
    CHECK(timer.load > 0);
    advance_us(timer.load - 1);
    CHECK(timer.load == 1);
    advance_us(1);
    CHECK(false);
}

/* Use the production checked writer against the same sectors as the loader. */
enum {
    OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES = 0,
    OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES = SECTOR
};
#define OTA_FLASH_STATUS_INVALID_ARGUMENT OTA_FLASH_STATUS_ERROR
#define OTA_FLASH_STATUS_VERIFY_FAILED OTA_FLASH_STATUS_ERROR
#define OTA_FLASH_STATUS_WRITER_STATE_ERROR OTA_FLASH_STATUS_ERROR
static uint8_t g_ota_boot_state_record_buffer[OTA_BOOT_STATE_V2_RECORD_BYTES];
static uint8_t g_ota_boot_state_commit_buffer[OTA_BOOT_STATE_V2_COMMIT_BYTES];
static uint8_t *ota_flash_boot_state_sector_pointer(uint32_t offset)
{
    CHECK(offset < sizeof(g_state));
    return g_state[offset / SECTOR] + offset % SECTOR;
}
static ota_flash_status_t ota_flash_backend_erase(uint32_t offset, size_t bytes)
{
    CHECK(ota_boot_window_is_unconfirmed() && !created);
    CHECK(timer.load == OTA_BOOT_WINDOW_COMMIT_BUDGET_US);
    CHECK(bytes == SECTOR && offset % SECTOR == 0);
    memset(ota_flash_boot_state_sector_pointer(offset), 0xff, bytes);
    if (scenario("erase")) starve();
    advance_us(40000);
    return OTA_FLASH_STATUS_OK;
}
static ota_flash_status_t ota_flash_backend_program(uint32_t offset, const uint8_t *data, size_t size)
{
    CHECK(ota_boot_window_is_unconfirmed() && !created);
    CHECK(size == 256 && offset % size == 0);
    uint8_t *target = ota_flash_boot_state_sector_pointer(offset);
    const unsigned page = (offset % SECTOR) / 256;
    const bool commit = offset % SECTOR == OTA_BOOT_STATE_V2_COMMIT_OFFSET;
    if ((commit && scenario("torn-commit")) ||
        (!strncmp(g_case, "page", 4) && page == (unsigned)(g_case[4] - '0')))
    {
        memcpy(target, data, 8);
        starve();
    }
    if (commit && scenario("commit-error")) return OTA_FLASH_STATUS_ERROR;
    memcpy(target, data, size);
    advance_us(1000);
    if (commit && scenario("durable-hang")) starve();
    if (commit && scenario("durable-error")) return OTA_FLASH_STATUS_ERROR;
    return OTA_FLASH_STATUS_OK;
}
#include "commit.inc"

/* Cooperative one-step scheduling. No elapsed time is inferred from host CPU time. */
static volatile bool g_watchdog_kick_enabled = true;
#define WATCHDOG_TASK_STACK_SIZE 256
#define WATCHDOG_TASK_PRIORITY 3
#define pdMS_TO_TICKS(ms) (ms)
typedef void *TaskHandle_t;
static void app_stop_watchdog_kicks(const char *reason) { (void)reason; CHECK(false); }
static void create_task(void (*fn)(void *), const char *name, unsigned stack,
                        unsigned priority, TaskHandle_t *handle)
{
    CHECK(fn && !strcmp(name, "WatchdogTask") && stack && priority && handle);
    CHECK(!created && !ota_boot_window_is_unconfirmed() && watchdog_driver_is_enabled());
    created = true;
}
static void stdio_init_all(void) { CHECK(created); }
static void vTaskDelete(void *task) { CHECK(!task && created); }
static void vTaskDelay(TickType_t ticks)
{
    CHECK(created && ticks == 250 && ++polls <= 256);
    longjmp(poll_done, 1);
}
static void vTaskDelayUntil(TickType_t *wake, TickType_t ticks)
{
    CHECK(!created && ota_boot_window_is_unconfirmed() && ++samples <= 360);
    CHECK(timer.load == WATCHDOG_DRIVER_OTA_PERIOD_US && ticks == 100);
    *wake += ticks;
    if (scenario("candidate-hang") || scenario("restore-hang")) starve();
    advance_us(ticks * 1000u);
    ota_boot_window_publish(OTA_BOOT_HEALTH_NETWORK, OTA_BOOT_HEALTH_READY, 0);
    if (!scenario("stale") && !scenario("never-ready"))
        ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA, OTA_BOOT_HEALTH_READY, 0);
}
#include "application.inc"

static void poll(void)
{
    if (!setjmp(poll_done)) watchdog_task(NULL);
}
static void exercise_runtime(void)
{
    const uint32_t period = scenario("clamped") ? 16000000 : 1000000;
    CHECK(created && !ota_boot_window_is_unconfirmed());
    CHECK(!timer.scratch[0] && timer.load == period);
    for (unsigned n = 0; n < 24; ++n)
    {
        for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
            CHECK(supervision_report((supervision_owner_t)i, i == SUPERVISION_TIME));
        poll();
        CHECK(timer.load == period);
        advance_us(250000);
    }
    if (scenario("runtime-hang") || scenario("clamped"))
    {
        expected_expiry = g_now_us - 250000 + period;
        starve();
    }
    if (scenario("requested"))
    {
        watchdog_driver_reboot(10);
        CHECK(timer.load == 10000);
        expected_expiry = g_now_us + 10000;
        starve();
    }
    if (!strncmp(g_case, "stall-", 6) || scenario("restart"))
    {
        const unsigned deadlines_ms[] = {2000, 5000, 5000, 3000, 5000, 5000, 16000};
        const unsigned silent = scenario("restart") ? SUPERVISION_OPCUA :
                                (unsigned)strtoul(g_case + 6, NULL, 10);
        CHECK(silent < SUPERVISION_COUNT);
        uint64_t deadline = g_now_us - 250000 + deadlines_ms[silent] * 1000u;
        if (scenario("restart"))
        {
            CHECK(supervision_begin_opcua_restart());
            deadline = g_now_us + 40000000;
        }
        /* Last allowed reload is one poll before the software deadline. */
        expected_expiry = deadline - 250000 + period;
        while (g_now_us < expected_expiry)
        {
            for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
                if (i != silent) CHECK(supervision_report((supervision_owner_t)i, false));
            poll();
            if (g_now_us < deadline)
                CHECK(timer.load == period);
            else
            {
                CHECK(supervision_evaluate().expired == (1u << silent));
                CHECK(timer.load == expected_expiry - g_now_us);
            }
            if (timer.load == 250000) starve();
            advance_us(250000);
        }
        CHECK(false);
    }
}

static void transfer(bool save)
{
    FILE *f = fopen("device.bin", save ? "wb" : "rb");
    CHECK(f);
    void *blocks[] = {g_flash, g_state, timer.scratch};
    const size_t sizes[] = {sizeof(g_flash), sizeof(g_state), sizeof(timer.scratch)};
    if (save)
    {
        for (size_t i = 0; i < 3; ++i)
            CHECK(fwrite(blocks[i], sizes[i], 1, f) == 1);
    }
    else
    {
        for (size_t i = 0; i < 3; ++i)
            CHECK(fread(blocks[i], sizes[i], 1, f) == 1);
        CHECK(fgetc(f) == EOF && !ferror(f));
    }
    CHECK(fclose(f) == 0);
}

static _Noreturn void after_reset(int cause)
{
    ota_boot_state_v2_record_t stored;
    CHECK(ota_flash_read_boot_state_v2(&stored));
    const uint64_t elapsed = g_now_us - window_start;
    if (scenario("missing")) CHECK(elapsed == 10000);
    if (scenario("generation")) CHECK(elapsed == 100000);
    if (scenario("late")) CHECK(elapsed == 1000001);
    if (scenario("candidate-hang") || scenario("restore-hang")) CHECK(elapsed == 4100000);
    if (scenario("erase") || !strncmp(g_case, "page", 4) ||
        scenario("torn-commit") || scenario("durable-hang")) CHECK(elapsed == 3600000);
    if (scenario("commit-error")) CHECK(elapsed == 3144000);
    if (scenario("durable-error")) CHECK(elapsed == 3145000);
    if (created) CHECK(expected_expiry && g_now_us == expected_expiry);
    /* First report at 100 ms. Age == 2 s is still fresh until the next sample. */
    if (scenario("stale")) CHECK(g_now_us - window_start == 2200000);
    if (scenario("never-ready")) CHECK(g_now_us - window_start == 32000000);
    CHECK(cause == TRIGGER || (cause == TIMEOUT && timer.load == 0));
    CHECK(stored.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED ||
          stored.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED ||
          stored.phase == OTA_BOOT_STATE_V2_PHASE_RESTORE);
    transfer(true);
    printf("%s %s\n", cause == TRIGGER ? "trigger" : "timeout",
           stored.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED ? "confirmed" :
           stored.phase == OTA_BOOT_STATE_V2_PHASE_RESTORE ? "restore" : "consumed");
    exit(0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    g_case = argv[1];
    const bool reset = scenario("recover") || scenario("interrupt-restore") || scenario("stop");
    const bool first = !reset && !scenario("cold") && !scenario("stopped");
    if (first) prepare(OTA_BOOT_STATE_V2_PHASE_BACKUP);
    else transfer(false);
    if (!first && !reset) memset(timer.scratch, 0, sizeof(timer.scratch));
    CHECK(!watchdog_driver_is_enabled() && !supervision_evaluate().feed_permitted);
    CHECK(!ota_boot_window_is_unconfirmed());
    ota_boot_state_v2_record_t boot_state;
    const ota_verifier_policy_t policy = {0};
    CHECK(ota_flash_read_boot_state_v2(&boot_state));
    const uint64_t generation = boot_state.generation;
    CHECK(bootloader_arm_transaction_watchdog());
    bool bootable = bootloader_run_boot_state(&boot_state, &policy, reset);
    if (!bootable)
    {
        CHECK(scenario("stop") || scenario("stopped"));
        CHECK(!bootloader_reset_can_recover(generation));
        CHECK(ota_flash_read_boot_state_v2(&boot_state));
        CHECK(boot_state.phase == OTA_BOOT_STATE_V2_PHASE_RESTORE &&
              boot_state.failure_reason == OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED);
        transfer(true);
        puts("recovery-required");
        return 0;
    }
#include "handoff.inc"
    CHECK(bootable && g_flash[0] == version_of(g_flash + PAYLOAD));
    const watchdog_evidence_t previous = watchdog_driver_take_evidence(reset);
    if (scenario("recover"))
        fprintf(stderr, "%u %u\n", previous.reason, previous.expired);
    else
        CHECK(!previous.available);
    application = true;
    reload_us = 0; /* Loader SDK state does not carry into application BSS. */
    g_watchdog_timeout_ms_resolved = scenario("clamped") ? 80000 : 1000;
    if (first)
    {
        CHECK(boot_state.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED);
        CHECK(g_flash[0] == VERSION_NEW && timer.load == WATCHDOG_DRIVER_OTA_PERIOD_US);
        window_start = g_now_us;
        if (scenario("missing")) timer.scratch[0] = 0;
        if (scenario("generation")) timer.scratch[2] ^= 1;
        advance_us(scenario("late") ? WATCHDOG_DRIVER_OTA_ADOPTION_US + 1 : 10000);
        if (!app_capture_ota_handoff()) app_reject_missing_ota_handoff();
        CHECK(ota_boot_window_is_unconfirmed());
        advance_us(90000);
        for (unsigned i = 0; i < OTA_BOOT_HEALTH_OWNER_COUNT; ++i)
            if (i != OTA_BOOT_HEALTH_OPCUA || !scenario("never-ready"))
                ota_boot_window_publish((ota_boot_health_owner_t)i, OTA_BOOT_HEALTH_READY, 0);
        app_ota_boot_window_task(NULL);
        CHECK(g_now_us - window_start == 3145000);
        exercise_runtime();
        CHECK(false);
    }
    CHECK(boot_state.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED);
    CHECK(boot_state.confirmed_version_floor == g_flash[0]);
    CHECK(g_flash[0] == VERSION_OLD || g_flash[0] == VERSION_NEW);
    CHECK(boot_state.failure_reason == (g_flash[0] == VERSION_OLD ?
          OTA_BOOT_STATE_V2_REASON_HEALTH_FAILED : OTA_BOOT_STATE_V2_REASON_NONE));
    CHECK(!app_capture_ota_handoff() && !(timer.ctrl & WATCHDOG_CTRL_ENABLE_BITS));
    app_reject_missing_ota_handoff();
    watchdog_driver_init(g_watchdog_timeout_ms_resolved);
    app_start_watchdog_task();
    exercise_runtime();
    transfer(true);
    puts(g_flash[0] == VERSION_OLD ? "healthy old" : "healthy new");
    return 0;
}
