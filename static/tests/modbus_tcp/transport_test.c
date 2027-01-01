/* Link the real raw binding against the SDK declarations and a scripted core. */
#include "modbus_tcp_transport.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct netif nic;
struct netif *netif_default = &nic;
struct stats_ lwip_stats;
static struct stats_mem pcbs, segments;
static uint32_t now;
static struct tcp_pcb pool[2];
static bool used[2], full, oom;
static err_t connect_error, write_error;
static unsigned writes, freed;
static tcpip_callback_fn pending;
static netif_ext_callback_fn change;
static void *context;
static mb_transport_t bus;
static mb_grant_t grant = {.bank=1, .endpoint={{192,168,0,9},255,502}, .request={0,100,2,0,3}};

u32_t sys_now(void) { return now; }
u32_t lwip_htonl(u32_t n) { return __builtin_bswap32(n); }
void netif_add_ext_callback(netif_ext_callback_t *cb, netif_ext_callback_fn fn)
{
    assert(cb && !change);
    change = fn;
}
err_t tcpip_try_callback(tcpip_callback_fn fn, void *arg)
{
    assert(!pending);
    if (full)
        return ERR_MEM;
    pending = fn;
    context = arg;
    return ERR_OK;
}
static void run(void)
{
    tcpip_callback_fn fn = pending;
    pending = NULL;
    assert(fn);
    fn(context);
}
struct tcp_pcb *tcp_new(void)
{
    if (oom)
        return NULL;
    unsigned i = used[0] ? 1 : 0;
    assert(!used[i]);
    used[i] = true;
    ++pcbs.used;
    pool[i] = (struct tcp_pcb){0};
    return &pool[i];
}
void tcp_setprio(struct tcp_pcb *p, u8_t prio) { assert(p && prio == TCP_PRIO_MIN); }
void tcp_arg(struct tcp_pcb *p, void *arg) { p->callback_arg = arg; }
void tcp_err(struct tcp_pcb *p, tcp_err_fn fn) { p->errf = fn; }
void tcp_sent(struct tcp_pcb *p, tcp_sent_fn fn) { p->sent = fn; }
void tcp_recv(struct tcp_pcb *p, tcp_recv_fn fn) { p->recv = fn; }
err_t tcp_connect(struct tcp_pcb *p, const ip_addr_t *ip, u16_t port, tcp_connected_fn fn)
{
    assert(ip && port == 502);
    p->connected = fn;
    return connect_error;
}
void tcp_abort(struct tcp_pcb *p)
{
    assert(!p->callback_arg && !p->errf && !p->sent && !p->recv);
    assert(used[p-pool]);
    used[p-pool] = false;
    --pcbs.used;
}
err_t tcp_write(struct tcp_pcb *p, const void *data, u16_t n, u8_t flags)
{
    assert(p && data && n == 12 && flags == TCP_WRITE_FLAG_COPY);
    ++writes;
    return write_error;
}
err_t tcp_output(struct tcp_pcb *p) { assert(p); return ERR_MEM; }
void tcp_recved(struct tcp_pcb *p, u16_t n) { assert(p && n); }
u8_t pbuf_free(struct pbuf *p) { assert(p); ++freed; return 1; }
u16_t pbuf_copy_partial(const struct pbuf *p, void *dst, u16_t n, u16_t offset)
{
    assert(!offset && n <= p->len);
    memcpy(dst,p->payload,n);
    return n;
}
static mb_completion_t tick(bool read)
{
    mb_completion_t out;
    grant.read = read;
    assert(mb_transport_post(&bus,&grant));
    assert(!mb_transport_post(&bus,&grant));
    run();
    assert(mb_transport_take(&bus,grant.bank,&out));
    assert(out.index == grant.index && out.bank == grant.bank);
    return out;
}
static void stop(void)
{
    assert(mb_transport_stop(&bus) == MB_STOPPING);
    run();
    assert(mb_transport_stop(&bus) == MB_STOPPED);
    assert(mb_transport_stop(&bus) == MB_STOPPED);
    assert(!used[0] && !used[1] && !pending && !pcbs.used);
    bus = (mb_transport_t){0};
    grant.index = 0;
}
static void establish(struct tcp_pcb *p)
{
    assert(p->connected(p->callback_arg,p,ERR_OK) == ERR_OK);
}
static err_t input(struct tcp_pcb *p, void *data, u16_t n)
{
    struct pbuf buf = {.payload=data,.len=n,.tot_len=n};
    const unsigned before = freed;
    err_t ret = p->recv(p->callback_arg,p,&buf,ERR_OK);
    assert(freed == before+1);
    return ret;
}
static void reply(struct tcp_pcb *p, uint16_t id)
{
    uint8_t bytes[] = {id>>8,(uint8_t)id,0,0,0,7,255,3,4,0x3f,0x80,0,0};
    assert(input(p,bytes,6) == ERR_OK);
    assert(input(p,bytes+6,7) == ERR_OK);
    mb_completion_t result = tick(false);
    assert(result.event == MB_READ && result.received == now);
    const modbus_register_point_t point = {100,MODBUS_F32,2,0,0,1,0};
    double value = 0;
    assert(modbus_tcp_decode(&result.codec,&point,&value) == MODBUS_REGISTER_OK && value == 1);
}
static void admission(void)
{
    full = true;
    assert(!mb_transport_post(&bus,&grant));
    full = false;
    pcbs.used = 8;
    assert(tick(false).event == MB_NO_RESOURCE);
    pcbs.used = 0;
    stop();
    segments.used = 37;
    assert(tick(false).event == MB_NO_RESOURCE);
    segments.used = 0;
    stop();
    lwip_stats.mem.used = 2049;
    assert(tick(false).event == MB_NO_RESOURCE);
    lwip_stats.mem.used = 0;
    stop();
    oom = true;
    assert(tick(false).event == MB_NO_RESOURCE);
    oom = false;
    stop();
    connect_error = ERR_CONN;
    assert(tick(false).event == MB_RESET);
    connect_error = ERR_OK;
    stop();
    const uint8_t rejected[] = {0,1,255};
    for (unsigned i=0;i<sizeof(rejected);++i)
    {
        grant.endpoint.ip[3] = rejected[i];
        assert(tick(false).event == MB_INVALID);
        stop();
    }
    grant.endpoint.ip[3] = 9;
}
static void progress(void)
{
    now = UINT32_MAX-200;
    assert(tick(false).phase == MB_CONNECTING);
    grant.index = 1;
    now += 99;
    assert(tick(false).phase == MB_DOWN);
    ++now;
    assert(tick(false).phase == MB_CONNECTING);
    struct tcp_pcb *p = pool+1;
    establish(p);
    write_error = ERR_MEM;
    assert(tick(true).phase == MB_SENDING);
    write_error = ERR_OK;
    assert(tick(false).phase == MB_WAITING);
    const unsigned count = writes;
    assert(tick(false).phase == MB_WAITING && writes == count);
    reply(p,0);
    assert(tick(true).phase == MB_SENDING && writes == count);
    p->sent(p->callback_arg,p,12);
    assert(tick(false).phase == MB_WAITING);
    uint8_t ex[] = {0,1,0,0,0,3,255,131,2};
    assert(input(p,ex,9) == ERR_OK);
    assert(tick(false).event == MB_EXCEPTION);
    grant.index = 0;
    now += 300;
    assert(tick(false).event == MB_TIMEOUT);
    assert(!used[0] && used[1]);
    for (unsigned delay=500,i=0;i<6;++i)
    {
        now += delay-1;
        assert(tick(false).phase == MB_BACKOFF);
        ++now;
        assert(tick(false).phase == MB_CONNECTING);
        now += 400;
        assert(tick(false).event == MB_TIMEOUT);
        if (delay < 8000)
            delay *= 2;
    }
    stop();
}
static void restart(void)
{
    struct tcp_pcb *p = pool;
    assert(tick(false).phase == MB_CONNECTING);
    establish(p);
    for (unsigned i=0;i<100;++i)
    {
        assert(tick(true).phase == MB_WAITING);
        uint16_t id = bus.peers[0].client.next_id-1;
        reply(p,id);
        used[0] = false;
        --pcbs.used;
        p->errf(p->callback_arg,ERR_RST);
        assert(tick(false).event == MB_RESET);
        now += 500;
        assert(tick(false).phase == MB_CONNECTING);
        establish(p);
    }
    bus.peers[0].client.next_id = UINT16_MAX;
    assert(tick(true).phase == MB_WAITING);
    reply(p,65535);
    assert(!used[0]);
    assert(tick(false).phase == MB_CONNECTING);
    establish(p);
    assert(tick(true).phase == MB_WAITING);
    reply(p,0);
    stop();
}
static void faults(void)
{
    struct tcp_pcb *p = pool;
    uint8_t bytes[42] = {0};
    for (unsigned i=0;i<4;++i)
    {
        assert(tick(false).phase == MB_CONNECTING);
        establish(p);
        assert(tick(true).phase == MB_WAITING);
        if (!i)
        {
            now += 119;
            assert(input(p,bytes,1) == ERR_OK);
            ++now;
            assert(input(p,bytes,1) == ERR_ABRT);
            assert(tick(false).event == MB_TIMEOUT);
        }
        else if (i == 1)
        {
            assert(p->recv(p->callback_arg,p,NULL,ERR_OK) == ERR_ABRT);
            assert(tick(false).event == MB_RESET);
        }
        else
        {
            assert(input(p,bytes,i == 2 ? 42 : 7) == ERR_ABRT);
            assert(tick(false).event == MB_BAD_FRAME);
        }
        assert(!used[0]);
        stop();
    }
}
static void link_changes(void)
{
    for (unsigned i=0;i<5;++i)
    {
        assert(tick(false).phase == MB_CONNECTING);
        if (i == 4)
        {
            now += 400;
            assert(tick(false).event == MB_TIMEOUT);
        }
        else if (i)
        {
            establish(pool);
            write_error = i == 2 ? ERR_MEM : ERR_OK;
            if (i > 1)
                tick(true);
            write_error = ERR_OK;
        }
        nic.flags = NETIF_FLAG_UP;
        change(&nic,LWIP_NSC_LINK_CHANGED,NULL);
        assert(tick(false).event == MB_NETWORK_CHANGED && !used[0]);
        now += 9000;
        assert(tick(false).phase == MB_DOWN);
        nic.flags |= NETIF_FLAG_LINK_UP;
        change(&nic,LWIP_NSC_LINK_CHANGED,NULL);
        assert(tick(false).event == MB_NETWORK_CHANGED);
        assert(tick(false).phase == MB_CONNECTING);
        establish(pool);
        assert(tick(true).phase == MB_WAITING);
        reply(pool,0);
        stop();
    }
}
static void cancellation(void)
{
    mb_completion_t out;
    grant.read = false;
    assert(mb_transport_post(&bus,&grant));
    run();
    change(&nic,LWIP_NSC_IPV4_GATEWAY_CHANGED,NULL);
    assert(!mb_transport_take(&bus,grant.bank,&out));
    assert(mb_transport_post(&bus,&grant));
    run();
    ++grant.bank;
    assert(!mb_transport_take(&bus,grant.bank,&out));
    assert(tick(false).phase == MB_CONNECTING);
    assert(mb_transport_post(&bus,&grant));
    assert(mb_transport_stop(&bus) == MB_STOPPING);
    now += 40;
    assert(mb_transport_stop(&bus) == MB_STALLED);
    run();
    assert(mb_transport_stop(&bus) == MB_STOPPED && !pcbs.used);
    bus = (mb_transport_t){0};
}
static void queue_deadlines(void)
{
    full = true;
    grant.read = false;
    bus.post_failures[0] = UINT32_MAX-1;
    assert(!mb_transport_post(&bus,&grant));
    assert(!mb_transport_post(&bus,&grant));
    assert(bus.post_failures[0] == UINT32_MAX);
    now += 400;
    full = false;
    assert(tick(false).event == MB_NO_RESOURCE && !used[0]);
    stop();

    assert(tick(false).phase == MB_CONNECTING);
    establish(pool);
    const unsigned before = writes;
    full = true;
    grant.read = true;
    assert(!mb_transport_post(&bus,&grant));
    now += 119;
    full = false;
    write_error = ERR_MEM;
    assert(tick(true).phase == MB_SENDING);
    ++now;
    /* Nothing was sent. The healthy connection and its ID survive. */
    mb_completion_t local = tick(true);
    assert(local.event == MB_NO_RESOURCE && local.phase == MB_READY);
    assert(writes == before+1 && used[0] && !bus.peers[0].client.next_id);
    write_error = ERR_OK;
    segments.used = 37;
    assert(tick(true).phase == MB_SENDING && writes == before+1);
    now += MB_REPLY_MS;
    assert(tick(false).event == MB_NO_RESOURCE && used[0]);
    segments.used = 0;
    assert(tick(true).phase == MB_WAITING);
    reply(pool,0);
    /* A peer that never acknowledges the last request is not local. */
    assert(tick(true).phase == MB_SENDING);
    now += MB_REPLY_MS;
    assert(tick(false).event == MB_TIMEOUT && !used[0]);
    stop();
}

