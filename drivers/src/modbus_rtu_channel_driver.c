/* Single bus, serialized by the acquisition/activation owner. No task,
 * allocation, driver lease or registry pointer in the scheduler. */
#include "drivers/modbus_rtu_channel_driver.h"
#include "services/platform_limits.h"
#include <math.h>
#include <string.h>

_Static_assert(sizeof(modbus_rtu_schedule_t) <= 512u, "RTU schedule budget");
_Static_assert(sizeof(modbus_rtu_config_t) == 72u, "RTU mapping layout");

/* A cancelled request can still elicit a reply after the UART is reopened.
 * The board monotonic clock spans both activation banks. */
static uint64_t safe_after_us;

bool modbus_rtu_valid_bus(const modbus_rtu_config_t *config)
{
    return config && !config->reserved[0] && !config->reserved[1] &&
           (config->baud == 9600 || config->baud == 19200 || config->baud == 38400 ||
            config->baud == 57600 || config->baud == 115200) &&
           config->parity <= 2 && config->stops == (config->parity ? 1 : 2);
}

static bool valid_mapping(const modbus_rtu_mapping_t *p)
{
    return p && p->slave && p->slave <= 247 && (p->function == 3 || p->function == 4) &&
           p->type <= RTU_F32 && p->width == (p->type <= RTU_I16 ? 1 : 2) &&
           (uint32_t)p->address + p->width <= 65536u && p->word_order < p->width &&
           p->byte_order <= 1;
}

static bool valid_settings(const telemetry_channel_settings_t *v)
{
    return v && isfinite(v->scale) && v->scale != 0 && isfinite(v->offset) &&
           v->sample_period_ms >= 2000 && v->sample_period_ms <= 60000 && v->sample_period_ms % 10 == 0;
}

bool modbus_rtu_valid_point(const modbus_rtu_mapping_t *p, const telemetry_channel_settings_t *v,
                            unsigned kind, unsigned value_type, uint32_t flags, unsigned source_flags)
{
    return valid_mapping(p) && valid_settings(v) &&
           v->enabled == ((flags & TELEMETRY_CHANNEL_FLAG_ENABLED) != 0) &&
           kind == TELEMETRY_CHANNEL_KIND_ANALOG &&
           value_type == TELEMETRY_CHANNEL_VALUE_DOUBLE &&
           !(flags & ~(TELEMETRY_CHANNEL_FLAG_ENABLED | TELEMETRY_CHANNEL_FLAG_HISTORIZED |
                                   TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED)) &&
           !source_flags;
}

static bool precedes(const modbus_rtu_mapping_t *a, uint16_t period_a,
                     const modbus_rtu_mapping_t *b, uint16_t period_b)
{
    if (a->slave != b->slave) return a->slave < b->slave;
    if (a->function != b->function) return a->function < b->function;
    if (period_a != period_b) return period_a < period_b;
    return a->address < b->address;
}

static void build_groups(modbus_rtu_schedule_t *s, const uint16_t *periods,
                         const uint8_t *order, unsigned used)
{
    const modbus_rtu_config_t *config = &s->config;
    for (unsigned i = 0; i < used; ++i)
    {
        const uint8_t k = order[i];
        const modbus_rtu_mapping_t *p = &config->points[k];
        modbus_rtu_group_t *g = s->count ? &s->groups[s->count-1] : NULL;
        if (!g || g->request.slave != p->slave || g->request.function != p->function ||
            g->period_ms != periods[k] || (uint32_t)g->request.address + g->request.count != p->address ||
            g->request.count + p->width > MODBUS_RTU_MAX_REGISTERS)
        {
            if (!g || g->request.slave != p->slave)
                s->peers[s->peer_count++] = (modbus_rtu_peer_t){.slave = p->slave, .first = s->count};
            g = &s->groups[s->count++];
            g->request = (modbus_rtu_request_t){p->slave, p->function, p->address, 0};
            g->period_ms = periods[k];
            g->peer = s->peer_count - 1u;
        }
        g->request.count += p->width;
        g->members |= 1u << k;
    }
}

static void insert_point(const modbus_rtu_config_t *config, const uint16_t *periods,
                         uint8_t *order, unsigned pos, uint8_t k)
{
    while (pos && precedes(&config->points[k], periods[k],
                           &config->points[order[pos-1]], periods[order[pos-1]]))
    {
        order[pos] = order[pos-1];
        --pos;
    }
    order[pos] = k;
}

