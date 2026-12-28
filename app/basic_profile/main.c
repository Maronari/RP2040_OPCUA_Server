/**
 * @file
 * @brief FreeRTOS application entry point for the `basic_profile` device
 *        profile: bare-metal startup, `InitTask` service/task bootstrap
 *        sequencing, and FreeRTOS hook implementations (fault/OOM/stack
 *        overflow handling).
 *
 * Responsibilities:
 * - `main()`: minimal pre-scheduler bring-up (clocks, LED, stdio/USB
 *   console wait, PSRAM allocator, lwIP PSRAM heap, exception handlers),
 *   then creates `InitTask` and starts the FreeRTOS scheduler. Deliberately
 *   does almost nothing else directly — see `app_init_task()`.
 * - `app_init_task()`: the actual bootstrap task. Initializes every
 *   service (config, diagnostics, channels, network, sensors, history,
 *   security, time, alarms), arms the watchdog, initializes the OPC UA
 *   model configuration, creates the remaining worker tasks
 *   (`NetworkTask`/`SensorTask`/`TimeTask`/`AlarmTask`/`OpcUaTask`/
 *   `WatchdogTask` on a confirmed boot), then deletes itself.
 * - Static device profile configuration (`g_basic_profile`): the
 *   compile-time default configuration seeded into `config_service_init()`.
 * - FreeRTOS hook implementations required by `FreeRTOSConfig.h`
 *   (`vApplicationMallocFailedHook`, `vApplicationGetIdleTaskMemory`,
 *   `vApplicationGetTimerTaskMemory`, `vApplicationStackOverflowHook`) and
 *   the project's `configASSERT` handler (`app_assert_handler`).
 *
 * Ownership:
 * Owns the six FreeRTOS worker tasks created here (`InitTask` transiently,
 * then `NetworkTask`, `SensorTask` (unconditionally as of v0.5.0 T4 -- a
 * transaction that activates the very first channel on a previously
 * channel-less device must have a task to hand polling off to, and an idle
 * `SensorTask` with zero channels simply polls nothing at negligible cost,
 * the same as after every channel is later removed), `TimeTask`,
 * `AlarmTask`, `OpcUaTask`, `WatchdogTask`) and the watchdog
 * kick/enable state (`g_watchdog_kick_enabled`,
 * `g_watchdog_timeout_ms_resolved`). Does not own any service's internal
 * state — this file only sequences service `_init()` calls.
 *
 * Concurrency:
 * `main()` runs pre-scheduler, single-threaded. `app_init_task()` runs as
 * FreeRTOS task `"InitTask"` at the highest application priority
 * (`INIT_TASK_PRIORITY`) but only briefly — it deletes itself
 * (`vTaskDelete(NULL)`) once all services/tasks are created. All service
 * `_init()` calls happen sequentially inside `InitTask`, before any worker
 * task runs, so there is no cross-task race during this phase. Fault/hook
 * handlers (`app_hardfault_handler` and friends, `vApplicationStackOverflowHook`,
 * `vApplicationMallocFailedHook`) may run from arbitrary task or exception
 * context and never return — see `docs/code/startup-flow.md` and
 * `docs/code/freertos.md` for the full task table and ordering notes,
 * including the inherited watchdog during an OTA candidate boot.
 */

#include <stdio.h>
#include <string.h>

#include <FreeRTOS.h>
#include <task.h>

#include "hardware/exception.h"
#include "hardware/structs/timer.h"
#if defined(OTA_BOOT_POLICY_TEST_ONLY)
#include "hardware/structs/watchdog.h"
#endif
#include "pico/stdio.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"

#include "drivers/led_driver.h"
#include "drivers/flash_operation_coordinator.h"
#include "drivers/platform_clock.h"
#include "drivers/watchdog_driver.h"
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
#include "drivers/tps3851_watchdog_driver.h"
#endif
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
#include "opcua_model/opcua_model.h"
#endif
#include "ota/ota_flash.h"
#include "lwip_psram_heap.h"
#include "psram_allocator.h"
#include "services/alarm_service.h"
#include "services/audit_journal_service.h"
#include "services/channel_manager.h"
#include "services/config_service.h"
#include "services/config_import_service.h"
#include "services/diag_service.h"
#include "services/device_channels.h"
#include "services/firmware_update_service.h"
#include "services/history_service.h"
#include "services/benchmark_profile.h"
#include "services/benchmark_timing.h"
#include "services/resource_exhaustion_test.h"
#include "services/network_manager.h"
#include "services/ota_boot_window.h"
#include "services/maintenance_service.h"
#include "services/ota_measurement.h"
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
#include "services/security_identity_import_service.h"
#include "services/security_service.h"
#include "services/security_trust_import_service.h"
#endif
#include "services/sensor_manager.h"
#include "services/supervision_service.h"
#include "services/time_service.h"
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
#include "device_identity_provisioning.h"
#endif
#include "industrial_board_bindings.h"
#include "industrial_seed_config.h"

#define STACK_DEPTH_BYTES(byte_count) ((configSTACK_DEPTH_TYPE)(((byte_count) + sizeof(StackType_t) - 1u) / sizeof(StackType_t)))

#define NETWORK_TASK_STACK_SIZE STACK_DEPTH_BYTES(4u * 1024u)
#define SENSOR_TASK_STACK_SIZE STACK_DEPTH_BYTES(2u * 1024u)
#define TIME_TASK_STACK_SIZE STACK_DEPTH_BYTES(2u * 1024u)
#define ALARM_TASK_STACK_SIZE STACK_DEPTH_BYTES(2u * 1024u)
#define WATCHDOG_TASK_STACK_SIZE STACK_DEPTH_BYTES(1u * 1024u)
/* v0.6.1 audit journal writer; watermark to measure on the reference board. */
#define AUDIT_TASK_STACK_SIZE STACK_DEPTH_BYTES(2u * 1024u)
#define OTA_BOOT_WINDOW_STACK_SIZE STACK_DEPTH_BYTES(7u * 1024u)
#define INIT_TASK_STACK_SIZE STACK_DEPTH_BYTES(6u * 1024u)
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
#define OPCUA_TASK_STACK_SIZE STACK_DEPTH_BYTES(64u * 1024u)
#endif
#define APP_DEFAULT_WATCHDOG_TIMEOUT_MS 80000u

#define fflush(_stream) stdio_flush()

#define INIT_TASK_PRIORITY 4
#define NETWORK_TASK_PRIORITY 2
#define SENSOR_TASK_PRIORITY 3
#define TIME_TASK_PRIORITY 3
#define ALARM_TASK_PRIORITY 3
#define WATCHDOG_TASK_PRIORITY 3
/* Lowest application priority: Flash writes never preempt client or sensor work. */
#define AUDIT_TASK_PRIORITY 1
#define OTA_BOOT_WINDOW_TASK_PRIORITY (INIT_TASK_PRIORITY + 1)
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
#define OPCUA_TASK_PRIORITY 1
#endif

#ifndef DEVICE_PROFILE_FW_REVISION
#define DEVICE_PROFILE_FW_REVISION "dev"
#endif

#ifndef DEVICE_PROFILE_HW_REVISION
#define DEVICE_PROFILE_HW_REVISION "unknown"
#endif

#ifndef DEVICE_PROFILE_BUILD_TIME
#define DEVICE_PROFILE_BUILD_TIME __DATE__ " " __TIME__
#endif

#ifndef DEVICE_PROFILE_GIT_HASH
#define DEVICE_PROFILE_GIT_HASH "unknown"
#endif

#ifdef PICO_DEFAULT_LED_PIN
#define DEVICE_PROFILE_LED_PIN PICO_DEFAULT_LED_PIN
#else
#define DEVICE_PROFILE_LED_PIN 25
#endif

/** Compile-time default device profile configuration for this device
 * target, passed to `config_service_init()` as the seed configuration used
 * when no persisted configuration is found (see `services/config_service.h`
 * for `device_profile_config_t` field semantics). Single channel: internal
 * RP2350 temperature sensor. Immutable at runtime. */