static void local_backoff(void)
{
    oom = true;
    assert(tick(false).event == MB_NO_RESOURCE);
    for (unsigned i=0;i<4;++i)
    {
        now += 499;
        assert(tick(false).phase == MB_BACKOFF);
        ++now;
        assert(tick(false).event == MB_NO_RESOURCE);
    }
    oom = false;
    stop();
}

static void close_after_reply(void)
{
    uint8_t bytes[] = {0,0,0,0,0,7,255,3,4,0x3f,0x80,0,0};
    for (unsigned i=0;i<4;++i)
    {
        mb_completion_t out;
        assert(tick(false).phase == MB_CONNECTING);
        establish(pool);
        assert(tick(true).phase == MB_WAITING);
        assert(input(pool,bytes,sizeof(bytes)) == ERR_OK);
        grant.read = false;
        assert(mb_transport_post(&bus,&grant));
        if (i & 1) /* Between the grant and take. */
            run();
        if (i & 2)
        {
            used[0] = false;
            --pcbs.used;
            pool->errf(pool->callback_arg,ERR_RST);
        }
        else
            assert(pool->recv(pool->callback_arg,pool,NULL,ERR_OK) == ERR_ABRT);
        if (!(i & 1))
            run();
        assert(!used[0] && mb_transport_take(&bus,grant.bank,&out));
        assert(out.event == MB_READ && out.codec.used == sizeof(bytes));
        /* Only a reset after the reply was handed over is a loss. */
        assert(tick(false).event == (i == 3 ? MB_RESET : MB_NONE));
        now += 500;
        assert(tick(false).phase == MB_CONNECTING);
        /* Accepting and closing without a reply is a failure. */
        establish(pool);
        assert(pool->recv(pool->callback_arg,pool,NULL,ERR_OK) == ERR_ABRT);
        assert(tick(false).event == MB_RESET);
        stop();
    }
}