bool modbus_rtu_prepare(modbus_rtu_schedule_t *s, const modbus_rtu_config_t *config,
                        channel_config_t *channels, size_t count)
{
    uint16_t periods[MODBUS_RTU_POINTS] = {0};
    uint8_t order[MODBUS_RTU_POINTS], used = 0, seen = 0;
    if (!s || !channels || count > PLATFORM_CHANNEL_LIMIT || !modbus_rtu_valid_bus(config))
        return false;

    memset(s, 0, sizeof(*s));
    s->config = *config;
    for (size_t i = 0; i < count; ++i)
    {
        channel_config_t *c = &channels[i];
        if (c->driver != &modbus_rtu_channel_driver)
            continue;
        const uint8_t k = c->metadata.source.source_index;
        if (k >= MODBUS_RTU_POINTS || (seen & (1u << k)) || !modbus_rtu_valid_point(
                &config->points[k], &c->settings, c->metadata.kind, c->metadata.value_type,
                c->metadata.flags, c->metadata.source.source_flags))
            return false;
        seen |= 1u << k;
        c->driver_context = NULL;
        if (!c->settings.enabled)
            continue;
        c->driver_context = s;
        periods[k] = (uint16_t)c->settings.sample_period_ms;
        insert_point(config, periods, order, used++, k);
    }
    const modbus_rtu_mapping_t empty = {0};
    for (unsigned i = 0; i < MODBUS_RTU_POINTS; ++i)
        if (!(seen & (1u << i)) && memcmp(&config->points[i], &empty, sizeof(empty)))
            return false;

    build_groups(s, periods, order, used);
    return true;
}

static telemetry_driver_result_t open_bus(modbus_rtu_schedule_t *s)
{
    uart_bus_t bus = {0};
    if (!modbus_rtu_port_open(&bus, s->config.baud, s->config.parity, s->config.stops))
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    if (!modbus_rtu_init(&s->master, &bus, s->config.baud))
    {
        modbus_rtu_port_close(&bus);
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    }
    s->master.retry_us = safe_after_us;
    s->opened = true;
    return TELEMETRY_DRIVER_RESULT_OK;
}

static telemetry_driver_result_t start(telemetry_channel_t *channel)
{
    modbus_rtu_schedule_t *s = channel ? channel->driver_context : NULL;
    if (!s || !s->count)
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    if (s->opened)
        return TELEMETRY_DRIVER_RESULT_OK;
    s->reopening = false;
    return open_bus(s);
}

void modbus_rtu_stop(modbus_rtu_schedule_t *s)
{
    if (!s)
        return;
    s->reopening = false;
    if (!s->opened)
        return;
    if (s->outstanding)
    {
        uart_bus_abort(&s->master.bus);
        safe_after_us = s->master.bus.vtbl->now_us(s->master.bus.context) + 155000u;
    }
    else if (s->master.retry_us > safe_after_us)
        safe_after_us = s->master.retry_us;
    modbus_rtu_port_close(&s->master.bus);
    s->opened = false;
    s->outstanding = false;
    s->ready = 0;
}

static telemetry_driver_result_t stop(telemetry_channel_t *channel)
{
    if (channel)
        modbus_rtu_stop(channel->driver_context);
    return TELEMETRY_DRIVER_RESULT_OK;
}

