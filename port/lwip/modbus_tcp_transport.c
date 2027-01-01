#include "modbus_tcp_transport.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include <string.h>

_Static_assert(sizeof(mb_lwip_peer_t) <= 256, "TCP peer storage");
_Static_assert(sizeof(mb_transport_t) <= 512, "TCP transport storage");
_Static_assert(MEMP_NUM_TCP_PCB >= 11 && MEMP_NUM_TCP_SEG >= 52, "TCP pool budget");
_Static_assert(MEM_SIZE >= LWIP_OPCUA_SECURE_SEND_MIN + 4096u, "secure send reserve");

enum { SLOT_FREE, SLOT_POSTED, SLOT_DONE, SLOT_CLOSED };
/* Registered once in core context. Never retain a pointer to a bank. */
static atomic_uint network_epoch;
static netif_ext_callback_t listener;
static bool registered;

static void changed(struct netif *n, netif_nsc_reason_t reason, const netif_ext_callback_args_t *args)
{
    (void)args;
    const unsigned mask = LWIP_NSC_LINK_CHANGED | LWIP_NSC_STATUS_CHANGED |
        LWIP_NSC_IPV4_ADDRESS_CHANGED | LWIP_NSC_IPV4_NETMASK_CHANGED |
        LWIP_NSC_IPV4_GATEWAY_CHANGED | LWIP_NSC_NETIF_REMOVED;
    if (n == netif_default && (reason & mask))
        atomic_fetch_add(&network_epoch, 1u);
}

static void detach(void *arg)
{
    mb_lwip_peer_t *p = arg;
    struct tcp_pcb *pcb = p->pcb;
    if (!pcb)
        return;
    p->pcb = NULL;
    p->unacked = 0;
    tcp_arg(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_abort(pcb);
}

static err_t abort_peer(mb_lwip_peer_t *p, mb_event_t event)
{
    atomic_fetch_add(&p->invalidations, 1u);
    if (event != MB_NONE)
        mb_client_fail(&p->client, event, sys_now());
    detach(p);
    return ERR_ABRT;
}

static void lost(void *arg, err_t err)
{
    (void)err;
    mb_lwip_peer_t *p = arg;
    /* lwIP already freed the PCB. A completed reply stays valid. */
    p->pcb = NULL;
    p->unacked = 0;
    mb_client_closed(&p->client, false, sys_now());
}

static err_t connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    mb_lwip_peer_t *p = arg;
    if (p->pcb != pcb)
        return ERR_OK;
    if (err != ERR_OK || p->epoch != atomic_load(&network_epoch))
        return abort_peer(p, MB_RESET);
    mb_client_connected(&p->client, p->generation, sys_now());
    return p->client.phase == MB_READY ? ERR_OK : abort_peer(p, MB_NONE);
}

static err_t acknowledged(void *arg, struct tcp_pcb *pcb, u16_t bytes)
{
    mb_lwip_peer_t *p = arg;
    if (p->pcb == pcb)
        p->unacked = bytes >= p->unacked ? 0 : (uint16_t)(p->unacked - bytes);
    return ERR_OK;
}

static err_t received(void *arg, struct tcp_pcb *pcb, struct pbuf *buf, err_t err)
{
    mb_lwip_peer_t *p = arg;
    if (p->pcb != pcb)
    {
        if (buf)
            pbuf_free(buf);
        return ERR_OK;
    }
    if (!buf)
    {
        /* Do not invalidate: a reply may await take or the next grant. */
        mb_client_closed(&p->client, true, sys_now());
        detach(p);
        return ERR_ABRT;
    }
    const uint32_t now = sys_now();
    uint8_t bytes[MODBUS_TCP_REPLY_BYTES];
    const u16_t n = buf->tot_len;
    const bool valid = err == ERR_OK && n && n <= sizeof(bytes) &&
                       pbuf_copy_partial(buf, bytes, n, 0) == n;
    pbuf_free(buf);
    if (!valid || p->epoch != atomic_load(&network_epoch))
        return abort_peer(p, MB_BAD_FRAME);
    mb_client_receive(&p->client, p->generation, bytes, n, now);
    if (p->client.phase == MB_BACKOFF)
        return abort_peer(p, MB_NONE);
    tcp_recved(pcb, n);
    return ERR_OK;
}

