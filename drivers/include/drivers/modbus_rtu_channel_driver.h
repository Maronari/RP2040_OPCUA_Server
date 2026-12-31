#ifndef DRIVERS_MODBUS_RTU_CHANNEL_DRIVER_H
#define DRIVERS_MODBUS_RTU_CHANNEL_DRIVER_H

#include "drivers/modbus_rtu.h"
#include "services/channel_config.h"
#include "services/telemetry_driver.h"

#include "drivers/modbus_rtu_config.h"

bool modbus_rtu_valid_bus(const modbus_rtu_config_t *config);
bool modbus_rtu_valid_point(const modbus_rtu_mapping_t *point, const telemetry_channel_settings_t *settings,
                            unsigned kind, unsigned value_type, uint32_t flags, unsigned source_flags);

typedef struct
{
    modbus_rtu_request_t request;
    uint16_t period_ms;
    uint32_t due_ms;
    uint8_t members, peer;
} modbus_rtu_group_t;

typedef struct
{
    uint32_t resume_ms;
    uint8_t slave, failures, probe, first;
} modbus_rtu_peer_t;

/* Indexed by enabled slave in ascending address order. Durations are
 * monotonic milliseconds at the most recent pump. */
typedef struct
{
    uint32_t requests, replies, timeouts, crc_errors, exceptions, transport_errors;
    uint32_t stale_transitions, recoveries;
    uint32_t age_ms, backoff_ms;
    uint8_t slave, last_exception, last_failure;
    bool has_good, stale, degraded;
} modbus_rtu_status_t;

typedef struct
{
    modbus_rtu_status_t status[MODBUS_RTU_POINTS];
    uint32_t last_good_ms[MODBUS_RTU_POINTS], previous_ms, first_ms;
    uint8_t good, failed, stale, notify_stale, notify_failure;
    bool first_deadline;
} modbus_rtu_diagnostics_t;

/* Per activation bank. No borrowed profile or channel pointers. */
typedef struct
{
    modbus_rtu_config_t config;
    modbus_rtu_t master;
    /* Owned by sensor_manager for the lifetime of the committed bank. */
    modbus_rtu_diagnostics_t *diagnostics;
    modbus_rtu_group_t groups[MODBUS_RTU_POINTS];
    modbus_rtu_peer_t peers[MODBUS_RTU_POINTS];
    uint8_t count, peer_count, cursor, active, ready;
    bool opened, started, outstanding, reopening;
    uint32_t reopen_ms, sample_age_ms;
} modbus_rtu_schedule_t;

extern const telemetry_driver_vtbl_t modbus_rtu_channel_driver;

/* Board implementation supplies a single timed bus, host tests supply a mock. */
bool modbus_rtu_port_open(uart_bus_t *bus, uint32_t baud, uint8_t parity, uint8_t stops);
void modbus_rtu_port_close(uart_bus_t *bus);

bool modbus_rtu_prepare(modbus_rtu_schedule_t *s, const modbus_rtu_config_t *config,
                        channel_config_t *channels, size_t count);
void modbus_rtu_stop(modbus_rtu_schedule_t *s);
/* Nonzero result is a bitmap of source indices awaiting one read each. */
uint8_t modbus_rtu_pump(modbus_rtu_schedule_t *s, uint32_t now_ms);

/* Called after the registry consumed ready points, under the same guard. */
bool modbus_rtu_finish_tick(modbus_rtu_schedule_t *s, uint32_t now_ms);

#endif