static const device_profile_config_t g_basic_profile = {
    .manufacturer = "RP2 OPC UA",
    .model = "BasicFirmwareProfile",
    .serial_number = "",
    .hw_revision = DEVICE_PROFILE_HW_REVISION,
    .fw_revision = DEVICE_PROFILE_FW_REVISION,
    .build_time = DEVICE_PROFILE_BUILD_TIME,
    .git_hash = DEVICE_PROFILE_GIT_HASH,
    .device_name = "RP2 Basic Device",
    .opcua_hostname = "rp2-basic-profile",
    .ntp_server = "pool.ntp.org",
    .mqtt_broker_url = "opc.mqtt://127.0.0.1:1883",
    .mqtt_topic_root = "devices/rp2-basic-profile",
    .enable_heap_diagnostics = true,
    .enable_task_diagnostics = true,
    .enable_alarm_ack_method = true,
    .enable_mqtt_pubsub = false,
    .mqtt_pubsub_use_json = true,
    .opcua_port = 4840,
    .timezone_offset_minutes = 0,
    .watchdog_timeout_ms = APP_DEFAULT_WATCHDOG_TIMEOUT_MS,
    .mac = {0x00, 0x08, 0xDC, 0x12, 0x34, 0x56},
    .network_mode = NETWORK_MODE_DHCP,
    .static_ip = {192, 168, 1, 42},
    .static_netmask = {255, 255, 255, 0},
    .static_gateway = {192, 168, 1, 0},
    .static_dns = {8, 8, 8, 8},
    .channels = {
        {
            .in_use = 1u,
            .kind = (uint8_t)TELEMETRY_CHANNEL_KIND_ANALOG,
            .value_type = (uint8_t)TELEMETRY_CHANNEL_VALUE_FLOAT,
            .driver_id = (uint8_t)CONFIG_CHANNEL_DRIVER_INTERNAL_TEMP,
            .id = DEVICE_CHANNEL_ID_TEMPERATURE_1,
            .name = DEVICE_CHANNEL_NAME_TEMPERATURE_1,
            .description = "Internal temperature telemetry channel",
            .unit = "degC",
            .flags = TELEMETRY_CHANNEL_FLAG_ENABLED |
                     TELEMETRY_CHANNEL_FLAG_HISTORIZED |
                     TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED,
            .settings = {
                .enabled = true,
                .sample_period_ms = 1000u,
                .publish_period_ms = 1000u,
                .history_interval_ms = 1000u,
                .scale = 1.0,
                .offset = 0.0,
                .warning_threshold = 60.0,
                .critical_threshold = 75.0,
            },
        },
    }};

/** Effective watchdog timeout in milliseconds, resolved once in
 * `app_init_task()` (`app_resolve_watchdog_timeout_ms()`) and read by
 * `watchdog_task` to compute its kick interval. Written once during
 * startup, read-only afterward — no synchronization needed. */
static uint32_t g_watchdog_timeout_ms_resolved = 0u;
static uint64_t g_ota_handoff_generation;
static uint64_t g_ota_handoff_sample_us;
static uint32_t g_ota_handoff_elapsed_us;
static uint32_t g_ota_handoff_image_crc32;
/** Gate for `watchdog_task`'s periodic `watchdog_driver_kick()` calls.
 * Set false by `app_stop_watchdog_kicks()` from any fault path (HardFault,
 * assert, malloc failure, stack overflow) so the hardware watchdog is
 * deliberately left un-kicked, forcing a watchdog reset as the recovery
 * mechanism. `volatile` because it is written from fault/exception context
 * and read from `watchdog_task`. */
static volatile bool g_watchdog_kick_enabled = true;

#if RP2_BENCHMARK_PROFILE_ENABLED
/* App-owned USB console adapter.  SensorTask asks for at most one byte while
 * idle; once warmup starts it performs no console I/O until capture ends. */
static char g_benchmark_console_command[32];
static size_t g_benchmark_console_command_length;
static bool g_benchmark_console_discard_line;
static char g_benchmark_timing_output_buffer[512];
static size_t g_benchmark_timing_output_length;

static bool app_benchmark_timing_flush_output(void)
{
    int written;

    if (g_benchmark_timing_output_length == 0u)
    {
        return true;
    }
    written = printf("%.*s", (int)g_benchmark_timing_output_length, g_benchmark_timing_output_buffer);
    g_benchmark_timing_output_length = 0u;
    return written >= 0;
}

static benchmark_timing_control_t app_benchmark_timing_control_poll(void *context)
{
    (void)context;
    /* Drain a bounded burst so a command does not take sixteen 1 Hz polls to
     * arrive, while keeping idle console work bounded outside capture. */
    for (size_t consumed = 0u; consumed < sizeof(g_benchmark_console_command); ++consumed)
    {
        const int received = getchar_timeout_us(0u);

        if (received == PICO_ERROR_TIMEOUT)
        {
            return BENCHMARK_TIMING_CONTROL_NONE;
        }
        if (received == '\r')
        {
            continue;
        }
        if (received == '\n')
        {
            const bool start = !g_benchmark_console_discard_line &&
                               strcmp(g_benchmark_console_command, "benchmark start") == 0;
            const bool dump = !g_benchmark_console_discard_line &&
                              strcmp(g_benchmark_console_command, "benchmark dump") == 0;

            g_benchmark_console_command_length = 0u;
            g_benchmark_console_command[0] = '\0';
            g_benchmark_console_discard_line = false;
            if (start)
            {
                return BENCHMARK_TIMING_CONTROL_START;
            }
            if (dump)
            {
                return BENCHMARK_TIMING_CONTROL_DUMP;
            }
            continue;
        }
        if (!g_benchmark_console_discard_line &&
            g_benchmark_console_command_length + 1u < sizeof(g_benchmark_console_command))
        {
            g_benchmark_console_command[g_benchmark_console_command_length++] = (char)received;
            g_benchmark_console_command[g_benchmark_console_command_length] = '\0';
        }
        else
        {
            /* Ignore every byte through newline after overflow: no suffix of
             * an overlong command may be accepted as a fresh command. */
            g_benchmark_console_discard_line = true;
        }
    }
    return BENCHMARK_TIMING_CONTROL_NONE;
}

static bool app_benchmark_timing_output(const char *bytes, size_t length, void *context)
{
    (void)context;
    while (length > 0u)
    {
        const size_t available = sizeof(g_benchmark_timing_output_buffer) - g_benchmark_timing_output_length;
        const size_t copy_length = length < available ? length : available;

        memcpy(&g_benchmark_timing_output_buffer[g_benchmark_timing_output_length], bytes, copy_length);
        g_benchmark_timing_output_length += copy_length;
        bytes += copy_length;
        length -= copy_length;
        if (g_benchmark_timing_output_length == sizeof(g_benchmark_timing_output_buffer) &&
            !app_benchmark_timing_flush_output())
        {
            return false;
        }
    }
    if (g_benchmark_timing_output_length > 0u &&
        g_benchmark_timing_output_buffer[g_benchmark_timing_output_length - 1u] == '\n')
    {
        if (!app_benchmark_timing_flush_output())
        {
            return false;
        }
        fflush(stdout);
    }
    return true;
}
#endif

#if RP2_RESOURCE_EXHAUSTION_TEST_ENABLED
/* InitTask is the only runnable application task in this test-only profile.
 * Accumulate the known-bounded document before one USB write so a failed
 * writer cannot leave a result interleaved with a partial document. */
static char g_resource_exhaustion_json[RESOURCE_EXHAUSTION_TEST_JSON_MAX_BYTES + 1u];
static size_t g_resource_exhaustion_json_length;

static bool app_resource_exhaustion_output(const char *bytes, size_t length, void *context)
{
    (void)context;
    if (bytes == NULL ||
        length > sizeof(g_resource_exhaustion_json) - 1u - g_resource_exhaustion_json_length)
    {
        return false;
    }
    memcpy(&g_resource_exhaustion_json[g_resource_exhaustion_json_length], bytes, length);
    g_resource_exhaustion_json_length += length;
    g_resource_exhaustion_json[g_resource_exhaustion_json_length] = '\0';
    return true;
}
#endif

static void app_stop_watchdog_kicks(const char *reason);

