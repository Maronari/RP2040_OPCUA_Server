/**
 * @file
 * @brief Stateless device-health aggregator: combines diag_service,
 *        firmware_update_service, config_import_service and PSRAM allocator
 *        statistics into a single DeviceHealthEnumeration-compatible report.
 *
 * Responsibilities:
 * - Applies fixed heap/PSRAM low-memory and fragmentation thresholds
 *   (DEVICE_HEALTH_*_WARN_BYTES / *_DIVISOR below) to classify OFF_SPEC.
 * - Surfaces an in-progress firmware update or config import as
 *   CHECK_FUNCTION.
 * - Surfaces diag_service's last recorded fault code as FAILURE.
 *
 * Ownership: none -- this module holds no state of its own; every report is
 * recomputed from other services' current state on each call.
 *
 * Concurrency: no locking of its own; relies on the thread-safety of the
 * services it queries (diag_service, firmware_update_service,
 * config_import_service, ua_port_alloc).
 */

#include "services/device_health_service.h"

#include <stdio.h>
#include <string.h>

#include "services/config_import_service.h"
#include "services/diag_service.h"
#include "services/firmware_update_service.h"
#include "pico.h"
#include "ua_port_alloc.h"
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
#include "services/sensor_manager.h"
#endif
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
#include "services/board_diagnostics_service.h"
_Static_assert(BOARD_SIGNAL_COUNT == 9, "DeviceHealth reason mask layout");
#endif

#define DEVICE_HEALTH_FREE_HEAP_WARN_BYTES 32768u
#define DEVICE_HEALTH_LARGEST_HEAP_BLOCK_WARN_BYTES 16384u
#define DEVICE_HEALTH_PSRAM_FREE_DIVISOR 16u
#define DEVICE_HEALTH_PSRAM_LARGEST_BLOCK_DIVISOR 32u

/**
 * @brief Append "; reason" (or just "reason" if @p buffer is empty) to
 *        @p buffer, truncating silently if it would not fit.
 *
 * @param buffer NUL-terminated accumulator buffer, mutated in place.
 * @param buffer_size Size of @p buffer in bytes.
 * @param reason Text to append.
 */
static void device_health_append_reason(char *buffer,
                                        size_t buffer_size,
                                        const char *reason)
{
    size_t used;

    if (buffer == NULL || buffer_size == 0u || reason == NULL)
    {
        return;
    }

    used = strlen(buffer);
    if (used >= buffer_size - 1u)
    {
        return;
    }

    (void)snprintf(buffer + used,
                   buffer_size - used,
                   "%s%s",
                   used == 0u ? "" : "; ",
                   reason);
}

static uint32_t memory_reasons(diag_service_heap_stats_t heap, ua_port_alloc_stats_t psram)
{
    uint32_t off_spec_reasons = 0;
    if (heap.available_heap_bytes < DEVICE_HEALTH_FREE_HEAP_WARN_BYTES)
    {
        off_spec_reasons |= DEVICE_HEALTH_REASON_LOW_FREE_HEAP;
    }
    if (heap.largest_free_block_bytes < DEVICE_HEALTH_LARGEST_HEAP_BLOCK_WARN_BYTES)
    {
        off_spec_reasons |= DEVICE_HEALTH_REASON_FRAGMENTED_HEAP;
    }
    if (psram.psram_ready && psram.total_bytes > 0u)
    {
        if (psram.free_bytes < (psram.total_bytes / DEVICE_HEALTH_PSRAM_FREE_DIVISOR))
        {
            off_spec_reasons |= DEVICE_HEALTH_REASON_LOW_FREE_PSRAM;
        }
        if (psram.largest_free_block_bytes <
            (psram.total_bytes / DEVICE_HEALTH_PSRAM_LARGEST_BLOCK_DIVISOR))
        {
            off_spec_reasons |= DEVICE_HEALTH_REASON_FRAGMENTED_PSRAM;
        }
    }

    return off_spec_reasons;
}