static telemetry_driver_result_t consume(telemetry_channel_t *channel, uint32_t now_ms)
{
    modbus_rtu_schedule_t *s = channel ? channel->driver_context : NULL;
    if (!s || (!s->opened && !s->reopening))
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    const unsigned k = channel->metadata.source.source_index;
    if (k >= MODBUS_RTU_POINTS || !s->diagnostics)
        return TELEMETRY_DRIVER_RESULT_PENDING;
    modbus_rtu_diagnostics_t *d = s->diagnostics;
    const uint8_t bit = 1u << k;
    if (!(s->ready & bit))
    {
        /* A busy lease can delay a quality downgrade. Never replay a
         * successful sample with a later completion timestamp. */
        if (d->notify_failure & bit)
        {
            d->notify_failure &= ~bit;
            return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
        }
        if (!(d->notify_stale & bit))
            return TELEMETRY_DRIVER_RESULT_PENDING;
        d->notify_stale &= ~bit;
        return channel->runtime.quality == SERVICE_QUALITY_GOOD ?
               TELEMETRY_DRIVER_RESULT_STALE : TELEMETRY_DRIVER_RESULT_PENDING;
    }
    s->ready &= ~bit;
    d->notify_failure &= ~bit;
    d->notify_stale &= ~bit;
    if (s->master.result == RTU_TIMEOUT)
        return TELEMETRY_DRIVER_RESULT_TIMEOUT;
    const modbus_rtu_mapping_t *p = &s->config.points[k];
    const modbus_rtu_point_t point = {p->address, p->type, p->width, p->byte_order, p->word_order,
                                      channel->settings.scale, channel->settings.offset};
    const modbus_rtu_result_t result = modbus_rtu_decode(&s->master, &point, &channel->runtime.value.f64);
    if (result != RTU_OK)
    {
        if (s->master.result == RTU_OK)
        {
            d->status[s->groups[s->active].peer].last_failure = result;
            d->failed |= bit;
            d->stale &= ~bit;
        }
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    }
    d->good |= bit;
    d->failed &= ~bit;
    d->stale &= ~bit;
    channel->runtime.last_update_ms = now_ms - s->sample_age_ms;
    d->last_good_ms[k] = channel->runtime.last_update_ms;
    modbus_rtu_status_t *status = &d->status[s->groups[s->active].peer];
    status->has_good = true;
    status->age_ms = s->sample_age_ms;
    return TELEMETRY_DRIVER_RESULT_OK;
}

const telemetry_driver_vtbl_t modbus_rtu_channel_driver = {
    .start = start, .stop = stop, .read = consume, .asynchronous = true,
};

static bool due(uint32_t now, uint32_t deadline)
{
    return now - deadline < 0x80000000u;
}

static void increment(uint32_t *counter)
{
    if (*counter != UINT32_MAX)
        ++*counter;
}

static void complete(modbus_rtu_schedule_t *s, uint32_t now, modbus_rtu_result_t result)
{
    modbus_rtu_group_t *g = &s->groups[s->active];
    modbus_rtu_peer_t *peer = &s->peers[g->peer];
    s->outstanding = false;
    s->ready = g->members;
    modbus_rtu_diagnostics_t *d = s->diagnostics;
    modbus_rtu_status_t *status = &d->status[g->peer];
    if (result == RTU_OK)
    {
        increment(&status->replies);
        const uart_bus_t *bus = &s->master.bus;
        const uint64_t age = (bus->vtbl->now_us(bus->context) - s->master.reply_us) / 1000u;
        /* A valid wire response can already be stale when the owner resumes. */
        if (age >= 2u * g->period_ms)
            s->ready = 0;
        else
            s->sample_age_ms = (uint32_t)age;
    }
    else
    {
        d->failed |= g->members;
        d->notify_failure |= g->members;
        d->stale &= ~g->members;
        d->notify_stale &= ~g->members;
        status->last_failure = result;
        switch (result)
        {
        case RTU_TIMEOUT: increment(&status->timeouts); break;
        case RTU_CRC: increment(&status->crc_errors); break;
        case RTU_EXCEPTION:
            status->last_exception = s->master.exception_code;
            increment(&status->exceptions);
            break;
        default: increment(&status->transport_errors); break;
        }
    }
    /* Coalesce missed periods without moving the original phase. */
    g->due_ms = now + g->period_ms - (now - g->due_ms) % g->period_ms;
    if (result == RTU_OK || result == RTU_EXCEPTION)
        peer->failures = 0;
    else
    {
        if (peer->failures < 4)
            ++peer->failures;
        peer->resume_ms = now + (1000u << peer->failures);
        /* Groups of a peer are adjacent. Rotate the first recovery probe. */
        const unsigned next = s->active + 1u;
        peer->probe = next < s->count && s->groups[next].peer == g->peer ? next : peer->first;
    }
}