/**
 * @brief Blocks (up to 15s) for a USB CDC console to connect before
 *        continuing boot, so early boot log lines are not lost.
 *
 * If a console does connect, waits an additional 500ms to let the host
 * terminal finish attaching before the first real log output. Always
 * returns eventually (never blocks forever) so a device with no attached
 * console still boots normally after the timeout.
 */
static void app_wait_for_usb_console(void)
{
    const absolute_time_t deadline = make_timeout_time_ms(15000);

    while (!stdio_usb_connected() && !time_reached(deadline))
    {
        sleep_ms(50);
    }

    if (stdio_usb_connected())
    {
        sleep_ms(500);
    }
}

/**
 * @brief Initializes the PSRAM heap allocator used by open62541 and logs the
 *        result.
 *
 * @note Not fatal on failure: open62541 falls back to SRAM allocation if
 *       PSRAM is unavailable; boot continues either way.
 */
static void app_init_psram_allocator(void)
{
    if (psram_allocator_init())
    {
        printf("[PSRAM]\t\tready total=%u free=%u largest=%u\n",
               (unsigned)psram_total_size(),
               (unsigned)psram_free_size(),
               (unsigned)psram_largest_free_block());
    }
    else
    {
        printf("[PSRAM]\t\tunavailable; open62541 allocator will use SRAM fallback\n");
    }
    fflush(stdout);
}

/**
 * @brief Terminal, non-returning fault loop: either blinks the onboard LED
 *        at @p blink_period_ms or busy-spins forever.
 *
 * The watchdog is expected to already be stopped by the caller (see
 * `app_stop_watchdog_kicks()`) so this loop is deliberately never fed,
 * making a watchdog reset the actual recovery mechanism rather than
 * anything this function does itself.
 *
 * @param blink_led If true and the LED driver is initialized, blink the LED
 *        as a visible fault indicator; otherwise spin with
 *        `tight_loop_contents()`.
 * @param blink_period_ms Delay between LED toggles, in milliseconds.
 * @note Never returns.
 */
static void app_fault_loop(bool blink_led, uint32_t blink_period_ms)
{
    while (1)
    {
        if (blink_led && led_driver_is_initialized())
        {
            led_driver_toggle();
            sleep_ms(blink_period_ms);
        }
        else
        {
            tight_loop_contents();
        }
    }
}

/**
 * @brief Common fatal-error entry point: stops watchdog kicks, logs @p tag,
 *        then blinks the LED forever.
 *
 * Shared by every fault path in this file (hardfault/bus/usage/mem/secure
 * fault handlers, `app_assert_handler()`, PSRAM/heap init failures,
 * `vApplicationMallocFailedHook()`, `vApplicationStackOverflowHook()`).
 *
 * @param tag Short identifier logged as `[<tag>] fatal trap`; NULL is
 *        logged as `"FAULT"`.
 * @param blink_period_ms LED blink period passed through to
 *        `app_fault_loop()`.
 * @note Never returns. May be called from exception/interrupt context (a
 *       hard-fault handler) as well as task context.
 */
static void app_fault_trap(const char *tag, uint32_t blink_period_ms)
{
    app_stop_watchdog_kicks(tag);
    printf("[%s]\t\tfatal trap\n", tag != NULL ? tag : "FAULT");
    fflush(stdout);
    app_fault_loop(true, blink_period_ms);
}

/**
 * @brief RP2040-target HardFault exception handler, installed via
 *        `exception_set_exclusive_handler()` by
 *        `app_install_exception_handlers()`.
 *
 * @note Runs in exception (fault) context, not a FreeRTOS task; never
 *       returns.
 */
static void app_hardfault_handler(void)
{
    app_fault_trap("HardFault", 50u);
}

#if PICO_RP2350
/**
 * @brief RP2350 MemManage fault handler. Currently unused: on RP2350
 *        `app_install_exception_handlers()` intentionally leaves the
 *        SDK-installed vectors in place, so this function is never wired
 *        up (see that function's comment). Kept for future use.
 */
static void app_memmanage_handler(void)
{
    app_fault_trap("MemManage", 75u);
}

/** @brief RP2350 BusFault handler; currently unused, see
 * `app_memmanage_handler()`. */
static void app_busfault_handler(void)
{
    app_fault_trap("BusFault", 75u);
}

/** @brief RP2350 UsageFault handler; currently unused, see
 * `app_memmanage_handler()`. */
static void app_usagefault_handler(void)
{
    app_fault_trap("UsageFault", 75u);
}

/** @brief RP2350 SecureFault handler; currently unused, see
 * `app_memmanage_handler()`. */
static void app_securefault_handler(void)
{
    app_fault_trap("SecureFault", 75u);
}
#endif

/**
 * @brief Installs `app_hardfault_handler()` as the exclusive HardFault
 *        handler, on non-RP2350 targets only.
 *
 * @note On `PICO_RP2350`, this is a deliberate no-op: the RP2350
 *       Non-Secure-build SDK-installed exception vectors are left in place
 *       to avoid interfering with USB bring-up while debugging early boot.
 *       This means `app_memmanage_handler()`/`app_busfault_handler()`/
 *       `app_usagefault_handler()`/`app_securefault_handler()` and even
 *       `app_hardfault_handler()` are **not installed** on RP2350 builds
 *       despite being defined above.
 */
static void app_install_exception_handlers(void)
{
#if PICO_RP2350
    /* On RP2350 NS builds, leaving the SDK-installed exception vectors in place
       avoids interfering with the USB bring-up path while debugging early boot. */
    return;
#else
    exception_set_exclusive_handler(HARDFAULT_EXCEPTION, app_hardfault_handler);
#endif
}

/**
 * @brief Logs current and historical-minimum FreeRTOS heap free bytes,
 *        tagged with @p stage.
 *
 * @param stage Label identifying the calling point (e.g. "After services
 *        init"), logged verbatim.
 */
static void print_heap_usage(const char *stage)
{
    printf("[APP]\t\t%s, free heap=%u, min ever free=%u\n",
           stage,
           (unsigned)xPortGetFreeHeapSize(),
           (unsigned)xPortGetMinimumEverFreeHeapSize());
    fflush(stdout);
}

/**
 * @brief Reads and logs the current OTA state record for diagnostics, once
 *        early in `main()`.
 *
 * Read-only diagnostic for legacy state.
 */
static void app_log_ota_state(void)
{
    ota_state_record_t record;

    if (!ota_flash_read_state(&record))
    {
        printf("[APP]\t\tOTA state: empty or invalid\n");
        fflush(stdout);
        return;
    }

    printf("[APP]\t\tOTA state=%s image_size=%lu crc32=0x%08lx version=%lu\n",
           ota_state_to_string(record.state),
           (unsigned long)record.image_size,
           (unsigned long)record.image_crc32,
           (unsigned long)record.version_number);
    printf("[APP]\t\tOTA staged_offset=0x%08lx staged_size=0x%08lx last_error=%s attempts=%lu\n",
           (unsigned long)record.staged_bank_offset,
           (unsigned long)record.staged_bank_size,
           ota_error_to_string(record.last_error),
           (unsigned long)record.boot_attempts);
    fflush(stdout);
}

static void app_ota_trace(uint32_t checkpoint)
{
#if defined(OTA_BOOT_POLICY_TEST_ONLY)
    if (watchdog_hw->scratch[0] == UINT32_C(0x3641544f))
    {
        watchdog_hw->scratch[1] = UINT32_C(0x54330000) | checkpoint;
    }
#else
    (void)checkpoint;
#endif
}

static void app_ota_reset(void)
{
    watchdog_driver_reset_ota();
    while (true)
    {
        tight_loop_contents();
    }
}

static bool app_capture_ota_handoff(void)
{
    uint32_t remaining_us;
    g_ota_handoff_sample_us = time_us_64();
    if (!watchdog_driver_read_ota_handoff(&g_ota_handoff_generation, &remaining_us,
                                          &g_ota_handoff_image_crc32))
    {
        return false;
    }
    if (remaining_us > WATCHDOG_DRIVER_OTA_PERIOD_US ||
        remaining_us < WATCHDOG_DRIVER_OTA_PERIOD_US - WATCHDOG_DRIVER_OTA_ADOPTION_US)
    {
        app_ota_trace(1u);
        app_ota_reset();
    }
    g_ota_handoff_elapsed_us = WATCHDOG_DRIVER_OTA_PERIOD_US - remaining_us;
    ota_boot_window_enter();
    app_ota_trace(2u);
    return true;
}