static void before_lwip(void)
{
    mb_transport_t idle = {0};
    netif_default = NULL;
    assert(!mb_transport_post(&idle,&grant) && !pending && !idle.retry[0]);
    assert(mb_transport_stop(&idle) == MB_STOPPED && mb_transport_stop(&idle) == MB_STOPPED);
    assert(!pending);
    netif_default = &nic;
}

static void idle_pressure_before_read(void)
{
    assert(tick(false).phase == MB_CONNECTING);
    establish(pool);
    assert(tick(false).phase == MB_READY);
    full = true;
    grant.read = false;
    assert(!mb_transport_post(&bus, &grant));
    now += MB_REPLY_MS;
    full = false;
    assert(tick(true).phase == MB_WAITING);
    reply(pool, 0);
    stop();
}

static void stale_completion(void)
{
    mb_completion_t out;
    assert(tick(false).phase == MB_CONNECTING);
    establish(pool);
    assert(tick(true).phase == MB_WAITING);
    uint8_t bytes[] = {0,0,0,0,0,7,255,3,4,0x3f,0x80,0,0};
    assert(input(pool,bytes,sizeof(bytes)) == ERR_OK);
    grant.read = false;
    assert(mb_transport_post(&bus,&grant));
    run();
    assert(input(pool,bytes,sizeof(bytes)) == ERR_ABRT);
    assert(!mb_transport_take(&bus,grant.bank,&out));
    assert(tick(false).event == MB_BAD_FRAME);
    stop();
}