static void age_points(modbus_rtu_schedule_t *s, uint32_t now_ms)
{
    modbus_rtu_diagnostics_t *d = s->diagnostics;
    const uint32_t elapsed = now_ms - d->previous_ms;
    d->previous_ms = now_ms;
    for (unsigned i = 0; i < s->peer_count; ++i)
    {
        modbus_rtu_status_t *status = &d->status[i];
        if (status->has_good)
            status->age_ms += elapsed > UINT32_MAX - status->age_ms ? UINT32_MAX - status->age_ms : elapsed;
    }
    if (!d->first_deadline && now_ms - d->first_ms >= 1610u)
        d->first_deadline = true;
    for (unsigned i = 0; i < s->count; ++i)
    {
        const modbus_rtu_group_t *g = &s->groups[i];
        uint8_t check = g->members & d->good & ~(d->failed | d->stale);
        for (unsigned k = 0; check; ++k, check >>= 1)
        {
            if ((check & 1u) && now_ms - d->last_good_ms[k] >= 2u * g->period_ms)
            {
                d->stale |= 1u << k;
                d->notify_stale |= 1u << k;
            }
        }
    }
    if (!s->started)
    {
        for (unsigned i = 0; i < s->count; ++i)
            s->groups[i].due_ms = now_ms;
        s->started = true;
    }
}

static void dispatch(modbus_rtu_schedule_t *s, uint32_t now_ms)
{
    for (unsigned n = 0; n < s->count; ++n)
    {
        const unsigned i = (s->cursor + n) % s->count;
        modbus_rtu_group_t *g = &s->groups[i];
        const modbus_rtu_peer_t *peer = &s->peers[g->peer];
        if (!due(now_ms, g->due_ms))
            continue;
        if (peer->failures && (!due(now_ms, peer->resume_ms) ||
            (i != peer->probe && due(now_ms, s->groups[peer->probe].due_ms))))
            continue;
        if (modbus_rtu_begin(&s->master, &g->request) != RTU_PENDING)
            return;
        increment(&s->diagnostics->status[g->peer].requests);
        s->active = i;
        s->cursor = (i + 1u) % s->count;
        s->outstanding = true;
        break;
    }
}

/* TX_FAILED is latched by the board until close. Keep the diagnostics
 * and the peer schedules alive even when reopening the port fails. */
static bool recover_port(modbus_rtu_schedule_t *s, uint32_t now)
{
    if (!s->reopening)
        return true;
    if (!due(now, s->reopen_ms))
        return false;
    if (open_bus(s) != TELEMETRY_DRIVER_RESULT_OK)
    {
        s->reopen_ms = now + 2000u;
        return false;
    }
    s->reopening = false;
    return true;
}

uint8_t modbus_rtu_pump(modbus_rtu_schedule_t *s, uint32_t now_ms)
{
    if (!s || (!s->opened && !s->reopening) || !s->diagnostics)
        return 0;
    modbus_rtu_diagnostics_t *d = s->diagnostics;
    age_points(s, now_ms);
    if (!recover_port(s, now_ms))
        return d->notify_stale | d->notify_failure;
    if (!s->outstanding)
        dispatch(s, now_ms);
    if (s->outstanding)
    {
        const modbus_rtu_result_t result = modbus_rtu_poll(&s->master);
        if (result != RTU_PENDING)
            complete(s, now_ms, result);
        uint64_t done;
        if (result == RTU_TRANSPORT_ERROR && uart_bus_status(&s->master.bus, &done) == UART_BUS_TX_FAILED)
        {
            modbus_rtu_stop(s);
            s->reopening = true;
            s->reopen_ms = now_ms + 2000u;
        }
    }
    return s->ready | d->notify_stale | d->notify_failure;
}

/* Aggregate only after all members have been decoded. A good sibling
 * cannot clear a fault and a grouped reply produces at most one recovery. */
bool modbus_rtu_finish_tick(modbus_rtu_schedule_t *s, uint32_t now_ms)
{
    const modbus_rtu_diagnostics_t *d = s->diagnostics;
    bool degraded = false;
    unsigned group = 0;
    for (unsigned i = 0; i < s->peer_count; ++i)
    {
        const modbus_rtu_peer_t *peer = &s->peers[i];
        modbus_rtu_status_t *status = &s->diagnostics->status[i];
        uint8_t members = 0;
        while (group < s->count && s->groups[group].peer == i)
            members |= s->groups[group++].members;
        const bool stale = (members & d->stale) != 0;
        const bool fault = (members & (d->failed | d->stale)) ||
                           (d->first_deadline && (members & ~d->good));
        if (stale && !status->stale)
            increment(&status->stale_transitions);
        if (!fault && status->degraded && (members & ~d->good) == 0)
            increment(&status->recoveries);
        status->stale = stale;
        status->degraded = fault;
        status->backoff_ms = peer->failures && !due(now_ms, peer->resume_ms) ? peer->resume_ms - now_ms : 0;
        degraded |= fault;
    }
    return degraded;
}