static uint64_t app_ota_elapsed_us(uint64_t now_us)
{
    return now_us >= g_ota_handoff_sample_us
               ? now_us - g_ota_handoff_sample_us + g_ota_handoff_elapsed_us
               : UINT64_MAX;
}

static void app_reject_missing_ota_handoff(void)
{
    ota_boot_state_v2_record_t state;
    if (ota_flash_read_boot_state_v2(&state) &&
        state.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED)
    {
        app_ota_reset();
    }
}

/**
 * @brief Creates a FreeRTOS task and registers it with the diagnostics
 *        service, logging success or failure.
 *
 * Wraps `xTaskCreate()` with no task parameter (`pvParameters = NULL`) and
 * registers the resulting handle via `diag_service_register_task()` so it
 * shows up in task diagnostics (stack high-watermark, etc.). Used for every
 * worker task created by `app_init_task()` except `WatchdogTask`, which is
 * created directly with a parameter.
 *
 * @param entry_point Task entry function.
 * @param name Task name; also used as the diagnostics registration key.
 * @param stack_size Stack depth, in `StackType_t` words (see
 *        `STACK_DEPTH_BYTES()`).
 * @param priority FreeRTOS task priority.
 * @param out_handle Receives the created task handle on success. Must not
 *        be NULL (dereferenced via `*out_handle` on success).
 * @return true if the task was created; false if `xTaskCreate()` failed
 *         (typically heap exhaustion) — logged but not fatal to the caller.
 */
static bool create_task(TaskFunction_t entry_point,
                        const char *name,
                        configSTACK_DEPTH_TYPE stack_size,
                        UBaseType_t priority,
                        TaskHandle_t *out_handle)
{
    if (xTaskCreate(entry_point, name, stack_size, NULL, priority, out_handle) != pdPASS)
    {
        diag_service_set_last_fault_code(DIAG_FAULT_CODE_MALLOC_FAILED);
        printf("[APP]\t\tFailed to create task %s, free heap=%u, min ever free=%u\n",
               name,
               (unsigned)xPortGetFreeHeapSize(),
               (unsigned)xPortGetMinimumEverFreeHeapSize());
        fflush(stdout);
        app_stop_watchdog_kicks("required task creation failed");
        app_fault_loop(true, 250u);
        return false;
    }

    diag_service_register_task(name, *out_handle);
    printf("[APP]\t\tCreated task %s, stack=%u, free heap=%u\n",
           name,
           (unsigned)stack_size,
           (unsigned)xPortGetFreeHeapSize());
    fflush(stdout);
    return true;
}

/**
 * @brief Resolves the effective watchdog timeout: the configured value if
 *        non-zero, otherwise `APP_DEFAULT_WATCHDOG_TIMEOUT_MS`.
 *
 * @param config Active device profile configuration; may be NULL (falls
 *        back to the default).
 * @return Watchdog timeout in milliseconds, always non-zero.
 */
static uint32_t app_resolve_watchdog_timeout_ms(const device_profile_config_t *config)
{
    if (config != NULL && config->watchdog_timeout_ms > 0u)
    {
        return config->watchdog_timeout_ms;
    }

    return APP_DEFAULT_WATCHDOG_TIMEOUT_MS;
}

/**
 * @brief Permanently disables `watchdog_task`'s periodic kicks, so the
 *        hardware watchdog will reset the device instead of the current
 *        fault being silently survived.
 *
 * Called from every fault path (`app_fault_trap()`, `app_assert_handler()`,
 * `vApplicationMallocFailedHook()`, `vApplicationStackOverflowHook()`)
 * before entering a terminal loop. Idempotent; safe to call multiple times
 * or from exception context.
 *
 * @param reason Short description logged alongside the "watchdog armed for
 *        recovery" message; may be NULL.
 * @note Sets `g_watchdog_kick_enabled = false`, which `watchdog_task`
 *       polls; there is no explicit synchronization beyond the `volatile`
 *       qualifier on that flag.
 */
static void app_stop_watchdog_kicks(const char *reason)
{
    g_watchdog_kick_enabled = false;
    watchdog_driver_note_fatal();

    if (watchdog_driver_is_enabled())
    {
        printf("[APP]\t\tWatchdog armed for recovery%s%s\n",
               reason != NULL ? ": " : "",
               reason != NULL ? reason : "");
        fflush(stdout);
    }
}

#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
/**
 * @brief If build-time device identity assets are compiled in
 *        (`DEVICE_IDENTITY_PROVISIONING_ENABLED`), seeds them into a store
 *        that has no device identity.
 *
 * v0.6.1 P5 (docs/security-operations-policy.md): build assets seed an
 * empty store only (first boot, or after an unrecoverable-store reseed).
 * A stored identity -- including one installed by remote rotation, a
 * pending rotation, or the bootstrap identity -- is never overwritten, so a
 * reboot cannot roll a rotated identity back to the image's assets.  To
 * replace a stored identity use identity rotation, or the SWD recovery
 * procedure in the policy document.  No-op returning true when provisioning
 * is not compiled in.
 *
 * @return false only if seeding an empty store failed. Called from
 *         `app_init_task()`, logged but non-fatal on failure.
 * @note Writes Flash at most once: on the seeding boot.
 */
static bool provision_device_identity_if_configured(void)
{
#if DEVICE_IDENTITY_PROVISIONING_ENABLED
    security_service_blob_view_t current_certificate = {0};

    if (security_service_has_device_identity())
    {
        const bool same_certificate =
            security_service_get_device_certificate(&current_certificate) &&
            current_certificate.length == g_provisioned_device_certificate_length &&
            memcmp(current_certificate.data,
                   g_provisioned_device_certificate,
                   g_provisioned_device_certificate_length) == 0;

        printf(same_certificate ? "[APP]\t\tDevice identity already matches provisioned build assets\n"
                                : "[APP]\t\tStored device identity kept; build assets seed an empty store only\n");
        fflush(stdout);
        return true;
    }

    if (!security_service_seed_device_identity_if_missing(g_provisioned_device_certificate,
                                                          g_provisioned_device_certificate_length,
                                                          g_provisioned_device_private_key,
                                                          g_provisioned_device_private_key_length))
    {
        printf("[APP]\t\tDevice identity provisioning failed\n");
        fflush(stdout);
        return false;
    }

    printf("[APP]\t\tSeeded empty store with device identity from build assets\n");
    fflush(stdout);
#endif

    return true;
}

/**
 * @brief If a build-time trust list is compiled in
 *        (`DEVICE_TRUST_LIST_PROVISIONING_ENABLED`), seeds it into a store
 *        whose trust list is empty (v0.6.1 P5, see
 *        `provision_device_identity_if_configured()`).  A non-empty stored
 *        trust list, such as one imported remotely, is kept.
 *
 * @return false only if seeding an empty trust list failed. No-op (returns
 *         true) when provisioning is not compiled in.
 */
static bool provision_trust_list_if_configured(void)
{
#if DEVICE_TRUST_LIST_PROVISIONING_ENABLED
    security_service_blob_view_t current_trust_list = {0};

    if (security_service_get_trust_list(&current_trust_list))
    {
        const bool same_trust_list =
            current_trust_list.length == g_provisioned_trust_list_length &&
            memcmp(current_trust_list.data, g_provisioned_trust_list, g_provisioned_trust_list_length) == 0;

        printf(same_trust_list ? "[APP]\t\tTrust list already matches provisioned build assets\n"
                               : "[APP]\t\tStored trust list kept; build assets seed an empty store only\n");
        fflush(stdout);
        return true;
    }

    if (!security_service_seed_trust_list_if_empty(g_provisioned_trust_list,
                                                   g_provisioned_trust_list_length))
    {
        printf("[APP]\t\tTrust list provisioning failed\n");
        fflush(stdout);
        return false;
    }

    printf("[APP]\t\tSeeded empty store with trust list from build assets\n");
    fflush(stdout);
#endif

    return true;
}
#endif

