#include "drivers/modbus_tcp_channel_driver.h"
#include "services/platform_limits.h"
#include <string.h>

_Static_assert(sizeof(mb_config_t) == 80, "TCP mapping layout");
_Static_assert(sizeof(mb_schedule_t) <= 1024, "TCP schedule budget");

static void increment(uint32_t *p)
{
    if (*p != UINT32_MAX)
        ++*p;
}

static uint32_t elapsed(uint32_t age, uint32_t delta)
{
    return UINT32_MAX - age < delta ? UINT32_MAX : age + delta;
}

bool mb_valid_point(const mb_mapping_t *m, const telemetry_channel_settings_t *v,
                    unsigned kind, unsigned type, unsigned flags, unsigned source_flags)
{
    if (!m || !v || m->endpoint >= MB_PEERS || !modbus_period_valid(v->sample_period_ms))
        return false;
    const modbus_register_point_t point = {m->address,m->type,m->width,m->byte_order,m->word_order,
                                           v->scale,v->offset};
    return modbus_read_valid(m->function,m->address,m->width) && modbus_point_valid(&point) &&
        kind == TELEMETRY_CHANNEL_KIND_ANALOG && type == TELEMETRY_CHANNEL_VALUE_DOUBLE &&
        !source_flags && !(flags & ~7u) && v->enabled == ((flags & TELEMETRY_CHANNEL_FLAG_ENABLED) != 0);
}

static bool precedes(const mb_schedule_t *s, unsigned a, unsigned b)
{
    const mb_mapping_t *x = &s->config.points[a], *y = &s->config.points[b];
    if (x->endpoint != y->endpoint) return x->endpoint < y->endpoint;
    if (x->function != y->function) return x->function < y->function;
    if (s->periods[a] != s->periods[b]) return s->periods[a] < s->periods[b];
    return x->address < y->address;
}

static void group(mb_schedule_t *s, unsigned k)
{
    const mb_mapping_t *m = &s->config.points[k];
    const uint32_t end = (uint32_t)m->address + m->width;
    mb_group_t *g = s->count ? &s->groups[s->count-1] : NULL;
    if (!g || g->endpoint != m->endpoint || g->function != m->function ||
        g->period != s->periods[k] || m->address > (uint32_t)g->address + g->count ||
        end - g->address > MODBUS_MAX_REGISTERS)
    {
        g = &s->groups[s->count++];
        g->period = s->periods[k];
        g->endpoint = m->endpoint;
        g->function = m->function;
        g->address = m->address;
    }
    if (end > (uint32_t)g->address + g->count)
        g->count = (uint16_t)(end - g->address);
    g->members |= 1u << k;
    s->members[m->endpoint] |= 1u << k;
}

bool mb_prepare(mb_schedule_t *s, const mb_config_t *config, channel_config_t *channels, size_t count)
{
    if (!s || !config || !channels || count > PLATFORM_CHANNEL_LIMIT)
        return false;
    memset(s, 0, sizeof(*s));
    s->config = *config;
    uint8_t seen = 0, order[MB_POINTS], n = 0;
    for (size_t i = 0; i < count; ++i)
    {
        channel_config_t *c = &channels[i];
        if (c->driver != &modbus_tcp_channel_driver)
            continue;
        const unsigned k = c->metadata.source.source_index;
        if (k >= MB_POINTS || (seen & (1u << k)) ||
            !mb_valid_point(&config->points[k], &c->settings, c->metadata.kind, c->metadata.value_type,
                            c->metadata.flags, c->metadata.source.source_flags))
            return false;
        seen |= 1u << k;
        c->driver_context = NULL;
        if (!c->settings.enabled)
            continue;
        c->driver_context = s;
        s->enabled |= 1u << k;
        s->periods[k] = (uint16_t)c->settings.sample_period_ms;
        unsigned j = n++;
        while (j && precedes(s,k,order[j-1]))
        {
            order[j] = order[j-1];
            --j;
        }
        order[j] = k;
    }
    for (unsigned i = 0; i < n; ++i)
        group(s,order[i]);
    return true;
}

static void fail(mb_schedule_t *s, unsigned peer, uint8_t bits, mb_event_t cause)
{
    s->status[peer].last_cause = cause;
    s->notify |= bits & ~s->failed;
    s->failed |= bits;
    s->stale &= ~bits;
    s->notified_stale &= ~bits;
}

