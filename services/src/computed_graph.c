/* Pure, bounded compilation of a validated profile and its immutable table. */
#include "computed_graph.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct
{
    computed_graph_t graph;
    uint8_t compact[PLATFORM_CHANNEL_LIMIT];
    uint8_t slot[COMPUTED_OUTPUT_LIMIT];
    uint8_t source[COMPUTED_OUTPUT_LIMIT][2];
    uint8_t prerequisites[COMPUTED_OUTPUT_LIMIT];
    uint8_t route[COMPUTED_OUTPUT_LIMIT];
    uint8_t pending;
} compiler_t;

_Static_assert(sizeof(computed_record_t) == 88 && sizeof(computed_table_t) == 704, "definition budget");
_Static_assert(offsetof(computed_record_t, a) == 8 && offsetof(computed_record_t, input) == 24,
               "no implicit padding in an unused definition");
_Static_assert(sizeof(computed_route_t) <= 32 && sizeof(compiler_t) <= 256, "graph preparation budget");
_Static_assert(PLATFORM_CHANNEL_LIMIT <= 16 && COMPUTED_OUTPUT_LIMIT == 8, "leaf and dependency masks");

static config_validate_service_result_t reject(const computed_profile_t *request, unsigned slot,
                                                config_validate_service_result_t result,
                                                const char *reason, char *message, size_t size)
{
    if (message && size)
    {
        if (slot < PLATFORM_CHANNEL_LIMIT)
            snprintf(message, size, "slot %u (%.31s): %s", slot, request->profile->channels[slot].id, reason);
        else
            snprintf(message, size, "%s", reason);
    }
    return result;
}

static bool valid_operand(const char *id, bool required)
{
    const char *end = memchr(id, 0, CONFIG_SERVICE_CHANNEL_ID_MAX_LEN);
    if (!end || (id[0] != 0) != required)
        return false;
    for (; end < id + CONFIG_SERVICE_CHANNEL_ID_MAX_LEN; ++end)
        if (*end)
            return false;
    return true;
}

static const char *record_error(const computed_record_t *r)
{
    const computed_definition_t d = {r->a, r->b, r->op, r->arity, r->window};
    if (memcmp(r->reserved, (const uint8_t[5]){0}, sizeof(r->reserved)))
        return "nonzero reserved bytes";
    if (!computed_definition_valid(&d))
        return "invalid operation, arity, coefficients or window";
    if (!valid_operand(r->input[0], true) || !valid_operand(r->input[1], r->arity == 2))
        return "missing, extraneous or malformed operand ID";
    return NULL;
}

static bool valid_settings(const config_channel_definition_t *c)
{
    const telemetry_channel_settings_t *s = &c->settings;
    return c->has_minimum <= 1 && c->has_maximum <= 1 &&
           isfinite(c->minimum) && isfinite(c->maximum) &&
           (!c->has_minimum || !c->has_maximum || c->minimum <= c->maximum) &&
           isfinite(s->warning_threshold) && isfinite(s->critical_threshold) &&
           isfinite(s->low_threshold) && isfinite(s->low_low_threshold) &&
           s->warning_threshold <= s->critical_threshold && s->low_low_threshold <= s->low_threshold &&
           isfinite(s->alarm_hysteresis) && s->alarm_hysteresis >= 0;
}

static bool valid_text(const config_channel_definition_t *c)
{
    return c->id[0] && memchr(c->id, 0, sizeof(c->id)) &&
           c->name[0] && memchr(c->name, 0, sizeof(c->name)) &&
           memchr(c->unit, 0, sizeof(c->unit)) && memchr(c->description, 0, sizeof(c->description));
}

static config_validate_service_result_t collect(const computed_profile_t *request, compiler_t *work,
                                                 char *message, size_t size)
{
    unsigned count = 0, outputs = 0;
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
    {
        const config_channel_definition_t *c = &request->profile->channels[i];
        if (!c->in_use)
            continue;
        if (c->in_use != 1 || !valid_text(c))
            return reject(request, i, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "invalid channel text", message, size);
        work->compact[i] = count++;
        if (c->driver_id != COMPUTED_DRIVER_ID)
            continue;
        if (++outputs > COMPUTED_OUTPUT_LIMIT)
            return reject(request, i, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "too many outputs", message, size);
        if (c->value_type != TELEMETRY_CHANNEL_VALUE_DOUBLE)
            return reject(request, i, CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE, "expected Double", message, size);
        const char *error = driver_catalog_computed_error(c);
        if (!error && !valid_settings(c))
            error = "invalid range or alarm settings";
        if (error)
            return reject(request, i, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, error, message, size);
        const unsigned k = c->source_index;
        if (work->pending & (1u << k))
            return reject(request, i, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "duplicate definition", message, size);
        work->pending |= 1u << k;
        work->slot[k] = i;
    }
    if (!outputs)
        return reject(request, PLATFORM_CHANNEL_LIMIT, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL,
                      "no computed output", message, size);
    return CONFIG_VALIDATE_RESULT_OK;
}

static unsigned find_source(const device_profile_config_t *profile, const char *id)
{
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        if (profile->channels[i].in_use && !strcmp(profile->channels[i].id, id))
            return i;
    return PLATFORM_CHANNEL_LIMIT;
}