/**
 * @brief FreeRTOS task entry point `"WatchdogTask"`: periodically kicks the
 *        hardware watchdog to keep the device from resetting.
 *
 * Poll at most every 250 ms (industrial 50 ms), sooner for short timeouts. Fatal stops
 * and OTA ownership veto the runtime decision independently.
 *
 * @param argument Unused (task created with `pvParameters = NULL`).
 * @note Runs for the lifetime of the application; never returns under
 *       normal operation.
 */
static void watchdog_task(void *argument)
{
    (void)argument;
    const uint32_t timeout_ms = watchdog_driver_get_timeout_ms();
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    /* Every second toggle is a falling WDI edge. */
    const uint32_t max_poll_ms = 50u;
#else
    const uint32_t max_poll_ms = 250u;
#endif
    const TickType_t delay_ticks = pdMS_TO_TICKS(timeout_ms > max_poll_ms * 2u ?
                                                max_poll_ms : timeout_ms / 2u);

    while (1)
    {
        if (!ota_boot_window_is_unconfirmed() && g_watchdog_kick_enabled)
        {
            const supervision_decision_t decision = supervision_evaluate();
            _Static_assert(SUPERVISION_COUNT <= 7, "persistent supervision mask");
            taskENTER_CRITICAL();
            if (g_watchdog_kick_enabled)
            {
                watchdog_driver_note_deadline(decision.feed_permitted ? 0 : (uint8_t)decision.expired);
            }
            taskEXIT_CRITICAL();
            if (decision.feed_permitted && g_watchdog_kick_enabled)
            {
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
                if (!tps3851_watchdog_driver_is_enabled())
                    tps3851_watchdog_driver_enable();
                tps3851_watchdog_driver_kick();
#endif
                watchdog_driver_kick();
            }
        }
        vTaskDelay(delay_ticks);
    }
}

static void app_start_watchdog_task(void)
{
    TaskHandle_t handle;
    if (watchdog_driver_is_enabled())
    {
#ifdef W5X00_DIAGNOSTIC_NO_OPCUA
        const bool opcua_enabled = false;
#else
        const bool opcua_enabled = true;
#endif
        if (ota_boot_window_is_unconfirmed() || !supervision_start_runtime(opcua_enabled))
        {
            app_stop_watchdog_kicks("runtime supervision start failed");
            return;
        }
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
        tps3851_watchdog_driver_init();
#endif
        create_task(watchdog_task, "WatchdogTask", WATCHDOG_TASK_STACK_SIZE,
                    WATCHDOG_TASK_PRIORITY, &handle);
    }
}

struct app_ota_commit_checkpoint {
    uint64_t deadline_us;
    uint32_t step;
};

static bool app_ota_commit_can_continue(void *context)
{
    struct app_ota_commit_checkpoint *checkpoint = context;
    app_ota_trace(0x9000u | ++checkpoint->step);
    return time_us_64() < checkpoint->deadline_us;
}

static bool app_confirm_ota(const ota_boot_state_v2_record_t *current)
{
    app_ota_trace(0x9101u);
    const uint8_t *const version = current->candidate + 28u;
    ota_boot_state_v2_record_t confirmed = {
        .generation = current->generation + 1u,
        .phase = OTA_BOOT_STATE_V2_PHASE_CONFIRMED,
        .confirmed_version_floor = (uint32_t)version[0] | ((uint32_t)version[1] << 8u) |
                                   ((uint32_t)version[2] << 16u) | ((uint32_t)version[3] << 24u),
        .policy_id = current->policy_id,
        .presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED,
    };
    memcpy(confirmed.confirmed, current->candidate, sizeof(confirmed.confirmed));
    const uint64_t start_us = time_us_64();
    struct app_ota_commit_checkpoint checkpoint = {
        .deadline_us = start_us + OTA_BOOT_WINDOW_COMMIT_BUDGET_US,
    };
    if (app_ota_elapsed_us(start_us) >=
            OTA_BOOT_WINDOW_CUTOFF_US - OTA_BOOT_WINDOW_COMMIT_BUDGET_US ||
        !watchdog_driver_feed_ota(OTA_BOOT_WINDOW_COMMIT_BUDGET_US))
    {
        app_ota_trace(0x9100u);
        return false;
    }
    const ota_flash_status_t status = ota_flash_write_boot_state_v2_checked(
        current, &confirmed, app_ota_commit_can_continue, &checkpoint);
    app_ota_trace(0x9200u | (uint32_t)status);
    return status == OTA_FLASH_STATUS_OK;
}