static void complete(mb_schedule_t *s, unsigned peer, uint32_t now)
{
    const mb_completion_t *r = &s->reply;
    mb_status_t *d = &s->status[peer];
    const unsigned pending = s->pending[peer];
    s->pending[peer] = 0;
    if (!pending)
        return;
    mb_group_t *g = &s->groups[pending-1];
    if (r->event == MB_EXCEPTION)
    {
        increment(&d->exceptions);
        d->exception = r->codec.exception_code;
        fail(s,peer,g->members,MB_EXCEPTION);
        return;
    }
    increment(&d->replies);
    if (now - r->received < 2u*g->period)
        s->ready = g->members;
}

static void connection_state(mb_schedule_t *s, unsigned i, mb_phase_t phase, uint32_t now)
{
    mb_status_t *d = &s->status[i];
    /* Refresh lost groups at once. After an orderly close keep the period. */
    if (phase == MB_READY && d->phase == MB_CONNECTING)
        for (unsigned j=0;j<s->count;++j)
            if (s->groups[j].endpoint == i && (s->groups[j].members & (s->failed | ~s->good)))
                s->groups[j].due = now;
    if (phase == MB_CONNECTING && d->phase != MB_CONNECTING)
    {
        if (d->attempts)
            increment(&d->reconnects);
        increment(&d->attempts);
    }
    d->phase = phase;
}

/* No request was sent. Let a later READY grant select the group again. */
static void release(mb_schedule_t *s, unsigned peer, uint32_t now)
{
    if (s->pending[peer])
        s->groups[s->pending[peer] - 1].due = now;
    s->pending[peer] = 0;
}

static void account(mb_schedule_t *s, uint32_t now)
{
    const mb_completion_t *r = &s->reply;
    const unsigned i = r->index;
    mb_status_t *d = &s->status[i];
    connection_state(s,i,r->phase,now);
    switch (r->event)
    {
        case MB_NONE: return;
        case MB_READ:
        case MB_EXCEPTION: complete(s,i,now); return;
        case MB_BUSY:
            release(s,i,now);
            return;
        case MB_TIMEOUT: increment(&d->timeouts); break;
        case MB_BAD_FRAME: increment(&d->malformed); break;
        case MB_NO_RESOURCE:
            /* A local shortage is no device failure. Unserved points age. */
            increment(&d->admissions);
            d->last_cause = MB_NO_RESOURCE;
            release(s,i,now);
            return;
        case MB_NETWORK_CHANGED:
            for (unsigned j=0;j<MB_PEERS;++j)
            {
                s->status[j].phase = MB_DOWN;
                s->pending[j] = 0;
                fail(s,j,s->members[j],r->event);
            }
            return;
        default: increment(&d->resets); break;
    }
    fail(s,i,s->members[i],r->event);
    s->pending[i] = 0;
}

static unsigned select_group(mb_schedule_t *s, unsigned i, uint32_t now)
{
    if (s->pending[i] || s->status[i].phase != MB_READY)
        return 0;
    for (unsigned j=0;j<s->count;++j)
    {
        unsigned k = (s->cursor[i]+j)%s->count;
        if (s->groups[k].endpoint == i && now - s->groups[k].due < 0x80000000u)
            return k+1;
    }
    return 0;
}

static void dispatch(mb_schedule_t *s, mb_transport_t *bus, uint32_t bank, uint32_t now)
{
    if (now - s->last_post < 5u)
        return;
    unsigned i = s->next;
    if (!s->members[i])
        i ^= 1u;
    const mb_device_t *e = &s->config.devices[i];
    mb_grant_t grant = {.bank=bank,.index=i,.endpoint={.port=e->port,.unit=e->unit}};
    memcpy(grant.endpoint.ip,e->ip,4);
    unsigned selected = select_group(s,i,now);
    mb_group_t *g = selected ? &s->groups[selected-1] : NULL;
    if (g)
    {
        grant.read = true;
        grant.request = (modbus_tcp_request_t){0,g->address,g->count,0,g->function};
    }
    s->last_post = now;
    s->next = i ^ 1u;
    if (!mb_transport_post(bus,&grant))
    {
        increment(&s->status[i].admissions);
        return;
    }
    if (g)
    {
        increment(&s->status[i].requests);
        s->pending[i] = selected;
        s->cursor[i] = selected % s->count;
        g->due = now + g->period - (now - g->due) % g->period;
    }
}

