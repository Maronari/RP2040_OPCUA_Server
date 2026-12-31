#ifndef DRIVERS_MODBUS_TCP_CHANNEL_DRIVER_H
#define DRIVERS_MODBUS_TCP_CHANNEL_DRIVER_H
#include "drivers/modbus_tcp_client.h"
#include "services/channel_config.h"
#include "services/telemetry_driver.h"
#include "modbus_tcp_transport.h"

#include "drivers/modbus_tcp_config.h"
typedef struct
{
    uint32_t requests, replies, timeouts, exceptions, malformed, resets, reconnects;
    uint32_t admissions, attempts, stale_transitions, age_ms;
    mb_event_t last_cause;
    mb_phase_t phase;
    uint8_t exception;
    bool valid, degraded;
} mb_status_t;
typedef struct
{
    uint32_t due;
    uint16_t period, address, count;
    uint8_t endpoint, function, members;
} mb_group_t;
typedef struct
{
    mb_config_t config;
    mb_group_t groups[MB_POINTS];
    mb_status_t status[MB_PEERS];
    uint32_t age[MB_POINTS], previous, first, last_post;
    uint16_t periods[MB_POINTS];
    uint8_t enabled, members[MB_PEERS], cursor[MB_PEERS], pending[MB_PEERS];
    uint8_t count, next, ready, good, stale, failed, notify, notified_stale;
    bool started, initial_expired, posted;
    mb_completion_t reply;
} mb_schedule_t;

extern const telemetry_driver_vtbl_t modbus_tcp_channel_driver;
bool mb_valid_point(const mb_mapping_t *m, const telemetry_channel_settings_t *v,
                    unsigned kind, unsigned type, unsigned flags, unsigned source_flags);
bool mb_prepare(mb_schedule_t *s, const mb_config_t *config, channel_config_t *channels, size_t count);
bool mb_pump(mb_schedule_t *s, mb_transport_t *bus, uint32_t revision, uint32_t now);
bool mb_finish(mb_schedule_t *s);
#endif
