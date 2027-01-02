#include "computed_runtime.h"
#include "psram_allocator.h"
#include <string.h>
#if defined(PICO_ON_DEVICE)
#include "pico/time.h"
#endif

uint64_t computed_now_us(void)
{
#if defined(PICO_ON_DEVICE)
    return time_us_64();
#else
    /* Host timelines use a virtual clock. Do not treat them as CPU evidence. */
    return 0;
#endif
}

_Static_assert(sizeof(computed_bank_t) <= 2456, "computed bank fixed payload");
_Static_assert(sizeof(computed_frame_t) == 40 && sizeof(computed_change_t) <= 64, "frame budget");
_Static_assert(SERVICE_QUALITY_BAD < SERVICE_QUALITY_UNCERTAIN &&
               SERVICE_QUALITY_UNCERTAIN < SERVICE_QUALITY_GOOD, "quality order");

bool computed_bank_create(const computed_profile_t *request, uint32_t revision, computed_bank_t **out)
{
    computed_graph_t graph;
    if (!out || config_validate_service_prepare_graph(request, &graph, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
    computed_bank_t *bank = NULL;
    if (graph.count)
    {
        bank = psram_calloc(1, sizeof(*bank) + sizeof(double) * graph.window_samples);
        if (!bank)
            return false;
        psram_allocator_stats_t stats;
        if (!psram_allocator_get_stats(&stats) || !stats.total_bytes ||
            stats.free_bytes < stats.total_bytes / 16 || stats.largest_free_block_bytes < stats.total_bytes / 32)
        {
            psram_free(bank);
            return false;
        }
        bank->graph = graph;
        bank->revision = revision;
        for (unsigned i = 0; i < graph.count; ++i)
        {
            const computed_record_t *r = &request->table->records[graph.routes[i].definition];
            bank->coefficients[i][0] = r->a;
            bank->coefficients[i][1] = r->b;
        }
    }
    *out = bank;
    return true;
}

void computed_bank_destroy(computed_bank_t *bank)
{
    if (bank)
        psram_free(bank);
}

static bool due(uint32_t now, uint32_t deadline)
{
    return now - deadline < 0x80000000u;
}

uint32_t computed_wait_ms(const computed_bank_t *bank, uint32_t now)
{
    uint32_t wait = UINT32_MAX;
    for (unsigned i = 0; i < bank->graph.count; ++i)
    {
        const computed_node_t *s = &bank->nodes[i];
        if (!s->scheduled || due(now, s->deadline))
            return 0;
        if (s->deadline - now < wait)
            wait = s->deadline - now;
        if (s->present && bank->frame[bank->graph.routes[i].destination].quality == SERVICE_QUALITY_GOOD &&
            due(now, s->expiry))
            return 0;
        if (s->present && !due(now, s->expiry) && s->expiry - now < wait)
            wait = s->expiry - now;
    }
    return wait;
}

static unsigned operands(uint8_t op)
{
    return op >= COMPUTED_SUM && op <= COMPUTED_MAX ? 2 : 1;
}

static void invalidate(computed_change_t *change, computed_frame_t *out, unsigned quality)
{
    computed_node_t *s = &change->state;
    s->kernel = (computed_state_t){0};
    change->error = quality == SERVICE_QUALITY_BAD && !s->failed;
    s->failed = quality == SERVICE_QUALITY_BAD;
    out->quality = s->present ? quality : SERVICE_QUALITY_BAD;
}

static unsigned inputs(computed_bank_t *bank, const computed_route_t *r, computed_node_t *s, uint32_t now)
{
    unsigned quality = SERVICE_QUALITY_GOOD;
    for (unsigned j = 0; j < operands(r->op); ++j)
    {
        const unsigned k = r->input[j];
        const computed_frame_t *f = &bank->frame[k];
        const unsigned bit = 1u << j;
        if (bank->lost & (1u << k))
        {
            s->kernel = (computed_state_t){0};
            s->expiry = now; /* The held result must not be reissued as Good. */
            s->recovery |= bit;
            bank->lost |= 1u << r->destination;
        }
        if (f->blocked)
            continue; /* Deferred upstream is neither consumed nor a fault. */
        if ((bank->fresh & (1u << k)) || f->count != s->consumed[j])
            s->dirty |= bit;
        if (!f->present || f->quality != SERVICE_QUALITY_GOOD)
        {
            s->recovery |= bit;
            s->dirty &= ~bit;
            s->consumed[j] = f->count;
            if (!f->present || f->quality < quality)
                quality = f->present ? f->quality : SERVICE_QUALITY_BAD;
        }
        else if (s->dirty & bit)
            s->recovery &= ~bit;
    }
    return quality;
}

static computed_result_t calculate(computed_bank_t *bank, unsigned i, uint32_t now, bool reset,
                                    computed_update_t *update)
{
    const computed_route_t *r = &bank->graph.routes[i];
    computed_change_t *change = &bank->changes[i];
    const computed_definition_t d = {bank->coefficients[i][0], bank->coefficients[i][1],
                                     r->op, operands(r->op), r->window};
    computed_sample_t sample = {.discontinuity = reset};
    computed_frame_t *out = &bank->frame[r->destination];
    uint64_t utc = UINT64_MAX;
    uint32_t expiry = now - 1;
    for (unsigned j = 0; j < d.arity; ++j)
    {
        const computed_frame_t *f = &bank->frame[r->input[j]];
        telemetry_channel_value_t v;
        memcpy(&v, &f->bits, sizeof(f->bits));
        if (computed_to_double(f->type, &v, j ? &sample.y : &sample.x) != COMPUTED_OK)
            return COMPUTED_INVALID_INPUT;
        if (!j || now - f->tick < now - sample.tick_ms)
            sample.tick_ms = f->tick;
        if (!j || (utc != UINT64_MAX && (f->utc == UINT64_MAX || f->utc < utc)))
            utc = f->utc;
        if (f->expiry - now < expiry - now)
            expiry = f->expiry;
    }
    computed_read_t read = {&d, &change->state.kernel, bank->ring + r->offset,
                            &sample, update, COMPUTED_INVALID_INPUT};
    telemetry_channel_t *scratch = &bank->observer.channel;
    scratch->driver_context = &read;
    (void)computed_driver.read(scratch, now);
    scratch->driver_context = NULL;
    const computed_result_t result = read.result;
    if (result == COMPUTED_OK)
    {
        out->tick = sample.tick_ms;
        out->utc = utc;
        out->expiry = change->state.expiry = expiry;
        memcpy(&out->bits, &update->value, sizeof(double));
        out->quality = SERVICE_QUALITY_GOOD;
        out->present = change->state.present = true;
        ++out->count;
        change->publish = true;
        bank->fresh |= 1u << r->destination;
    }
    return result;
}

static void consume(computed_bank_t *bank, unsigned i, uint32_t now, bool reset)
{
    const computed_route_t *r = &bank->graph.routes[i];
    computed_change_t *c = &bank->changes[i];
    computed_node_t *s = &c->state;
    computed_frame_t *out = &bank->frame[r->destination];
    computed_update_t update;
    for (unsigned j = 0; j < operands(r->op); ++j)
        s->consumed[j] = bank->frame[r->input[j]].count;
    s->dirty = 0;
    s->failed = false;
    const computed_result_t result = calculate(bank, i, now, reset, &update);
    if (result != COMPUTED_OK && result != COMPUTED_NEED_MORE)
    {
        invalidate(c, out, SERVICE_QUALITY_BAD);
        return;
    }
    s->kernel = update.next;
    if (result == COMPUTED_NEED_MORE)
        out->quality = SERVICE_QUALITY_BAD;
    if (r->window)
    {
        c->insert = true;
        c->index = update.insertion_index;
        c->insertion = update.insertion;
    }
}

static void evaluate_node(computed_bank_t *bank, unsigned i, uint32_t now, bool reset)
{
    const computed_route_t *r = &bank->graph.routes[i];
    computed_change_t *c = &bank->changes[i];
    *c = (computed_change_t){.state = bank->nodes[i]};
    computed_node_t *s = &c->state;
    computed_frame_t *out = &bank->frame[r->destination];
    out->present = s->present;
    out->expiry = s->expiry;
    for (unsigned j = 0; j < operands(r->op); ++j)
        out->blocked |= bank->frame[r->input[j]].blocked;
    const unsigned quality = inputs(bank, r, s, now);
    if (out->blocked)
    {
        out->quality = SERVICE_QUALITY_BAD;
        if (quality != SERVICE_QUALITY_GOOD)
        {
            /* Nothing is published now. Carry the loss to the next pass. */
            s->kernel = (computed_state_t){0};
            s->expiry = now;
            bank->lost |= 1u << r->destination;
        }
        if (reset)
        {
            /* The next pass no longer sees the discontinuity. Consume the
             * tuple here and re-anchor the deadline then. */
            s->scheduled = false;
            s->dirty = 0;
            for (unsigned j = 0; j < operands(r->op); ++j)
            {
                s->consumed[j] = bank->frame[r->input[j]].count;
                s->recovery |= 1u << j;
            }
        }
        return;
    }
    if (reset || !s->scheduled)
    {
        s->deadline = now;
        s->scheduled = true;
    }
    const bool ready = due(now, s->deadline);
    if (ready)
        s->deadline += (1 + (now - s->deadline) / r->period_ms) * r->period_ms;
    if (quality != SERVICE_QUALITY_GOOD)
        invalidate(c, out, quality);
    else if (!s->recovery && ready && s->dirty)
        consume(bank, i, now, reset);
    else if (s->present && due(now, s->expiry))
        out->quality = SERVICE_QUALITY_BAD;
}

void computed_evaluate_frame(computed_bank_t *bank, uint32_t now)
{
    const bool reset = bank->started && now - bank->last >= 0x80000000u;
    const uint64_t start_us = computed_now_us();
    for (unsigned i = 0; i < bank->graph.count; ++i)
    {
        evaluate_node(bank, i, now, reset);
        if (computed_now_us() - start_us > 300)
        {
            bank->overrun = true;
            break;
        }
    }
}