static bool capacity(void)
{
    return lwip_stats.mem.used <= MEM_SIZE - LWIP_OPCUA_SECURE_SEND_MIN - 2048u &&
           MEMP_STATS_GET(used, MEMP_TCP_SEG) <= MEMP_NUM_TCP_SEG - 16u;
}

static bool destination(const mb_endpoint_t *e, ip_addr_t *ip)
{
    if (!e->port || !e->unit || (e->unit > 247 && e->unit != 255) ||
        !e->ip[0] || e->ip[0] == 127 || e->ip[0] >= 224)
        return false;
    IP_ADDR4(ip, e->ip[0], e->ip[1], e->ip[2], e->ip[3]);
    const ip4_addr_t *local = netif_ip4_addr(netif_default);
    const ip4_addr_t *mask = netif_ip4_netmask(netif_default);
    if (ip4_addr_cmp(ip, local))
        return false;
    const uint32_t hosts = ~lwip_ntohl(ip4_addr_get_u32(mask));
    const uint32_t host = lwip_ntohl(ip4_addr_get_u32(ip)) & hosts;
    return !ip4_addr_netcmp(ip, local, mask) || hosts <= 1 || (host && host != hosts);
}

static mb_event_t open_peer(void *arg, const mb_endpoint_t *endpoint)
{
    mb_lwip_peer_t *p = arg;
    ip_addr_t ip;
    if (!destination(endpoint, &ip))
        return MB_INVALID;
    if (!capacity())
        return MB_NO_RESOURCE;
    struct tcp_pcb *pcb = tcp_new();
    if (!pcb)
        return MB_NO_RESOURCE;
    p->pcb = pcb;
    p->generation = p->client.generation;
    tcp_setprio(pcb, TCP_PRIO_MIN);
    tcp_arg(pcb, p);
    tcp_err(pcb, lost);
    tcp_recv(pcb, received);
    tcp_sent(pcb, acknowledged);
    const err_t err = tcp_connect(pcb, &ip, endpoint->port, connected);
    return err == ERR_OK ? MB_NONE : err == ERR_MEM ? MB_NO_RESOURCE : MB_RESET;
}

static int write_peer(void *arg, const uint8_t *bytes, size_t count)
{
    mb_lwip_peer_t *p = arg;
    if (p->unacked)
        return 0;
    if (!capacity())
        return MB_WRITE_STARVED;
    const err_t err = tcp_write(p->pcb, bytes, (u16_t)count, TCP_WRITE_FLAG_COPY);
    if (err != ERR_OK)
        return err == ERR_MEM ? MB_WRITE_STARVED : -1;
    p->unacked = (uint16_t)count;
    /* An output delay does not undo an accepted COPY. */
    (void)tcp_output(p->pcb);
    return (int)count;
}

static const mb_io_t io = {open_peer, write_peer, detach};

static void reset_pair(mb_transport_t *t)
{
    for (unsigned i = 0; i < MB_PEERS; ++i)
    {
        mb_lwip_peer_t *p = &t->peers[i];
        detach(p);
        p->client = (mb_client_t){.generation = p->client.generation + 1u};
        p->epoch = t->epoch;
    }
}

static bool admit(mb_transport_t *t, mb_client_t *c, uint32_t now)
{
    unsigned field = 0;
    for (unsigned i = 0; i < MB_PEERS; ++i)
        field += t->peers[i].pcb != NULL;
    if (MEMP_STATS_GET(used, MEMP_TCP_PCB) <= 7u + field)
        return true;
    mb_client_fail(c, MB_NO_RESOURCE, now);
    return false;
}

static void advance(mb_transport_t *t, mb_lwip_peer_t *p, uint32_t now)
{
    const mb_grant_t *g = &t->grant;
    mb_client_t *c = &p->client;
    if (c->event != MB_NONE)
        return;
    if (!t->online || now - t->online_since < 100u * g->index)
        return;
    if (c->phase == MB_DOWN || c->phase == MB_BACKOFF)
    {
        c->endpoint = g->endpoint;
        if (c->phase == MB_BACKOFF && now - c->started < c->delay)
            return;
        if (!admit(t, c, now))
            return;
    }
    mb_client_step(c, &io, p, g->read ? &g->request : NULL, t->posted, now);
}

static bool network_ready(void)
{
    return netif_default && netif_is_up(netif_default) && netif_is_link_up(netif_default) &&
           !ip4_addr_isany_val(*netif_ip4_addr(netif_default));
}