static void app_ota_boot_window_task(void *argument)
{
    (void)argument;
    app_ota_trace(3u);
    ota_boot_state_v2_record_t current;
    ota_boot_window_progress_t progress = {0};
    TickType_t wake = xTaskGetTickCount();
    uint64_t last_sample_us = g_ota_handoff_sample_us;
    uint64_t generation;
    uint32_t remaining_us;

    if (!ota_flash_read_boot_state_v2(&current) ||
        current.phase != OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED ||
        current.policy_id != OTA_BOOT_STATE_V2_POLICY_ID ||
        current.generation != g_ota_handoff_generation ||
        !watchdog_driver_read_ota_handoff(&generation, &remaining_us, NULL) ||
        generation != g_ota_handoff_generation ||
        remaining_us > WATCHDOG_DRIVER_OTA_PERIOD_US - g_ota_handoff_elapsed_us ||
        remaining_us < WATCHDOG_DRIVER_OTA_PERIOD_US - WATCHDOG_DRIVER_OTA_ADOPTION_US ||
        app_ota_elapsed_us(time_us_64()) > WATCHDOG_DRIVER_OTA_ADOPTION_US)
    {
        app_ota_trace(4u);
        app_ota_reset();
    }

    for (;;)
    {
        ota_boot_health_snapshot_t owners[OTA_BOOT_HEALTH_OWNER_COUNT];
        uint64_t now_us = time_us_64();
        if (!g_watchdog_kick_enabled || now_us <= last_sample_us)
        {
            app_ota_trace(5u);
            app_ota_reset();
        }
        last_sample_us = now_us;
        ota_boot_window_publish(OTA_BOOT_HEALTH_SCHEDULER, OTA_BOOT_HEALTH_READY, 0u);
        ota_boot_window_snapshot(owners);
        now_us = time_us_64();
        const ota_boot_window_decision_t decision =
            ota_boot_window_evaluate(&progress, now_us, app_ota_elapsed_us(now_us), owners);
        uint32_t health = 0u;
        for (unsigned owner = 0; owner < OTA_BOOT_HEALTH_OWNER_COUNT; ++owner)
        {
            health |= (uint32_t)owners[owner].state << (owner * 2u);
        }
        app_ota_trace(0x8000u | ((uint32_t)decision << 10u) | health);
        if (decision == OTA_BOOT_WINDOW_CONFIRM && app_confirm_ota(&current))
        {
#if defined(OTA_BOOT_POLICY_TEST_ONLY)
            const uint64_t confirmed_us = app_ota_elapsed_us(time_us_64());
            const unsigned stack_free_bytes =
                (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
            psram_allocator_stats_t psram_stats;
            const bool psram_valid = psram_allocator_get_stats(&psram_stats);
#endif
            /* The commit is durable. Transfer ownership before allowing any
             * persistent mutations or starting the runtime feed task. */
            watchdog_driver_clear_ota_handoff();
            watchdog_driver_init(g_watchdog_timeout_ms_resolved);
            if (!watchdog_driver_is_enabled())
            {
                app_ota_reset();
            }
            ota_boot_window_release();
            app_start_watchdog_task();
            /* Until the commit, USB output is disabled so a host cannot stall
             * the candidate or participate in its readiness decision. */
            stdio_init_all();
#if defined(OTA_BOOT_POLICY_TEST_ONLY)
            printf("[OTA] confirmed_us=%llu ready_us=%llu boot_window_stack_free_bytes=%u\n",
                   (unsigned long long)confirmed_us,
                   (unsigned long long)progress.ready_since_us, stack_free_bytes);
            if (psram_valid)
            {
                printf("[OTA] psram_peak_used_bytes=%u\n", (unsigned)psram_stats.peak_used_bytes);
            }
#endif
            vTaskDelete(NULL);
            return;
        }
        if (decision != OTA_BOOT_WINDOW_WAIT ||
            app_ota_elapsed_us(time_us_64()) >= OTA_BOOT_WINDOW_CUTOFF_US ||
            !watchdog_driver_feed_ota(WATCHDOG_DRIVER_OTA_PERIOD_US))
        {
            app_ota_reset();
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(OTA_BOOT_WINDOW_SAMPLE_MS));
    }
}

/**
 * @brief FreeRTOS task entry point `"InitTask"`: the actual application
 *        bootstrap sequence, running after the scheduler has started.
 *
 * Runs once, at `INIT_TASK_PRIORITY` (the highest application priority),
 * then self-deletes (`vTaskDelete(NULL)`). Sequence (fatal steps call
 * `app_fault_loop()` and never return; others only log on failure and
 * continue — see `docs/code/startup-flow.md` for the authoritative
 * step-by-step table):
 * 1. `flash_operation_coordinator_init()` — **fatal**.
 * 2. `config_service_init(&g_basic_profile)` — **fatal**; resolves
 *    `config_service_get()` for later use.
 * 3. `diag_service_init()`, `config_import_service_init()`,
 *    `firmware_update_service_init()`,
 *    `security_identity_import_service_init()`/
 *    `security_trust_import_service_init()` (OPC UA builds only).
 * 4. `channel_manager_init()` — **fatal**.
 * 5. `network_manager_init()`, `sensor_manager_init()` — log-only.
 * 6. History is optional on confirmed boots. Preserve candidate health checks.
 * 7. `security_service_init()` + build-time identity/trust provisioning
 *    (`provision_device_identity_if_configured()`/
 *    `provision_trust_list_if_configured()`) — log-only (OPC UA builds
 *    only).
 * 8. `time_service_init()`, `alarm_service_init()` — log-only.
 * 9. Resolve and arm the hardware watchdog
 *    (`watchdog_driver_init()`) — **armed here, before any worker task
 *    exists to kick it** until `WatchdogTask` is created in step 11.
 * 10. `opcua_model_init(&model_config)` — builds the in-memory OPC UA
 *     server configuration only; the actual `UA_Server` instance is created
 *     later inside `OpcUaTask` (OPC UA builds only).
 * 11. Create worker tasks via `create_task()`: `NetworkTask`, `SensorTask`
 *     (unconditionally as of v0.5.0 T4 -- see the file-level Ownership note),
 *     `TimeTask`, `AlarmTask` always; `OpcUaTask` (OPC UA builds only);
 *     `WatchdogTask` directly via `xTaskCreate()` if
 *     `watchdog_driver_is_enabled()`.
 * 12. On a candidate boot, OtaBootWindow confirms only after all owners
 *     publish sustained health and the new boot state is committed.
 * 13. `vTaskDelete(NULL)` — this task ceases to exist.
 *
 * @param argument Unused (task created with `pvParameters = NULL`).
 * @note Runs entirely in `InitTask` context; every service `_init()` call
 *       here executes sequentially before any worker task starts, so there
 *       is no cross-task race during this phase. Never returns (task
 *       deletes itself).
 */
static void app_init_task(void *argument)
{
    TaskHandle_t task_handle = NULL;
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
    opcua_model_config_t model_config;
#endif
    const device_profile_config_t *config = NULL;
    (void)argument;
    const bool unconfirmed = ota_boot_window_is_unconfirmed();
    if (!unconfirmed)
    {
        app_reject_missing_ota_handoff();
    }

    OTA_MEASUREMENT_EVENT("scheduler_running", "ok");

#if RP2_RESOURCE_EXHAUSTION_TEST_ENABLED
    {
        resource_exhaustion_test_result_t result;

        /* This profile has no persistent/config/network/OPC UA surface.  The
         * diag service is initialized before the baseline so its bounded
         * snapshot storage is not mistaken for exhaustion-test retention. */
        diag_service_init();
        g_resource_exhaustion_json_length = 0u;
        if (!resource_exhaustion_test_run(&result) ||
            !resource_exhaustion_test_write_json(&result,
                                                 app_resource_exhaustion_output,
                                                 NULL))
        {
            printf("{\"schemaVersion\":1,\"kind\":\"v052-resource-exhaustion\",\"error\":\"runner-output-failed\"}\n");
        }
        else
        {
            (void)printf("%.*s", (int)g_resource_exhaustion_json_length,
                         g_resource_exhaustion_json);
        }
        fflush(stdout);
        vTaskDelete(NULL);
        return;
    }
#endif

    if (!flash_operation_coordinator_init())
    {
        ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_FAILED, 1u);
        OTA_MEASUREMENT_EVENT("flash_coordinator", "failed");
        printf("[APP]\t\tFlash operation coordinator init failed\n");
        fflush(stdout);
        app_fault_loop(true, 250u);
    }
    OTA_MEASUREMENT_EVENT("flash_coordinator", "ok");

    /* The industrial pack seeds every AI/AO/DI/DO/UIC channel the board
     * provides; the reference pack seeds the single internal-temperature
     * channel. Either way this only applies when no persisted configuration
     * exists -- a configured device keeps its own. */
#if APP_INDUSTRIAL_SEED_AVAILABLE
    if (!config_service_init(&g_industrial_profile))
#else
    if (!config_service_init(&g_basic_profile))
#endif
    {
        ota_boot_window_publish(OTA_BOOT_HEALTH_CONFIGURATION, OTA_BOOT_HEALTH_FAILED, 1u);
        OTA_MEASUREMENT_EVENT("config_init", "failed");
        printf("[APP]\t\tConfiguration state allocation failed\n");
        fflush(stdout);
        app_fault_loop(true, 250u);
    }
    OTA_MEASUREMENT_EVENT("config_init", "ok");
    config = config_service_get();
    ota_boot_window_publish(OTA_BOOT_HEALTH_CONFIGURATION, OTA_BOOT_HEALTH_READY, 0u);

#if RP2_BENCHMARK_PROFILE_ENABLED
    printf("[BENCHMARK]\tTEST-ONLY profile=%s channels=%u rateHz=%u clients=%u events=%u history=%u securityNone=%u\n",
           RP2_BENCHMARK_PROFILE_ID, (unsigned)RP2_BENCHMARK_CHANNEL_COUNT,
           (unsigned)RP2_BENCHMARK_RATE_HZ, (unsigned)RP2_BENCHMARK_CLIENT_COUNT,
           (unsigned)RP2_BENCHMARK_EVENTS_ENABLED, (unsigned)RP2_BENCHMARK_HISTORY_ENABLED,
           (unsigned)RP2_BENCHMARK_SECURITY_NONE);
    fflush(stdout);
#endif

    diag_service_init();
    config_import_service_init();
    firmware_update_service_init();
    if (unconfirmed)
    {
        firmware_update_service_set_boot_diagnostic(g_ota_handoff_generation,
                                                      g_ota_handoff_image_crc32);
    }
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
    security_identity_import_service_init();
    security_trust_import_service_init();
#endif
    if (!channel_manager_init())
    {
        OTA_MEASUREMENT_EVENT("channel_init", "failed");
        printf("[APP]\t\tChannel registry PSRAM allocation failed\n");
        fflush(stdout);
        app_fault_loop(true, 250u);
    }
    OTA_MEASUREMENT_EVENT("channel_init", "ok");
#if RP2_BENCHMARK_PROFILE_ENABLED
    benchmark_timing_set_control(app_benchmark_timing_control_poll, NULL);
    benchmark_timing_set_output(app_benchmark_timing_output, NULL);
#endif
    diag_service_register_task("InitTask", xTaskGetCurrentTaskHandle());
    print_heap_usage("After services init");

    if (!network_manager_init())
    {
        OTA_MEASUREMENT_EVENT("network_init", "failed");
        printf("[APP]\t\tNetwork manager init failed\n");
    }
    else
    {
        OTA_MEASUREMENT_EVENT("network_init", "ok");
    }

    /* Must precede sensor_manager_init(): that call activates the running
     * configuration, which starts channel drivers -- and an SPI-attached or
     * UIC counter-mode driver that has not been handed its backing fails
     * start() with INVALID_STATE. A no-op unless industrial drivers are
     * compiled in, so the reference build touches no industrial peripheral. */
    if (!industrial_board_bindings_apply())
    {
        printf("[APP]\t\tIndustrial board bindings failed\n");
    }

    if (!sensor_manager_init())
    {
        printf("[APP]\t\tSensor manager init failed\n");
    }

    if (!history_service_init())
    {
        if (unconfirmed)
        {
            ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_FAILED, 2u);
            app_ota_reset();
        }
        OTA_MEASUREMENT_EVENT("history_init", "failed");
        printf("[APP]\t\tHistory service PSRAM allocation failed\n");
        fflush(stdout);
    }
    else
    {
        OTA_MEASUREMENT_EVENT("history_init", "ok");
    }