static uint32_t field_reasons(void)
{
    uint32_t off_spec_reasons = 0;
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (sensor_manager_tcp_degraded())
        off_spec_reasons |= DEVICE_HEALTH_REASON_TCP_DEGRADED;
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (sensor_manager_rtu_degraded())
        off_spec_reasons |= DEVICE_HEALTH_REASON_RTU_DEGRADED;
#endif
    return off_spec_reasons;
}

void device_health_service_get_report(device_health_report_t *out_report)
{
    diag_service_heap_stats_t heap = {0};
    diag_service_system_stats_t system = {0};
    firmware_update_service_status_t firmware = {0};
    config_import_service_status_t config_import = {0};
    ua_port_alloc_stats_t psram = {0};
    uint32_t failure_reasons = 0u;
    uint32_t check_function_reasons = 0u;
    uint32_t off_spec_reasons = 0u;
    uint32_t maintenance_required_reasons = 0u;

    if (out_report == NULL)
    {
        return;
    }

    memset(out_report, 0, sizeof(*out_report));
    diag_service_get_heap_stats(&heap);
    diag_service_get_system_stats(&system);
    firmware_update_service_get_status(&firmware);
    config_import_service_get_status(&config_import);
    ua_port_alloc_get_stats(&psram);

    if (system.last_fault_code != DIAG_FAULT_CODE_NONE)
    {
        failure_reasons |= DEVICE_HEALTH_REASON_RUNTIME_FAULT;
    }

#if defined(RP2_BOARD_PSRAM_CS_PIN)
    if (!psram.psram_ready)
    {
        failure_reasons |= DEVICE_HEALTH_REASON_PSRAM_UNAVAILABLE;
    }
#endif

    if (firmware.session_active)
    {
        check_function_reasons |= DEVICE_HEALTH_REASON_FIRMWARE_UPDATE;
    }
    if (config_import.session_active)
    {
        check_function_reasons |= DEVICE_HEALTH_REASON_CONFIG_IMPORT;
    }

    off_spec_reasons |= memory_reasons(heap, psram);
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    const board_health_t board = board_diagnostics_health();
    off_spec_reasons |= (uint32_t)board.faults << DEVICE_HEALTH_BOARD_FAULT_SHIFT;
    maintenance_required_reasons |= (uint32_t)board.unavailable << DEVICE_HEALTH_BOARD_UNAVAILABLE_SHIFT;
#endif
    out_report->last_fault_code = system.last_fault_code;
    out_report->failure_reasons = failure_reasons;
    out_report->check_function_reasons = check_function_reasons;
    off_spec_reasons |= field_reasons();
    out_report->off_spec_reasons = off_spec_reasons;
    out_report->maintenance_required_reasons = maintenance_required_reasons;
    out_report->reasons = failure_reasons | check_function_reasons |
                          off_spec_reasons | maintenance_required_reasons;
    out_report->free_heap_bytes = heap.available_heap_bytes;
    out_report->largest_heap_block_bytes = heap.largest_free_block_bytes;
    out_report->free_psram_bytes = (uint32_t)psram.free_bytes;
    out_report->largest_psram_block_bytes = (uint32_t)psram.largest_free_block_bytes;
    out_report->psram_ready = psram.psram_ready;

    if (failure_reasons != 0u)
    {
        out_report->state = DEVICE_HEALTH_FAILURE;
    }
    else if (check_function_reasons != 0u)
    {
        out_report->state = DEVICE_HEALTH_CHECK_FUNCTION;
    }
    else if (off_spec_reasons != 0u)
    {
        out_report->state = DEVICE_HEALTH_OFF_SPEC;
    }
    else if (maintenance_required_reasons != 0u)
    {
        out_report->state = DEVICE_HEALTH_MAINTENANCE_REQUIRED;
    }
    else
    {
        out_report->state = DEVICE_HEALTH_NORMAL;
    }
}

