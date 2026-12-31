void vTaskDelayUntil(TickType_t *t, TickType_t p){(void)t;(void)p;assert(false);}
static bool pending, freeze, reject_post;
static unsigned offline=2, polls, reads;
static mb_event_t fault=MB_TIMEOUT;
bool mb_transport_post(mb_transport_t *t,const mb_grant_t *g)
{
    assert(!pending);
    if (reject_post) return false;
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
