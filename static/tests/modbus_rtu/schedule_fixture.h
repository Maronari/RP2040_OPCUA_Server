#include "sensor_manager_rtu.h"
#include "services/channel_manager.h"
#include "services/history_service.h"
#include "services/supervision_service.h"
#include "drivers/native_channel_driver.h"
#include "psram_allocator.h"
#include "task.h"
#include "semphr.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static device_profile_config_t profile;
static modbus_rtu_config_t map;
static uint64_t ms = UINT32_MAX - 100u, until, tx_end, first_good;
static unsigned opens, closes, requests, local, histories, reports, allocations;
static unsigned silent, sent[9], last_count, rx, length;
static uint64_t last_tx;
static unsigned fail_open;
static bool busy, fail_alloc, fail_local, transaction, exception_once, corrupt_once, tx_error_once, nonfinite_once;
static uint8_t frame[37];
static jmp_buf out;

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
static unsigned fail_nth;
bool ring_record(const char *, telemetry_channel_value_type_t, const history_service_value_t *,
                 service_quality_t, uint64_t, uint32_t);
bool ring_clear(const char *);
#endif
bool psram_allocator_is_ready(void) { return true; }
void *psram_calloc(size_t n, size_t size)
{
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (fail_nth && !--fail_nth) return NULL;
#endif
    if (fail_alloc) return NULL;
    ++allocations;
    return calloc(n, size);
}
void psram_free(void *p) { assert(p && allocations); --allocations; free(p); }
bool psram_allocator_get_stats(psram_allocator_stats_t *s)
{
    *s = (psram_allocator_stats_t){.total_bytes=8192, .free_bytes=4096, .largest_free_block_bytes=2048};
    return true;
}
TickType_t xTaskGetTickCount(void) { return (TickType_t)ms; }
void vTaskDelay(TickType_t ticks) { ms += ticks; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &profile; }
void xTaskNotifyGiveIndexed(TaskHandle_t task, unsigned index) { assert(task == &profile && index == 1); }
uint32_t ulTaskNotifyTakeIndexed(unsigned index, int clear, TickType_t delay)
{
    assert(index == 1 && clear && delay);
    if (ms + delay >= until)
    {
        ms = until;
        longjmp(out, 1);
    }
    ms += delay;
    return 0;
}
static void run(unsigned duration)
{
    until = ms + duration;
    if (!setjmp(out)) sensor_manager_task(NULL);
}
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s) { return s; }
int xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    (void)ticks;
    if (s->locked) return pdFALSE;
    s->locked = 1;
    return pdTRUE;
}
int xSemaphoreGive(SemaphoreHandle_t s) { assert(s->locked); s->locked = 0; return pdTRUE; }
#ifndef RTU_TRANSACTION_TEST
static unsigned revision = 1;
telemetry_channel_runtime_t *config_service_rollback_samples(void)
{
    static telemetry_channel_runtime_t saved[PLATFORM_CHANNEL_LIMIT];
    return saved;
}
bool config_service_transaction_active(void) { return transaction; }
const device_profile_config_t *config_service_get(void) { return &profile; }
uint32_t config_service_get_acquisition_revision(void) { return revision; }
void config_service_set_runtime_apply_callback(config_service_runtime_apply_fn cb) { assert(cb); }
#endif
bool time_service_get_utc_time_us(uint64_t *v) { *v = ms * 1000; return true; }
bool supervision_report(supervision_owner_t owner, bool degraded)
{
    (void)owner;
    assert(!degraded); /* Remote failures never change watchdog ownership. */
    ++reports;
    return true;
}
bool history_service_poll(void) { return true; }
bool history_service_record_channel_sample(const char *id, telemetry_channel_value_type_t type,
    const history_service_value_t *v, service_quality_t q, uint64_t stamp, uint32_t interval)
{
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (!strcmp(id, "derived"))
        return ring_record(id, type, v, q, stamp, interval);
#endif
    (void)v; (void)interval;
    assert(id && type == TELEMETRY_CHANNEL_VALUE_DOUBLE && q == SERVICE_QUALITY_GOOD);
    assert(stamp <= ms * 1000 && ms * 1000 - stamp < 4000000);
    if (!histories++) first_good = stamp / 1000;
    return true;
}
bool native_internal_temperature_source_is_valid(uint8_t i, uint8_t flags) { return !i && !flags; }
telemetry_driver_result_t native_internal_temperature_start(telemetry_channel_t *c)
{
    (void)c;
    if (fail_local) { fail_local = false; return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE; }
    return TELEMETRY_DRIVER_RESULT_OK;
}
telemetry_driver_result_t native_internal_temperature_stop(telemetry_channel_t *c)
{
    (void)c;
    return TELEMETRY_DRIVER_RESULT_OK;
}
telemetry_driver_result_t native_internal_temperature_read(telemetry_channel_t *c, uint32_t now)
{
    (void)now;
    c->runtime.value.f32 = (float)++local;
    return TELEMETRY_DRIVER_RESULT_OK;
}