#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
    if (!security_service_init())
    {
        ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_FAILED, 3u);
        if (unconfirmed)
        {
            app_ota_reset();
        }
        OTA_MEASUREMENT_EVENT("security_init", "failed");
        printf("[APP]\t\tSecurity service init failed\n");
    }
    else if (!unconfirmed && !provision_device_identity_if_configured())
    {
        OTA_MEASUREMENT_EVENT("security_init", "failed");
        printf("[APP]\t\tProvisioned device identity could not be stored\n");
    }
    else if (!unconfirmed && !provision_trust_list_if_configured())
    {
        OTA_MEASUREMENT_EVENT("security_init", "failed");
        printf("[APP]\t\tProvisioned trust list could not be stored\n");
    }
    else
    {
        OTA_MEASUREMENT_EVENT("security_init", "ok");
    }
    if (unconfirmed && maintenance_service_init() != MAINTENANCE_SERVICE_RESULT_OK)
    {
        ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_FAILED, 4u);
        app_ota_reset();
    }
#endif

    if (!time_service_init())
    {
        printf("[APP]\t\tTime service init failed\n");
    }

    if (!alarm_service_init())
    {
        printf("[APP]\t\tAlarm service init failed\n");
    }

    g_watchdog_timeout_ms_resolved = app_resolve_watchdog_timeout_ms(config);
    if (!unconfirmed)
    {
        watchdog_driver_init(g_watchdog_timeout_ms_resolved);
    }
    ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_READY, 0u);
    printf("[APP]\t\tRunning FW=%s Build=%s Git=%s\n",
           DEVICE_PROFILE_FW_REVISION,
           DEVICE_PROFILE_BUILD_TIME,
           DEVICE_PROFILE_GIT_HASH);
    printf("[APP]\t\tWatchdog enabled, requested=%u ms effective=%u ms%s\n",
           (unsigned)g_watchdog_timeout_ms_resolved,
           (unsigned)watchdog_driver_get_timeout_ms(),
           (config != NULL && config->watchdog_timeout_ms == 0u) ? " (fallback default)" : "");
    fflush(stdout);

#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
    model_config.application_name = config->device_name;
    model_config.hostname = config->opcua_hostname;
    model_config.port = config->opcua_port;
    model_config.enable_alarm_methods = config->enable_alarm_ack_method;
    model_config.enable_heap_diagnostics = config->enable_heap_diagnostics;
    model_config.enable_task_diagnostics = config->enable_task_diagnostics;
    model_config.enable_mqtt_pubsub = config->enable_mqtt_pubsub;
    model_config.mqtt_pubsub_use_json = config->mqtt_pubsub_use_json;
    model_config.mqtt_broker_url = config->mqtt_broker_url;
    model_config.mqtt_topic_root = config->mqtt_topic_root;
    if (!opcua_model_init(&model_config))
    {
        if (unconfirmed)
        {
            app_ota_reset();
        }
        printf("[APP]\t\tOPC UA model init failed\n");
        fflush(stdout);
    }
#endif

    /* v0.6.1: persistent security audit journal writer. It defers Flash
     * writes itself while the OTA boot is unconfirmed (design D7). */
    create_task(audit_journal_service_task, "AuditTask", AUDIT_TASK_STACK_SIZE, AUDIT_TASK_PRIORITY, &task_handle);
    create_task(network_manager_task, "NetworkTask", NETWORK_TASK_STACK_SIZE, NETWORK_TASK_PRIORITY, &task_handle);

    /* v0.5.0 T4: create unconditionally, not gated on channel_manager_count()
     * > 0 at this boot instant. A later transaction can activate the first
     * channel on a previously channel-less device, and that transaction has
     * no other point at which to create this task -- an idle SensorTask
     * polling zero channels is cheap, and is already what happens whenever
     * every channel is later removed down to zero. */
    create_task(sensor_manager_task, "SensorTask", SENSOR_TASK_STACK_SIZE, SENSOR_TASK_PRIORITY, &task_handle);

    create_task(time_service_task, "TimeTask", TIME_TASK_STACK_SIZE, TIME_TASK_PRIORITY, &task_handle);
    create_task(alarm_service_task, "AlarmTask", ALARM_TASK_STACK_SIZE, ALARM_TASK_PRIORITY, &task_handle);
#ifndef W5X00_DIAGNOSTIC_NO_OPCUA
    create_task(opcua_model_task, "OpcUaTask", OPCUA_TASK_STACK_SIZE, OPCUA_TASK_PRIORITY, &task_handle);
#endif

    if (!unconfirmed)
    {
        app_start_watchdog_task();
    }

    print_heap_usage("Init task complete");
    OTA_MEASUREMENT_STACK_EVENT("init_stack",
                                (uint64_t)uxTaskGetStackHighWaterMark(NULL) *
                                    sizeof(StackType_t));
    OTA_MEASUREMENT_EVENT("init_complete", "ok");
    vTaskDelete(NULL);
}

/**
 * @brief Application entry point. Performs the minimal pre-scheduler
 *        bring-up, then hands off almost all initialization to `InitTask`.
 *
 * Sequence: `platform_clock_init()` -> `led_driver_init()` ->
 * `stdio_init_all()` -> `app_wait_for_usb_console()` (<=15s) ->
 * `app_init_psram_allocator()` -> `app_install_exception_handlers()` ->
 * `lwip_psram_heap_init()` (**fatal** via `app_fault_trap()` on failure) ->
 * log boot banner + `app_log_ota_state()` -> create `"InitTask"`
 * (**fatal** via `app_fault_loop()` if task creation fails) ->
 * `vTaskStartScheduler()`.
 *
 * All storage, network, service, and OPC UA initialization happens inside
 * `InitTask` *after* the scheduler starts — `main()` does not perform any
 * of it directly. See `docs/code/startup-flow.md` for the full flowchart.
 *
 * @return Never returns under normal operation: `vTaskStartScheduler()`
 *         does not return once the scheduler is running; the trailing
 *         `tight_loop_contents()` loop is a defensive catch-all for the
 *         (should-be-impossible) case that it does.
 */