uint32_t device_health_service_reasons_for_state(const device_health_report_t *report,
                                                 device_health_state_t state)
{
    if (report == NULL)
    {
        return DEVICE_HEALTH_REASON_NONE;
    }

    switch (state)
    {
    case DEVICE_HEALTH_FAILURE:
        return report->failure_reasons;
    case DEVICE_HEALTH_CHECK_FUNCTION:
        return report->check_function_reasons;
    case DEVICE_HEALTH_OFF_SPEC:
        return report->off_spec_reasons;
    case DEVICE_HEALTH_MAINTENANCE_REQUIRED:
        return report->maintenance_required_reasons;
    default:
        return DEVICE_HEALTH_REASON_NONE;
    }
}

const char *device_health_service_state_to_string(device_health_state_t state)
{
    switch (state)
    {
    case DEVICE_HEALTH_NORMAL:
        return "NORMAL";
    case DEVICE_HEALTH_FAILURE:
        return "FAILURE";
    case DEVICE_HEALTH_CHECK_FUNCTION:
        return "CHECK_FUNCTION";
    case DEVICE_HEALTH_OFF_SPEC:
        return "OFF_SPEC";
    case DEVICE_HEALTH_MAINTENANCE_REQUIRED:
        return "MAINTENANCE_REQUIRED";
    default:
        return "UNKNOWN";
    }
}

static void append_system_reasons(const device_health_report_t *report, char *buffer, size_t buffer_size)
{
    if ((report->reasons & DEVICE_HEALTH_REASON_RUNTIME_FAULT) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "runtime fault recorded");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_PSRAM_UNAVAILABLE) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "required PSRAM unavailable");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_LOW_FREE_HEAP) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "SRAM capacity near limit");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_FRAGMENTED_HEAP) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "SRAM fragmented");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_LOW_FREE_PSRAM) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "PSRAM capacity near limit");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_FRAGMENTED_PSRAM) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "PSRAM fragmented");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_FIRMWARE_UPDATE) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "firmware update in progress");
    }
    if ((report->reasons & DEVICE_HEALTH_REASON_CONFIG_IMPORT) != 0u)
    {
        device_health_append_reason(buffer, buffer_size, "configuration import in progress");
    }
}

void device_health_service_format_summary(const device_health_report_t *report,
                                          char *buffer,
                                          size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0u)
    {
        return;
    }

    buffer[0] = '\0';
    if (report == NULL || report->reasons == DEVICE_HEALTH_REASON_NONE)
    {
        (void)snprintf(buffer, buffer_size, "Device health normal");
        return;
    }

    append_system_reasons(report, buffer, buffer_size);
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    static const char *const signals[BOARD_SIGNAL_COUNT] = {
        "PWR_IN", "3V3", "5V", "BOARD", "DO0", "DO1", "VIN", "AO_15V", "ANA_5V"
    };
    for (unsigned i = 0; i < BOARD_SIGNAL_COUNT; ++i)
    {
        const bool fault = report->reasons & (1u << (DEVICE_HEALTH_BOARD_FAULT_SHIFT + i));
        if (fault || (report->reasons & (1u << (DEVICE_HEALTH_BOARD_UNAVAILABLE_SHIFT + i))))
        {
            char reason[32];
            (void)snprintf(reason, sizeof(reason), "%s %s", signals[i], fault ? "fault" : "unavailable");
            device_health_append_reason(buffer, buffer_size, reason);
        }
    }
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (report->reasons & DEVICE_HEALTH_REASON_TCP_DEGRADED)
        device_health_append_reason(buffer, buffer_size, "Modbus TCP degraded");
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (report->reasons & DEVICE_HEALTH_REASON_RTU_DEGRADED)
        device_health_append_reason(buffer, buffer_size, "Modbus RTU degraded");
#endif
}