static uint64_t clock_us(void *ctx) { (void)ctx; return ms * 1000; }
static bool latched;
static uint64_t extra_byte_us;
static void append_mock_crc(void)
{
    unsigned crc = 65535;
    for (unsigned i = 0; i < length-2; ++i)
    {
        crc ^= frame[i];
        for (unsigned b = 0; b < 8; ++b) crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
    }
    if (corrupt_once) { crc ^= 1; corrupt_once = false; }
    frame[length-2] = (uint8_t)crc;
    frame[length-1] = (uint8_t)(crc >> 8);
}

static bool send(void *ctx, const uint8_t *p, size_t n)
{
    assert(busy && n == 8 && p[0] <= 8 && p[0] && !transaction);
    if (latched) return false;
    if (tx_error_once) { tx_error_once = false; return false; }
    tx_end = clock_us(ctx) + 5000;
    ++requests;
    last_tx = ms;
    ++sent[p[0]];
    last_count = p[5];
    assert(last_count <= 16 && last_count);
    rx = length = 0;
    if (p[0] <= silent) return true;
    frame[0] = p[0]; frame[1] = p[1]; frame[2] = last_count * 2;
    length = frame[2] + 5;
    for (unsigned i = 0; i < last_count; ++i)
    {
        frame[3+2*i] = 0;
        frame[4+2*i] = p[3]+i+1;
    }
    if (nonfinite_once)
    {
        nonfinite_once = false;
        frame[3] = 0x7f;
        frame[4] = 0x80;
        frame[5] = frame[6] = 0;
    }
    if (exception_once)
    {
        exception_once = false;
        frame[1] |= 0x80;
        frame[2] = 2;
        length = 5;
    }
    append_mock_crc();
    return true;
}
static uart_bus_tx_t status(void *ctx, uint64_t *done)
{
    if (latched) return UART_BUS_TX_FAILED;
    *done = tx_end;
    return clock_us(ctx) >= tx_end ? UART_BUS_TX_COMPLETE : UART_BUS_TX_ACTIVE;
}
static void abort_tx(void *ctx) { (void)ctx; }
static uart_bus_rx_t receive(void *ctx, uart_bus_sample_t *sample)
{
    uint64_t t = tx_end + 3000 + rx * 573;
    if (extra_byte_us && rx == 7) t = extra_byte_us;
    if (rx == length || t > clock_us(ctx)) return UART_BUS_RX_EMPTY;
    *sample = (uart_bus_sample_t){t, frame[rx++]};
    return UART_BUS_RX_BYTE;
}
static const uart_bus_vtbl_t ops = {
    .now_us=clock_us, .start=send, .status=status, .abort_tx=abort_tx, .receive=receive
};
bool modbus_rtu_port_open(uart_bus_t *bus, uint32_t baud, uint8_t parity, uint8_t stops)
{
    assert(!busy && baud == 19200 && parity == 1 && stops == 1);
    if (fail_open) { --fail_open; return false; }
    *bus = (uart_bus_t){&ops, &map};
    ++opens;
    busy = true;
    return true;
}
void modbus_rtu_port_close(uart_bus_t *bus)
{
    assert(busy && bus->vtbl == &ops);
    latched = false;
    busy = false;
    ++closes;
}

static void configure(unsigned n)
{
    assert(n <= 8);
    memset(&profile, 0, sizeof(profile));
    map = (modbus_rtu_config_t){.baud=19200,.parity=1,.stops=1};
    for (unsigned i = 0; i <= n; ++i)
    {
        config_channel_definition_t *c = &profile.channels[i];
        c->in_use = 1;
        c->settings.enabled = true;
        c->settings.sample_period_ms = i == n ? 100 : 2000;
        c->settings.scale = 1;
        c->driver_id = i == n ? 1 : 11;
        c->value_type = i == n ? TELEMETRY_CHANNEL_VALUE_FLOAT : TELEMETRY_CHANNEL_VALUE_DOUBLE;
        c->flags = TELEMETRY_CHANNEL_FLAG_ENABLED;
        if (i != n)
        {
            c->source_index = i;
            c->flags |= TELEMETRY_CHANNEL_FLAG_HISTORIZED;
            map.points[i] = (modbus_rtu_mapping_t){.slave=i+1,.function=3,.width=1};
        }
        snprintf(c->id, sizeof(c->id), "point%u", i);
        strcpy(c->name, c->id);
    }
}
static telemetry_channel_runtime_t snapshot(unsigned i)
{
    telemetry_channel_snapshot_t v;
    assert(channel_manager_copy_snapshot_by_index(i, &v));
    return v.channel.runtime;
}