int main(void)
{
    const bool unconfirmed = app_capture_ota_handoff();
    TaskHandle_t init_task_handle = NULL;
#if FIRMWARE_OTA_MEASUREMENT
    const uint64_t main_enter_us = time_us_64();
#endif

    benchmark_timing_note_boot_started();
    platform_clock_init();
    led_driver_init(DEVICE_PROFILE_LED_PIN);
    if (!unconfirmed)
    {
        stdio_init_all();
        app_wait_for_usb_console();
    }
    OTA_MEASUREMENT_EVENT_AT("main_enter", "ok", main_enter_us);
    OTA_MEASUREMENT_EVENT("console_ready", "ok");
    app_init_psram_allocator();
    app_install_exception_handlers();
#if !RP2_RESOURCE_EXHAUSTION_TEST_ENABLED
    if (!lwip_psram_heap_init())
    {
        app_fault_trap("lwIP PSRAM heap unavailable", 200u);
    }
#endif

    printf("[APP]\t\tBooting %s FW=%s HW=%s Build=%s Git=%s\n",
           g_basic_profile.device_name,
           DEVICE_PROFILE_FW_REVISION,
           DEVICE_PROFILE_HW_REVISION,
           DEVICE_PROFILE_BUILD_TIME,
           DEVICE_PROFILE_GIT_HASH);
#ifdef W5X00_DIAGNOSTIC_NO_OPCUA
    printf("[APP] Network diagnostic build: OPC UA disabled\n");
#endif
    fflush(stdout);
    app_log_ota_state();

    if (unconfirmed &&
        xTaskCreate(app_ota_boot_window_task, "OtaBootWindow", OTA_BOOT_WINDOW_STACK_SIZE,
                    NULL, OTA_BOOT_WINDOW_TASK_PRIORITY, NULL) != pdPASS)
    {
        app_ota_reset();
    }

    if (xTaskCreate(app_init_task,
                    "InitTask",
                    INIT_TASK_STACK_SIZE,
                    NULL,
                    INIT_TASK_PRIORITY,
                    &init_task_handle) != pdPASS)
    {
        diag_service_set_last_fault_code(DIAG_FAULT_CODE_MALLOC_FAILED);
        printf("[APP]\t\tFailed to create InitTask, free heap=%u, min ever free=%u\n",
               (unsigned)xPortGetFreeHeapSize(),
               (unsigned)xPortGetMinimumEverFreeHeapSize());
        fflush(stdout);
        app_fault_loop(true, 250u);
    }

    printf("[APP]\t\tStarting scheduler\n");
    fflush(stdout);
    vTaskStartScheduler();

    while (1)
    {
        tight_loop_contents();
    }
}

/**
 * @brief Project-wide assertion failure handler (wired up as the
 *        `configASSERT`/project assert target in `FreeRTOSConfig.h`).
 *
 * Stops watchdog kicks, logs the failing file/line, then enters the
 * terminal fault loop. Not declared `static` because it is referenced from
 * `FreeRTOSConfig.h` (outside this translation unit); no header in this
 * file's assigned scope declares it.
 *
 * @param file Source file of the failed assertion; NULL logged as
 *        `"unknown"`.
 * @param line Source line of the failed assertion.
 * @note Never returns. May be invoked from any task or interrupt context
 *       depending on where the assertion fired.
 */
void app_assert_handler(const char *file, unsigned line)
{
    app_stop_watchdog_kicks("assert");
    printf("[ASSERT]\t\t%s:%u\n", file != NULL ? file : "unknown", line);
    fflush(stdout);
    app_fault_loop(true, 100u);
}

/**
 * @brief FreeRTOS heap-allocation-failure hook, invoked automatically by
 *        the FreeRTOS heap implementation whenever `pvPortMalloc()` cannot
 *        satisfy a request (requires `configUSE_MALLOC_FAILED_HOOK` in
 *        `FreeRTOSConfig.h`).
 *
 * Records the failure in the bounded diagnostics state and returns. Policy
 * belongs to the caller: required long-lived task creation paths above set a
 * fault and enter watchdog recovery, while allocation-capable services can
 * return their existing bounded error to the client.
 *
 * @note Called directly from within the FreeRTOS allocator and therefore
 *       performs no allocation, logging, or terminal recovery itself.
 */
void vApplicationMallocFailedHook(void)
{
    const size_t requested_bytes = xPortGetLastMallocFailedRequestedSize();
    const size_t adjusted_bytes = xPortGetLastMallocFailedAdjustedSize();
    uint64_t timestamp_unix_us = 0u;
    const bool invalid_context = xPortIsInsideInterrupt() != pdFALSE;
    bool timestamp_valid = false;

#ifndef NDEBUG
    configASSERT(!invalid_context);
#endif
    if (!invalid_context)
    {
        timestamp_valid = time_service_get_utc_time_us(&timestamp_unix_us);
    }

    const diag_service_alloc_failure_reason_t reason =
        invalid_context ? DIAG_SERVICE_ALLOC_FAILURE_INVALID_CONTEXT
                        : (requested_bytes > 0u && adjusted_bytes == 0u
                               ? DIAG_SERVICE_ALLOC_FAILURE_SIZE_OVERFLOW
                               : DIAG_SERVICE_ALLOC_FAILURE_OUT_OF_MEMORY);
    const uint64_t uptime_ms =
        ((uint64_t)(invalid_context ? xTaskGetTickCountFromISR()
                                    : xTaskGetTickCount()) *
         1000u) /
        configTICK_RATE_HZ;
    if (invalid_context)
    {
        diag_service_record_heap_failure_from_isr(reason,
                                                  requested_bytes,
                                                  adjusted_bytes,
                                                  uptime_ms);
        return;
    }
    diag_service_record_heap_failure(reason,
                                     requested_bytes,
                                     adjusted_bytes,
                                     uptime_ms,
                                     timestamp_valid,
                                     timestamp_unix_us);
}

/**
 * @brief FreeRTOS static-allocation callback supplying memory for the Idle
 *        task, required when `configSUPPORT_STATIC_ALLOCATION` is enabled.
 *
 * Provides statically-allocated (`.bss`, not heap) backing storage so the
 * Idle task's creation cannot itself fail due to heap exhaustion.
 *
 * @param task_buffer Receives a pointer to a static `StaticTask_t` TCB.
 * @param stack_buffer Receives a pointer to a static stack array of
 *        `configMINIMAL_STACK_SIZE` words.
 * @param stack_size Receives `configMINIMAL_STACK_SIZE`.
 * @note Called once by the FreeRTOS kernel during `vTaskStartScheduler()`,
 *       before any application task runs.
 */
void vApplicationGetIdleTaskMemory(StaticTask_t **task_buffer,
                                   StackType_t **stack_buffer,
                                   configSTACK_DEPTH_TYPE *stack_size)
{
    static StaticTask_t idle_task;
    static StackType_t idle_stack[configMINIMAL_STACK_SIZE];
    *task_buffer = &idle_task;
    *stack_buffer = idle_stack;
    *stack_size = configMINIMAL_STACK_SIZE;
}

/**
 * @brief FreeRTOS static-allocation callback supplying memory for the Timer
 *        Service task; see `vApplicationGetIdleTaskMemory()` for the
 *        equivalent Idle-task callback and its rationale.
 *
 * @param task_buffer Receives a pointer to a static `StaticTask_t` TCB.
 * @param stack_buffer Receives a pointer to a static stack array of
 *        `configTIMER_TASK_STACK_DEPTH` words.
 * @param stack_size Receives `configTIMER_TASK_STACK_DEPTH`.
 */
void vApplicationGetTimerTaskMemory(StaticTask_t **task_buffer,
                                    StackType_t **stack_buffer,
                                    configSTACK_DEPTH_TYPE *stack_size)
{
    static StaticTask_t timer_task;
    static StackType_t timer_stack[configTIMER_TASK_STACK_DEPTH];
    *task_buffer = &timer_task;
    *stack_buffer = timer_stack;
    *stack_size = configTIMER_TASK_STACK_DEPTH;
}

/**
 * @brief FreeRTOS stack-overflow hook, invoked automatically by the kernel
 *        when it detects that a task's stack has overflowed (requires
 *        `configCHECK_FOR_STACK_OVERFLOW` in `FreeRTOSConfig.h`).
 *
 * Records `DIAG_FAULT_CODE_STACK_OVERFLOW`, stops watchdog kicks, logs the
 * offending task's name, then enters the terminal fault loop.
 *
 * @param task Handle of the overflowing task (unused beyond the `(void)`
 *        cast — @p task_name is used for logging instead).
 * @param task_name Name of the overflowing task.
 * @note Called from kernel context at the point of detection, which may be
 *       well after the actual overflow occurred; never returns.
 */
void vApplicationStackOverflowHook(TaskHandle_t task, char *task_name)
{
    (void)task;
    diag_service_set_last_fault_code(DIAG_FAULT_CODE_STACK_OVERFLOW);
    app_stop_watchdog_kicks("stack overflow");
    printf("[FreeRTOS]\tStack overflow: %s\n", task_name);
    fflush(stdout);

    app_fault_loop(true, 500u);
}