static config_validate_service_result_t resolve(const computed_profile_t *request, compiler_t *work,
                                                 unsigned k, char *message, size_t size)
{
    const unsigned slot = work->slot[k];
    const computed_record_t *r = &request->table->records[k];
    const char *error = record_error(r);
    if (error)
        return reject(request, slot, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, error, message, size);
    if (work->graph.reserved_samples + r->window > COMPUTED_WINDOW_BUDGET)
        return reject(request, slot, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "window budget exceeded", message, size);
    work->graph.reserved_samples += r->window;
    work->graph.references += r->arity;
    for (unsigned j = 0; j < r->arity; ++j)
    {
        const unsigned i = find_source(request->profile, r->input[j]);
        if (i == PLATFORM_CHANNEL_LIMIT || i == slot)
            return reject(request, slot, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL,
                          i == slot ? "self reference" : "missing source", message, size);
        const config_channel_definition_t *source = &request->profile->channels[i];
        if (!source->settings.enabled || !(source->flags & TELEMETRY_CHANNEL_FLAG_ENABLED))
            return reject(request, slot, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "disabled source", message, size);
        if (source->value_type > TELEMETRY_CHANNEL_VALUE_UINT64)
            return reject(request, slot, CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE, "non-numeric source", message, size);
        const uint32_t period = source->settings.sample_period_ms;
        if (!period || period >= (1u << 30))
            return reject(request, slot, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "invalid source period", message, size);
        work->source[k][j] = i;
        if (source->driver_id == COMPUTED_DRIVER_ID)
            work->prerequisites[k] |= 1u << source->source_index;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

/* Return the smallest ready ID, or the smallest unresolved ID on a cycle. */
static unsigned select_next(const device_profile_config_t *profile, const compiler_t *work)
{
    unsigned best = COMPUTED_OUTPUT_LIMIT;
    for (unsigned k = 0; k < COMPUTED_OUTPUT_LIMIT; ++k)
    {
        if (!(work->pending & (1u << k)))
            continue;
        if (best == COMPUTED_OUTPUT_LIMIT)
        {
            best = k;
            continue;
        }
        const bool ready = !work->prerequisites[k];
        const bool best_ready = !work->prerequisites[best];
        if (ready != best_ready ? ready :
            strcmp(profile->channels[work->slot[k]].id, profile->channels[work->slot[best]].id) < 0)
            best = k;
    }
    return best;
}

static void emit_route(const computed_profile_t *request, compiler_t *work, unsigned k)
{
    const computed_record_t *r = &request->table->records[k];
    const unsigned slot = work->slot[k];
    const device_profile_config_t *p = request->profile;
    computed_graph_t *graph = &work->graph;
    work->route[k] = graph->count;
    computed_route_t *route = &graph->routes[graph->count++];
    route->destination = work->compact[slot];
    route->definition = k;
    route->op = r->op;
    route->window = r->window;
    route->offset = graph->window_samples;
    graph->window_samples += r->window;
    route->period_ms = p->channels[slot].settings.sample_period_ms;
    route->depth = 1;
    uint32_t inputs[2] = {0};
    for (unsigned j = 0; j < r->arity; ++j)
    {
        const unsigned i = work->source[k][j];
        const config_channel_definition_t *c = &p->channels[i];
        route->input[j] = work->compact[i];
        if (c->driver_id == COMPUTED_DRIVER_ID)
        {
            const computed_route_t *parent = &graph->routes[work->route[c->source_index]];
            route->leaves |= parent->leaves;
            if (route->depth <= parent->depth)
                route->depth = parent->depth + 1;
            inputs[j] = parent->identity;
        }
        else
        {
            route->leaves |= 1u << route->input[j];
            inputs[j] = config_service_computed_identity(p, i, NULL, NULL);
        }
    }
    route->identity = config_service_computed_identity(p, slot, r, inputs);
}

config_validate_service_result_t computed_graph_compile(const computed_profile_t *request,
                                                         computed_graph_t *out, char *message, size_t size)
{
    static const computed_record_t empty = {0};
    compiler_t work = {0};
    config_validate_service_result_t result = collect(request, &work, message, size);
    if (result != CONFIG_VALIDATE_RESULT_OK)
        return result;
    for (unsigned k = 0; k < COMPUTED_OUTPUT_LIMIT; ++k)
    {
        if (!(work.pending & (1u << k)))
        {
            if (memcmp(&request->table->records[k], &empty, sizeof(empty)))
            {
                if (message && size)
                    snprintf(message, size, "definition %u: orphan or nonzero unused record", k);
                return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
            }
        }
    }
    /* Report operand failures in profile order even after table reindexing. */
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
    {
        const config_channel_definition_t *c = &request->profile->channels[i];
        if (!c->in_use || c->driver_id != COMPUTED_DRIVER_ID)
            continue;
        result = resolve(request, &work, c->source_index, message, size);
        if (result != CONFIG_VALIDATE_RESULT_OK)
            return result;
    }
    while (work.pending)
    {
        const unsigned k = select_next(request->profile, &work);
        const unsigned slot = work.slot[k];
        if (work.prerequisites[k])
            return reject(request, slot, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL,
                          "unresolved dependency cycle", message, size);
        if (request->profile->channels[slot].settings.enabled)
        {
            emit_route(request, &work, k);
            if (work.graph.window_samples > request->available_samples)
                return reject(request, slot, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT,
                              "candidate window pool exhausted", message, size);
        }
        work.pending &= ~(1u << k);
        for (unsigned i = 0; i < COMPUTED_OUTPUT_LIMIT; ++i)
            work.prerequisites[i] &= ~(1u << k);
    }
    *out = work.graph;
    return CONFIG_VALIDATE_RESULT_OK;
}
