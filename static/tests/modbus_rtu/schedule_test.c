#include "schedule_fixture.h"
#include "services/alarm_service.h"
#include "services/device_health_service.h"
#include "services/diag_service.h"
#include "services/config_import_service.h"
#include "services/firmware_update_service.h"
#include "ua_port_alloc.h"

void diag_service_get_heap_stats(diag_service_heap_stats_t *out)
{
    out->available_heap_bytes = 50000;
    out->largest_free_block_bytes = 20000;
}
void diag_service_get_system_stats(diag_service_system_stats_t *out) { out->last_fault_code = DIAG_FAULT_CODE_NONE; }
void firmware_update_service_get_status(firmware_update_service_status_t *out) { out->session_active = false; }
void config_import_service_get_status(config_import_service_status_t *out) { out->session_active = false; }
void ua_port_alloc_get_stats(ua_port_alloc_stats_t *out) { out->psram_ready = false; }

static void check_health(bool degraded)
{
    device_health_report_t report;
    device_health_service_get_report(&report);
    assert(report.state == (degraded ? DEVICE_HEALTH_OFF_SPEC : DEVICE_HEALTH_NORMAL));
    assert(report.reasons == (degraded ? DEVICE_HEALTH_REASON_RTU_DEGRADED : 0));
}

void vTaskDelayUntil(TickType_t *last, TickType_t period)
{
    (void)last; (void)period;
    assert(false);
}

static modbus_rtu_status_t peer(unsigned i)
{
    modbus_rtu_status_t status;
    assert(sensor_manager_rtu_snapshot(i, &status));
    return status;
}

static bool apply(void)
{
    if (!sensor_manager_activate_mapped_config(&profile, revision + 1, &map)) return false;
    ++revision;
    return true;
}
static void catalog(void)
{
    driver_catalog_resource_claim_t claims[8];
    size_t n;
    const driver_catalog_entry_t *e = driver_catalog_get_by_id(11);
    assert(e && !strcmp(e->name, "modbus_rtu") && !e->driver->write);
    assert(!driver_catalog_get_resource_claims(11,8,0,claims,4,&n));
    assert(!driver_catalog_get_resource_claims(11,0,1,claims,4,&n));
    assert(!driver_catalog_get_resource_claims(11,0,0,claims,3,&n) && n == 4);
    assert(driver_catalog_get_resource_claims(11,0,0,claims,4,&n));
    assert(driver_catalog_get_resource_claims(11,7,0,claims+4,4,&n));
    assert(driver_catalog_claims_are_compatible(claims,8));
    for (unsigned i = 0; i < 4; ++i)
    {
        assert(claims[i].index == (i ? 35+i : 1));
        claims[4+i].shared_owner = 0;
        assert(!driver_catalog_claims_are_compatible(claims,8));
        claims[4+i] = claims[i];
    }
}
static void offline_and_busy(void)
{
    configure(8);
    silent = 8;
    assert(apply());
    unsigned before = requests;
    run(1610);
    assert(requests == before + 8);
    for (unsigned i = 0; i < 8; ++i)
        assert(snapshot(i).error_count == 1 && !snapshot(i).sample_count);

    configure(1);
    assert(apply());
    run(200);
    for (unsigned i = 0; i < 5; ++i)
    {
        const uint64_t previous = last_tx;
        const unsigned delay = 2000u << (i < 3 ? i : 3);
        before = requests;
        run((unsigned)(previous + delay + 130 - ms));
        assert(requests == before);
        run(150);
        assert(requests == before + 1 && last_tx - previous == delay + 130);
    }
    silent = 0;
    run(16130);
    const telemetry_channel_runtime_t good = snapshot(0);
    assert(good.quality == SERVICE_QUALITY_GOOD && good.sample_count == 1);
    silent = 1;
    before = requests;
    run(4500);
    assert(requests == before + 2 && snapshot(0).quality == SERVICE_QUALITY_BAD);
    assert(snapshot(0).source_timestamp_unix_us == good.source_timestamp_unix_us);
    assert(snapshot(0).sample_count == 1 && snapshot(0).value.f64 == good.value.f64);

    silent = 0;
    configure(2);
    assert(apply());
    channel_manager_driver_operation_t op;
    assert(channel_manager_acquire_driver_operation(0, &op));
    run(300);
    channel_manager_release_driver_operation(&op);
    run(100);
    assert(!snapshot(0).sample_count && snapshot(1).sample_count == 1);
    run(1800);
    assert(snapshot(0).sample_count == 1 && snapshot(1).sample_count == 2);

    /* Two separate groups on the same slave. An exception must not
     * defer the other group, but silence must rotate the recovery probe. */
    map.points[1].slave = 1;
    map.points[1].address = 10;
    assert(apply());
    exception_once = true;
    before = requests;
    run(300);
    assert(requests == before + 2 && snapshot(0).error_count == 1);
    assert(snapshot(1).sample_count == 1 && snapshot(1).value.f64 == 11);
    assert(peer(0).exceptions == 1 && peer(0).last_exception == 2 && peer(0).last_failure == RTU_EXCEPTION);
    assert(peer(0).requests == 2 && peer(0).replies == 1 && peer(0).degraded && !peer(0).recoveries);
    run(2000);
    assert(!sensor_manager_rtu_degraded() && peer(0).recoveries == 1);
    assert(apply());
    silent = 1;
    before = requests;
    run(2100);
    assert(requests == before + 1 && snapshot(0).error_count == 1);
    run(300);
    assert(requests == before + 2 && snapshot(1).error_count == 1);
    silent = 0;
    run(4200);
    assert(snapshot(0).sample_count == 1 && snapshot(1).sample_count == 1);
}

