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
void vTaskDelayUntil(TickType_t *t, TickType_t p){(void)t;(void)p;assert(false);}
static bool pending, freeze;
static unsigned offline=2, polls, reads;
static mb_event_t fault=MB_TIMEOUT;
bool mb_transport_post(mb_transport_t *t,const mb_grant_t *g)
{
    assert(!pending);
    t->grant=*g;
    pending=true;
    ++polls;
    return true;
}
bool mb_transport_take(mb_transport_t *t,uint32_t bank,mb_completion_t *r)
{
    if (!pending) return false;
    pending=false;
    const mb_grant_t *g=&t->grant;
    if (g->bank!=bank) return false;
    *r=(mb_completion_t){.index=g->index,.phase=MB_READY,.bank=bank};
    if (!g->read) return true;
    if (offline & (1u<<g->index))
    {
        r->event=fault;
        return true;
    }
    if (freeze) return true;
    modbus_tcp_request_t q=g->request;
    q.unit=255;
    assert(q.count==2);
    ++reads;
    assert(modbus_tcp_begin(&r->codec,&q)==MODBUS_TCP_PENDING);
    uint8_t bytes[]={0,0,0,0,0,7,255,3,4,0,7,0,8};
    assert(modbus_tcp_feed(&r->codec,bytes,sizeof(bytes))==MODBUS_TCP_OK);
    r->event=MB_READ;
    r->received=(uint32_t)ms-4;
    return true;
}
mb_stop_t mb_transport_stop(mb_transport_t *t){(void)t;pending=false;return MB_STOPPED;}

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
    puts("Mixed Modbus TCP, RTU, local polling and Device Health: PASS");
    return 0;
}