static void service(void *arg)
{
    mb_transport_t *t = arg;
    if (atomic_load(&t->stopping))
    {
        reset_pair(t);
        atomic_store(&t->state, SLOT_CLOSED);
        return;
    }
    if (!registered)
    {
        netif_add_ext_callback(&listener, changed);
        registered = true;
    }
    const uint32_t now = sys_now(), epoch = atomic_load(&network_epoch);
    const bool online = network_ready();
    const mb_grant_t *g = &t->grant;
    const bool changed_network = t->active && (epoch != t->epoch || online != t->online);
    if (!t->active || changed_network || g->bank != t->bank)
    {
        t->active = true;
        t->epoch = epoch;
        t->bank = g->bank;
        t->online = online;
        t->online_since = now;
        reset_pair(t);
    }
    mb_lwip_peer_t *p = &t->peers[g->index];
    mb_client_t *c = &p->client;
    if (changed_network || !online)
        c->event = MB_NETWORK_CHANGED;
    else
        advance(t, p, now);
    mb_completion_t *completion = &t->completions[g->index];
    *completion = (mb_completion_t){
        .index = g->index, .bank = g->bank, .epoch = epoch, .generation = c->generation,
        .phase = c->phase, .event = c->event, .received = c->received
    };
    if (c->event == MB_READ || c->event == MB_EXCEPTION)
    {
        completion->codec = c->codec;
        if (!c->next_id)
        {
            detach(p);
            c->phase = completion->phase = MB_DOWN;
        }
    }
    t->completion_stamp = atomic_load(&p->invalidations);
    c->event = MB_NONE;
    atomic_store(&t->state, SLOT_DONE);
}

/* The netif becomes default only after lwIP starts. Its mailbox asserts
 * when posted to earlier, or after a failed Ethernet initialization. */
static bool lwip_started(void)
{
    return netif_default != NULL;
}

static bool enqueue(mb_transport_t *t)
{
    atomic_store(&t->state, SLOT_POSTED);
    if (tcpip_try_callback(service, t) == ERR_OK)
        return true;
    atomic_store(&t->state, SLOT_FREE);
    return false;
}

bool mb_transport_post(mb_transport_t *t, const mb_grant_t *g)
{
    if (!t || !g || g->index >= MB_PEERS || atomic_load(&t->stopping) ||
        atomic_load(&t->state) != SLOT_FREE || !lwip_started())
        return false;
    t->grant = *g;
    const unsigned i = g->index;
    /* An idle poll refused by the core is not an attempt to send a
     * later read. Retries of the same operation retain their deadline. */
    if (!t->retry[i] || t->retry_bank[i] != g->bank || t->retry_read[i] != g->read)
    {
        t->retry_read[i] = g->read;
        t->first_post[i] = sys_now();
        t->retry_bank[i] = g->bank;
    }
    t->posted = t->first_post[i];
    t->retry[i] = !enqueue(t);
    if (t->retry[i] && t->post_failures[i] != UINT32_MAX)
        ++t->post_failures[i];
    return !t->retry[i];
}

bool mb_transport_take(mb_transport_t *t, uint32_t bank, mb_completion_t *out)
{
    if (!t || !out || atomic_load(&t->stopping) || atomic_load(&t->state) != SLOT_DONE)
        return false;
    const unsigned i = t->grant.index;
    const mb_completion_t *completion = &t->completions[i];
    const bool current = completion->bank == bank &&
                         completion->epoch == atomic_load(&network_epoch) &&
                         t->completion_stamp == atomic_load(&t->peers[i].invalidations);
    if (current)
        *out = *completion;
    atomic_store(&t->state, SLOT_FREE);
    return current;
}

mb_stop_t mb_transport_stop(mb_transport_t *t)
{
    const uint32_t now = sys_now();
    if (!atomic_exchange(&t->stopping, true))
        t->stop_started = now;
    const unsigned state = atomic_load(&t->state);
    if (state == SLOT_CLOSED)
        return MB_STOPPED;
    if (!lwip_started() && state == SLOT_FREE && !t->active)
    {
        /* The core never saw this pair. */
        atomic_store(&t->state, SLOT_CLOSED);
        return MB_STOPPED;
    }
    if (state != SLOT_POSTED && lwip_started())
        (void)enqueue(t);
    return now - t->stop_started >= MB_CLOSE_MS ? MB_STALLED : MB_STOPPING;
}