static void failed_points(void)
{
    configure(2);
    map.points[0].type = RTU_F32;
    map.points[0].width = 2;
    map.points[1].address = 2;
    map.points[1].slave = 1;
    nonfinite_once = true;
    assert(apply());
    run(300);
    assert(peer(0).last_failure == RTU_NONFINITE && peer(0).replies == 1 && peer(0).degraded);
    assert(snapshot(0).quality == SERVICE_QUALITY_BAD && !snapshot(0).sample_count);
    assert(snapshot(1).quality == SERVICE_QUALITY_GOOD && snapshot(1).value.f64 == 3);
    run(2000);
    assert(peer(0).recoveries == 1 && !peer(0).degraded);
    channel_manager_driver_operation_t op;
    assert(channel_manager_acquire_driver_operation(0, &op));
    tx_error_once = true;
    run(2000);
    assert(peer(0).transport_errors == 1 && peer(0).last_failure == RTU_TRANSPORT_ERROR);
    channel_manager_release_driver_operation(&op);
    run(100);
    assert(snapshot(0).quality == SERVICE_QUALITY_BAD && snapshot(0).error_count == 2);
    assert(snapshot(1).error_count == 1);
    configure(1);
    assert(apply());
    assert(channel_manager_acquire_driver_operation(0, &op));
    run(1610);
    assert(!peer(0).has_good && !peer(0).degraded);
    run(5);
    assert(peer(0).degraded && !peer(0).stale && !peer(0).has_good);
    channel_manager_release_driver_operation(&op);
    run(600);
    assert(!peer(0).degraded && peer(0).recoveries == 1);
}

static void delayed_reply(bool previous, unsigned age)
{
    configure(1);
    assert(apply());
    const unsigned before = requests;
    const unsigned recorded = histories;
    run(previous ? 2010 : 10);
    assert(requests == before + 1 + previous);
    const uint64_t last_byte = tx_end + 3000 + 6 * 573;
    /* Additional bus traffic must not refresh the original frame. */
    extra_byte_us = last_byte + 3000000;
    frame[length++] = 99;
    ms = (last_byte + 999) / 1000 + age;
    run(1);
    extra_byte_us = 0;
    const bool fresh = age < 4000;
    assert(histories == recorded + previous + fresh);
    assert(snapshot(0).sample_count == (unsigned)previous + fresh);
    assert(sensor_manager_rtu_degraded() == !fresh);
    if (fresh)
    {
        assert(peer(0).age_ms == age && snapshot(0).quality == SERVICE_QUALITY_GOOD);
        assert(snapshot(0).source_timestamp_unix_us == ((last_byte + 999) / 1000) * 1000);
    }
    else if (previous)
        assert(snapshot(0).quality == SERVICE_QUALITY_UNCERTAIN && peer(0).stale);
    else
        assert(!peer(0).has_good);
}

static void port_recovery(void)
{
    configure(2);
    assert(apply());
    run(10);
    const unsigned before = opens;
    const unsigned local_before = local;
    latched = true;
    fail_open = 1;
    run(1999);
    assert(!busy && fail_open == 1 && peer(0).transport_errors == 1);
    run(2000);
    assert(!busy && !fail_open && opens == before && sensor_manager_rtu_degraded());
    run(300);
    assert(local > local_before + 35);
    assert(busy && opens == before + 1 && !sensor_manager_rtu_degraded());
    assert(snapshot(0).sample_count == 1 && snapshot(1).sample_count == 1);
}