static int partial(void *arg, const uint8_t *bytes, size_t count)
{
    mb_client_t *c = arg;
    assert(bytes == c->codec.tx+c->sent && count == 12u-c->sent);
    return 3;
}
static void short_writes(void)
{
    mb_client_t c = {.phase=MB_READY,.endpoint=grant.endpoint,.generation=9};
    const mb_io_t io = {.write=partial};
    mb_client_step(&c,&io,&c,&grant.request,now,now);
    mb_client_receive(&c,8,NULL,0,now);
    for (unsigned i=1;i<=3;++i)
    {
        assert(c.phase == MB_SENDING && c.sent == i*3);
        mb_client_step(&c,&io,&c,NULL,now,now+i);
    }
    assert(c.phase == MB_WAITING && c.started == now);
}
int main(void)
{
    nic.flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    IP_ADDR4(&nic.ip_addr,192,168,0,1);
    IP_ADDR4(&nic.netmask,255,255,255,0);
    lwip_stats.memp[MEMP_TCP_PCB] = &pcbs;
    lwip_stats.memp[MEMP_TCP_SEG] = &segments;
    admission();
    progress();
    restart();
    faults();
    link_changes();
    cancellation();
    queue_deadlines();
    local_backoff();
    close_after_reply();
    before_lwip();
    idle_pressure_before_read();
    stale_completion();
    short_writes();
    puts("Modbus TCP client and scripted lwIP core: PASS");
    return 0;
}
