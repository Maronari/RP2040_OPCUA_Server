#include "../modbus_rtu/schedule_fixture.h"
#include "services/device_health_service.h"
#include "services/diag_service.h"
#include "services/config_import_service.h"
#include "services/firmware_update_service.h"
#include "ua_port_alloc.h"

void diag_service_get_heap_stats(diag_service_heap_stats_t *o)
{
    o->available_heap_bytes=50000;
    o->largest_free_block_bytes=20000;
}
void diag_service_get_system_stats(diag_service_system_stats_t *o){o->last_fault_code=DIAG_FAULT_CODE_NONE;}
void firmware_update_service_get_status(firmware_update_service_status_t *o){o->session_active=false;}
void config_import_service_get_status(config_import_service_status_t *o){o->session_active=false;}
void ua_port_alloc_get_stats(ua_port_alloc_stats_t *o){o->psram_ready=false;}
#include "schedule_transport.h"

static void saturated_status(void)
{
    mb_schedule_t s = {.count=1, .enabled=1, .members={1}, .groups={{.period=2000,.members=1}}};
    mb_transport_t bus = {0};
    mb_status_t *d = &s.status[0];
    d->valid = true;
    d->age_ms = UINT32_MAX-1;
    d->requests = d->timeouts = UINT32_MAX;
    offline = 1;
    fault = MB_TIMEOUT;
    assert(!mb_pump(&s,&bus,1,100));
    assert(!mb_pump(&s,&bus,1,105));
    assert(mb_pump(&s,&bus,1,110));
    assert(d->age_ms == UINT32_MAX && d->requests == UINT32_MAX && d->timeouts == UINT32_MAX);
    assert(d->last_cause == MB_TIMEOUT && mb_finish(&s));
    assert(mb_transport_stop(&bus) == MB_STOPPED);
}

static void busy_recovery(void)
{
    mb_schedule_t s = {.count=1, .enabled=1, .members={1}, .groups={{.period=2000,.members=1}}};
    mb_transport_t bus = {0};
    offline = 1;
    fault = MB_BUSY;
    reject_post = true;
    assert(!mb_pump(&s, &bus, 1, 0));
    assert(s.status[0].admissions == 1 && !s.pending[0]);
    reject_post = false;
    assert(!mb_pump(&s, &bus, 1, 5));
    assert(!mb_pump(&s, &bus, 1, 10));
    assert(s.pending[0] && s.status[0].requests == 1);
    assert(!mb_pump(&s, &bus, 1, 15));
    assert(s.pending[0] && s.status[0].requests == 2);
    fault = MB_TIMEOUT;
    assert(mb_pump(&s, &bus, 1, 20));
    assert(mb_finish(&s) && !s.pending[0]);
    assert(mb_transport_stop(&bus) == MB_STOPPED);
}

static void local_shortage(void)
{
    mb_schedule_t s = {.count=1, .enabled=1, .good=1, .members={1}, .periods={2000},
                       .groups={{.period=2000,.members=1}}};
    mb_transport_t bus = {0};
    offline = 1;
    fault = MB_NO_RESOURCE;
    assert(!mb_pump(&s, &bus, 1, 0) && !mb_pump(&s, &bus, 1, 5));
    assert(s.pending[0]);
    assert(!mb_pump(&s, &bus, 1, 10));
    assert(!s.failed && !s.notify && s.status[0].admissions == 1);
    assert(s.pending[0] && s.status[0].requests == 2 && !mb_finish(&s));
    /* Points nobody could read still age into Uncertain. */
    for (unsigned t = 15; t < 4000; t += 5)
        assert(!mb_pump(&s, &bus, 1, t));
    assert(mb_pump(&s, &bus, 1, 4000) && s.stale == 1 && !s.failed && mb_finish(&s));
    assert(mb_transport_stop(&bus) == MB_STOPPED);
}

static void late_clock(void)
{
    mb_schedule_t s = {.count=1, .enabled=1, .members={1}, .groups={{.period=2000,.count=2,.function=3,.members=1}}};
    mb_transport_t bus = {0};
    offline = 0;
    freeze = false;
    assert(!mb_pump(&s, &bus, 1, 1000) && !mb_pump(&s, &bus, 1, 1005));
    ms = 1010 + 3 + 4; /* The mock receives at ms - 4, after this pass began. */
    assert(mb_pump(&s, &bus, 1, 1010));
    assert(s.ready == 1 && s.reply.received == 1010 && s.status[0].replies == 1);
    assert(mb_transport_stop(&bus) == MB_STOPPED);
}

static void orderly_reconnect(void)
{
    mb_schedule_t s = {.count=2, .enabled=3, .good=1, .members={3}, .started=true, .last_post=100, .previous=100,
                       .first=100, .status={{.phase=MB_CONNECTING}}, .periods={2000,2000},
                       .groups={{.period=2000,.members=1,.due=2000},{.period=2000,.members=2,.due=2000}}};
    mb_transport_t bus = {.grant={.bank=1}};
    pending = true;
    assert(!mb_pump(&s, &bus, 1, 100));
    assert(s.groups[0].due == 2000 && s.groups[1].due == 100);
    assert(mb_transport_stop(&bus) == MB_STOPPED);
}

static void mixed(void)
{
    configure(0);
    assert(channel_manager_init() && sensor_manager_init());
    configure(1);
    profile.modbus_rtu=map;
    for (unsigned i=0;i<4;i++)
    {
        config_channel_definition_t *c=&profile.channels[i+2];
        *c=profile.channels[0];
        c->driver_id=12;
        c->source_index=i;
        snprintf(c->id,sizeof(c->id),"tcp%u",i);
        profile.modbus_tcp.points[i]=(mb_mapping_t){i%2,i/2,3,0,1,0,0};
    }
    fail_alloc=true;
    assert(!sensor_manager_activate_config(&profile,revision+1));
    fail_alloc=false;
    assert(sensor_manager_activate_config(&profile,++revision));
    run(300);
    assert(requests && local && reads==1 && polls<=61);
    assert(snapshot(2).value.f64==7 && snapshot(3).value.f64==8);
    assert(snapshot(2).last_update_ms%5 == snapshot(3).last_update_ms%5);
    assert(snapshot(4).quality==SERVICE_QUALITY_BAD);
    mb_status_t d;
    assert(sensor_manager_tcp_snapshot(1,&d) && d.timeouts && d.degraded);
    device_health_report_t report;
    device_health_service_get_report(&report);
    assert(report.reasons==DEVICE_HEALTH_REASON_TCP_DEGRADED);
    offline=3;
    silent=1;
    fault=MB_BAD_FRAME;
    run(2100);
    device_health_service_get_report(&report);
    assert(report.reasons==(DEVICE_HEALTH_REASON_TCP_DEGRADED|DEVICE_HEALTH_REASON_RTU_DEGRADED));
    assert(snapshot(2).sample_count==1 && snapshot(2).quality==SERVICE_QUALITY_BAD);
    offline=silent=0;
    run(5000);
    assert(!sensor_manager_tcp_degraded() && snapshot(4).quality==SERVICE_QUALITY_GOOD);
    freeze=true;
    run(4500);
    assert(snapshot(2).quality==SERVICE_QUALITY_UNCERTAIN);
    configure(0);
    assert(sensor_manager_activate_config(&profile,++revision));
    run(100);
    assert(allocations==1 && !sensor_manager_tcp_degraded());
}
int main(void)
{
    mixed();
    saturated_status();
    busy_recovery();
    local_shortage();
    late_clock();
    orderly_reconnect();
    puts("Mixed Modbus TCP, RTU, local polling and Device Health: PASS");
    return 0;
}