static void freshness(void)
{
    configure(2);
    map.points[1].slave = 1;
    map.points[1].address = 1;
    profile.channels[0].flags |= TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED;
    profile.channels[0].settings.warning_threshold = 0.5;
    profile.channels[0].settings.critical_threshold = 2;
    assert(alarm_service_init() && apply());
    run(200);
    const telemetry_channel_runtime_t good = snapshot(0);
    const unsigned recorded = histories;
    assert(good.quality == SERVICE_QUALITY_GOOD && peer(0).replies == 1);
    alarm_condition_status_t a;
    alarm_service_evaluate_all((uint32_t)ms);
    assert(alarm_service_get_condition_by_channel_id("point0", &a));
    assert(a.process_state == ALARM_CONDITION_STATE_HIGH && a.quality_fault == ALARM_QUALITY_FAULT_NONE);

    /* Miss a whole turn without a failed exchange, then resume exactly
     * at two periods. Neither expiry nor a pending poll creates history. */
    ms = good.source_timestamp_unix_us / 1000 + 3999;
    run(1);
    assert(snapshot(0).quality == SERVICE_QUALITY_GOOD && peer(0).age_ms == 3999);
    run(1);
    assert(snapshot(0).quality == SERVICE_QUALITY_UNCERTAIN && peer(0).age_ms == 4000);
    assert(snapshot(1).quality == SERVICE_QUALITY_UNCERTAIN && peer(0).stale_transitions == 1);
    check_health(true);
    assert(peer(0).stale && sensor_manager_rtu_degraded() && histories == recorded);
    assert(snapshot(0).sample_count == 1 && snapshot(0).error_count == 0);
    assert(snapshot(0).source_timestamp_unix_us == good.source_timestamp_unix_us);
    alarm_service_evaluate_all((uint32_t)ms);
    assert(alarm_service_get_condition_by_channel_id("point0", &a));
    assert(a.process_state == ALARM_CONDITION_STATE_HIGH && a.quality_fault == ALARM_QUALITY_FAULT_UNCERTAIN);
    run(200);
    assert(peer(0).recoveries == 1 && !sensor_manager_rtu_degraded() && histories == recorded + 2);
    check_health(false);
    const telemetry_channel_runtime_t recovered = snapshot(0);
    corrupt_once = true;
    run(2000);
    check_health(true);
    assert(peer(0).crc_errors == 1 && peer(0).last_failure == RTU_CRC && peer(0).backoff_ms);
    assert(snapshot(0).quality == SERVICE_QUALITY_BAD && snapshot(1).error_count == 1);
    assert(snapshot(0).source_timestamp_unix_us == recovered.source_timestamp_unix_us);
    alarm_service_evaluate_all((uint32_t)ms);
    assert(alarm_service_get_condition_by_channel_id("point0", &a));
    assert(a.process_state == ALARM_CONDITION_STATE_HIGH && a.quality_fault == ALARM_QUALITY_FAULT_BAD);
    silent = 1;
    run(4500);
    check_health(true);
    assert(peer(0).timeouts == 1 && peer(0).stale_transitions == 1 && !peer(0).stale);
    assert(snapshot(0).quality == SERVICE_QUALITY_BAD && snapshot(0).error_count == 2);
    assert(histories == recorded + 2);
    /* Seed the real counters under an exclusive lease in this single-thread test. */
    channel_manager_driver_operation_t op;
    assert(channel_manager_acquire_driver_operation(0, &op));
    modbus_rtu_schedule_t *s = op.snapshot.channel.driver_context;
    s->diagnostics->status[0].requests = UINT32_MAX;
    s->diagnostics->status[0].recoveries = UINT32_MAX;
    channel_manager_release_driver_operation(&op);
    silent = 0;
    run(4200);
    assert(peer(0).requests == UINT32_MAX && peer(0).recoveries == UINT32_MAX);
    assert(!peer(0).backoff_ms && !sensor_manager_rtu_degraded());
    alarm_service_evaluate_all((uint32_t)ms);
    assert(alarm_service_get_condition_by_channel_id("point0", &a));
    assert(a.quality_fault == ALARM_QUALITY_FAULT_NONE);
    check_health(false);
    puts("RTU grouped GOOD -> stale -> recovered -> CRC -> timeout -> recovered: PASS");
}

static void start_mixed(void)
{
    catalog();
    configure(0);
    assert(channel_manager_init() && sensor_manager_init() && allocations == 1);
    configure(8);
    assert(!sensor_manager_activate_config(&profile, revision+1));
    fail_alloc = true;
    assert(!apply() && !busy);
    fail_alloc = false;
    fail_open = true;
    assert(!apply() && !busy && allocations == 1);
    assert(apply() && opens == 1 && allocations == 2);
    assert(snapshot(0).quality == SERVICE_QUALITY_BAD);
    assert(channel_manager_write_value("point0", TELEMETRY_CHANNEL_VALUE_DOUBLE,
        &(telemetry_channel_value_t){.f64=7}, NULL) == CHANNEL_MANAGER_WRITE_RESULT_READ_ONLY);
}