static void age_points(mb_schedule_t *s, uint32_t now)
{
    const uint32_t delta = now - s->previous;
    s->previous = now;
    if (now - s->first >= 2200u)
        s->initial_expired = true;
    for (unsigned i=0;i<MB_PEERS;++i)
        if (s->status[i].valid)
            s->status[i].age_ms = elapsed(s->status[i].age_ms,delta);
    for (unsigned k=0;k<MB_POINTS;++k)
    {
        unsigned bit = 1u << k;
        if (!(s->good & bit) || ((s->failed | s->stale) & bit))
            continue;
        s->age[k] = elapsed(s->age[k],delta);
        if (s->age[k] >= 2u*s->periods[k])
        {
            s->stale |= bit;
            s->notified_stale |= bit;
            increment(&s->status[s->config.points[k].endpoint].stale_transitions);
        }
    }
}

bool mb_pump(mb_schedule_t *s, mb_transport_t *bus, uint32_t revision, uint32_t now)
{
    if (!s->count)
        return false;
    if (!s->started)
    {
        s->started = true;
        s->first = s->previous = now;
        s->last_post = now - 5u;
        for (unsigned i=0;i<s->count;++i)
            s->groups[i].due = now;
    }
    age_points(s,now);
    if (mb_transport_take(bus,revision,&s->reply))
    {
        /* The core can receive after this pass sampled its clock. */
        if (s->reply.received - now < 0x80000000u)
            s->reply.received = now;
        account(s,now);
    }
    dispatch(s,bus,revision,now);
    return s->ready || s->notify || s->notified_stale;
}

bool mb_finish(mb_schedule_t *s)
{
    s->ready = 0;
    unsigned bad = s->failed | s->stale;
    if (s->initial_expired)
        bad |= s->enabled & ~s->good;
    for (unsigned i=0;i<MB_PEERS;++i)
        s->status[i].degraded = (s->members[i] & bad) != 0;
    return bad != 0;
}

static telemetry_driver_result_t lifecycle(telemetry_channel_t *c)
{
    return c && (!c->settings.enabled || c->driver_context) ?
        TELEMETRY_DRIVER_RESULT_OK : TELEMETRY_DRIVER_RESULT_INVALID_STATE;
}

static telemetry_driver_result_t consume(telemetry_channel_t *c, uint32_t now)
{
    mb_schedule_t *s = c->driver_context;
    unsigned k = c->metadata.source.source_index;
    if (!s || k >= MB_POINTS)
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    unsigned bit = 1u << k;
    if (!(s->ready & bit))
    {
        if (s->notify & bit)
        {
            s->notify &= ~bit;
            return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
        }
        if (!(s->notified_stale & bit))
            return TELEMETRY_DRIVER_RESULT_PENDING;
        s->notified_stale &= ~bit;
        return TELEMETRY_DRIVER_RESULT_STALE;
    }
    const mb_mapping_t *m = &s->config.points[k];
    const modbus_register_point_t point = {m->address,m->type,m->width,m->byte_order,m->word_order,
                                           c->settings.scale,c->settings.offset};
    s->ready &= ~bit;
    s->notified_stale &= ~bit;
    if (modbus_tcp_decode(&s->reply.codec,&point,&c->runtime.value.f64) != MODBUS_REGISTER_OK)
    {
        fail(s,m->endpoint,bit,MB_INVALID);
        s->notify &= ~bit;
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    }
    s->good |= bit;
    s->notify &= ~bit;
    s->failed &= ~bit;
    s->stale &= ~bit;
    c->runtime.last_update_ms = s->reply.received;
    mb_status_t *d = &s->status[m->endpoint];
    d->valid = true;
    d->age_ms = s->age[k] = now - s->reply.received;
    return TELEMETRY_DRIVER_RESULT_OK;
}

const telemetry_driver_vtbl_t modbus_tcp_channel_driver = {
    .start=lifecycle,.stop=lifecycle,.read=consume,.asynchronous=true
};