static void seven_silent_peers(void)
{
    silent = 7;
    const uint64_t begin = ms;
    local = reports = 0;
    run(1610);
    modbus_rtu_status_t ignored;
    assert(!sensor_manager_rtu_snapshot(8, &ignored) && !sensor_manager_rtu_snapshot(0, NULL));
    check_health(true);
    assert(peer(0).slave == 1 && !peer(0).has_good && peer(0).timeouts == 1 && peer(0).backoff_ms);
    assert(sensor_manager_rtu_degraded() && peer(7).slave == 8 && peer(7).has_good && !peer(7).degraded);
    assert(local == 17 && reports == 34 && requests == 8 && histories == 1);
    assert(first_good - begin <= 1610 && snapshot(7).sample_count == 1);
    assert(snapshot(7).source_timestamp_unix_us == first_good * 1000);
    assert(snapshot(7).last_update_ms == (uint32_t)first_good);
    assert(snapshot(0).error_count == 1 && !snapshot(0).sample_count);
    printf("Seven silent peers: healthy sample after %llu ms\n", (unsigned long long)(first_good-begin));
    run(300);
    assert(histories == 1 && snapshot(7).sample_count == 1);
    silent = 0;
    run(1800);
    assert(snapshot(0).quality == SERVICE_QUALITY_GOOD && snapshot(0).sample_count == 1);
    assert(!sensor_manager_rtu_degraded() && peer(0).recoveries == 1 && !peer(7).recoveries);
    check_health(false);
    assert(histories == 9 && sent[0] == 0 && sent[1] == 2 && sent[8] == 2);
}

static void grouped_reads(void)
{
    configure(3);
    map.points[0].address = 2;
    map.points[1].address = 0;
    map.points[2].address = 1;
    map.points[1].slave = map.points[2].slave = 1;
    profile.channels[0].settings.scale = 2;
    assert(apply());
    memset(&map, 0, sizeof(map)); /* caller may discard the transaction */
    unsigned before = requests;
    transaction = true;
    run(100);
    assert(requests == before);
    transaction = false;
    run(250);
    assert(requests == before+1 && last_count == 3 && histories == 12);
    assert(snapshot(0).value.f64 == 6 && snapshot(1).value.f64 == 1 && snapshot(2).value.f64 == 2);
}

static void generation_change(void)
{
    configure(2);
    map.points[1].width = 2;
    assert(!apply() && busy);
    map.points[1].width = 1;
    profile.channels[1].source_index = 0;
    assert(!apply() && busy);
    profile.channels[1].source_index = 1;
    fail_local = true;
    assert(!apply() && busy && channel_manager_count() == 4);
    fail_open = true;
    assert(!apply() && busy);
    assert(apply());
    run(10); /* replace a generation during its first request */
    configure(1);
    map.points[0].address = 30;
    assert(apply());
    run(120);
    assert(!snapshot(0).sample_count);
    run(150);
    assert(snapshot(0).sample_count == 1 && snapshot(0).value.f64 == 31);
}

static void maximum_group(void)
{
    configure(8);
    for (unsigned i=0; i<8; ++i)
        map.points[i] = (modbus_rtu_mapping_t){.slave=1,.function=4,.width=2,.type=RTU_U32,.address=2*i};
    assert(apply());
    unsigned before = requests;
    run(200);
    assert(requests == before+1 && last_count == 16 && snapshot(7).value.f64 == 15*65536+16);
    map.points[1].function = 3;
    profile.channels[2].settings.sample_period_ms = 3000;
    map.points[7].address = 18;
    assert(apply());
    before = requests;
    run(300);
    assert(requests == before+5);
}

static void activation_failures(void)
{
    map.points[7] = map.points[0];
    assert(!apply() && busy);
    map.points[7] = (modbus_rtu_mapping_t){0};
    for (unsigned i = 0; i < 10; ++i)
    {
        fail_open = 1;
        assert(!apply() && busy && allocations == 2);
        assert(apply() && opens == closes + 1);
    }
    fail_open = 2; /* Both the candidate and the old bus fail to open. */
    assert(!apply() && !busy && allocations == 1 && channel_manager_count() == 0);
    assert(apply() && busy);
    configure(1);
    profile.channels[0].settings.enabled = false;
    assert(!apply());
    profile.channels[0].flags &= ~TELEMETRY_CHANNEL_FLAG_ENABLED;
    assert(apply() && !busy && allocations == 1);
    configure(0);
    assert(sensor_manager_activate_config(&profile, ++revision));
    assert(opens == closes && !busy && allocations == 1);
}

int main(void)
{
    start_mixed();
    seven_silent_peers();
    grouped_reads();
    generation_change();
    maximum_group();
    failed_points();
    freshness();
    delayed_reply(false, 3999);
    delayed_reply(false, 4000);
    delayed_reply(true, 3999);
    delayed_reply(true, 4000);
    port_recovery();
    offline_and_busy();
    activation_failures();
    printf("RTU mixed activation, scheduling, history and rollback: PASS\n");
    return 0;
}
