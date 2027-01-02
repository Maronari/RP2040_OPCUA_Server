/* Numeric contract in docs/releases/v0.7.2-t0-design.md, section 2. */
#include "drivers/computed_channel.h"

#include <float.h>
#include <math.h>

#if defined(__FAST_MATH__) || __FINITE_MATH_ONLY__ > 0
#error "Computed channels require finite checks and strict floating-point arithmetic"
#endif

_Static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && DBL_MANT_DIG == 53 &&
               DBL_MAX_EXP == 1024 && sizeof(double) == 8, "binary32 and binary64 required");
_Static_assert(sizeof(computed_state_t) <= 16 && sizeof(computed_update_t) <= 64,
               "computed channel state budget");

static bool coefficient_valid(double value, bool linear)
{
    if (value == 0)
        return !signbit(value);
    return linear && isfinite(value);
}

bool computed_definition_valid(const computed_definition_t *d)
{
    if (!d || d->op < COMPUTED_LINEAR || d->op > COMPUTED_RATE)
        return false;
    const bool binary = d->op >= COMPUTED_SUM && d->op <= COMPUTED_MAX;
    if (d->arity != (binary ? 2 : 1))
        return false;
    if (d->op == COMPUTED_MOVING_AVERAGE || d->op == COMPUTED_RMS)
    {
        if (d->window < COMPUTED_WINDOW_MIN || d->window > COMPUTED_WINDOW_MAX)
            return false;
    }
    else if (d->window != 0)
        return false;
    const bool linear = d->op == COMPUTED_LINEAR;
    return coefficient_valid(d->a, linear) && coefficient_valid(d->b, linear);
}

computed_result_t computed_to_double(telemetry_channel_value_type_t type,
                                     const telemetry_channel_value_t *input, double *value)
{
    if (!input || !value)
        return COMPUTED_INVALID_INPUT;
    const int64_t limit = INT64_C(1) << 53;
    double v;
    switch (type)
    {
        case TELEMETRY_CHANNEL_VALUE_FLOAT: v = input->f32; break;
        case TELEMETRY_CHANNEL_VALUE_DOUBLE: v = input->f64; break;
        case TELEMETRY_CHANNEL_VALUE_INT32: v = input->i32; break;
        case TELEMETRY_CHANNEL_VALUE_UINT32: v = input->u32; break;
        case TELEMETRY_CHANNEL_VALUE_INT64:
            if (input->i64 < -limit || input->i64 > limit)
                return COMPUTED_RANGE_ERROR;
            v = (double)input->i64;
            break;
        case TELEMETRY_CHANNEL_VALUE_UINT64:
            if (input->u64 > (uint64_t)limit)
                return COMPUTED_RANGE_ERROR;
            v = (double)input->u64;
            break;
        default: return COMPUTED_INVALID_INPUT;
    }
    if (!isfinite(v))
        return COMPUTED_RANGE_ERROR;
    *value = v;
    return COMPUTED_OK;
}

static computed_result_t finish(double value, computed_update_t *update)
{
    if (!isfinite(value))
        return COMPUTED_RANGE_ERROR;
    update->value = value == 0 ? 0.0 : value;
    return COMPUTED_OK;
}

static computed_result_t point_value(const computed_definition_t *d, double x, double y,
                                     computed_update_t *update)
{
    switch (d->op)
    {
        case COMPUTED_LINEAR:
        {
            const double product = d->a * x;
            if (!isfinite(product))
                return COMPUTED_RANGE_ERROR;
            return finish(product + d->b, update);
        }
        case COMPUTED_SUM: return finish(x + y, update);
        case COMPUTED_DIFFERENCE: return finish(x - y, update);
        case COMPUTED_RATIO: return y == 0 ? COMPUTED_RANGE_ERROR : finish(x / y, update);
        case COMPUTED_MIN: return finish(x <= y ? x : y, update);
        case COMPUTED_MAX: return finish(x >= y ? x : y, update);
        default: return COMPUTED_INVALID_DEFINITION;
    }
}

static computed_result_t change_value(bool rate, const computed_state_t *state,
                                      const computed_sample_t *sample, computed_update_t *update)
{
    if (state->fill > 1 || state->cursor)
        return COMPUTED_INVALID_INPUT;
    if (rate && sample->discontinuity)
        return COMPUTED_INVALID_INTERVAL;
    computed_result_t result = COMPUTED_NEED_MORE;
    if (state->fill && !sample->discontinuity)
    {
        const uint32_t elapsed = sample->tick_ms - state->previous_ms;
        if (rate && (!elapsed || elapsed >= UINT32_C(0x80000000)))
            return COMPUTED_INVALID_INTERVAL;
        const double delta = sample->x - state->previous;
        if (!isfinite(delta))
            return COMPUTED_RANGE_ERROR;
        result = finish(rate ? delta / (elapsed / 1000.0) : delta, update);
        if (result != COMPUTED_OK)
            return result;
    }
    update->next.previous = sample->x;
    update->next.previous_ms = sample->tick_ms;
    update->next.fill = 1;
    return result;
}

/* Rescale the accumulated terms when a new maximum arrives. Neither
 * summation nor squaring ever operates on unscaled engineering values. */
static computed_result_t scan_window(bool rms, const double *ring, uint8_t n,
                                     computed_update_t *update)
{
    double scale = 0, sum = 0;
    uint8_t index = update->next.cursor;
    for (unsigned i = 0; i < n; ++i)
    {
        const double v = index == update->insertion_index ? update->insertion : ring[index];
        index = index + 1 == n ? 0 : index + 1;
        if (!isfinite(v))
            return COMPUTED_RANGE_ERROR;
        const double magnitude = fabs(v);
        if (magnitude > scale)
        {
            const double ratio = scale / magnitude;
            sum *= rms ? ratio * ratio : ratio;
            scale = magnitude;
        }
        if (magnitude != 0)
        {
            const double term = v / scale;
            sum += rms ? term * term : term;
        }
    }
    double mean = sum / n;
    if (mean > 1)
        mean = 1;
    if (rms)
        return finish(scale * sqrt(mean < 0 ? 0 : mean), update);
    return finish(scale * (mean < -1 ? -1 : mean), update);
}

static computed_result_t window_value(const computed_definition_t *d, const computed_state_t *state,
                                      const double *ring, size_t capacity,
                                      const computed_sample_t *sample, computed_update_t *update)
{
    const uint8_t n = d->window;
    if (!ring || capacity < n || state->fill > n || state->cursor >= n ||
        (state->fill < n && state->cursor != state->fill))
        return COMPUTED_INVALID_INPUT;
    const uint8_t fill = sample->discontinuity ? 0 : state->fill;
    const uint8_t cursor = sample->discontinuity ? 0 : state->cursor;
    update->insertion = sample->x;
    update->insertion_index = cursor;
    update->next.cursor = cursor + 1 == n ? 0 : cursor + 1;
    update->next.fill = fill < n ? fill + 1 : n;
    if (update->next.fill < n)
        return COMPUTED_NEED_MORE;
    computed_result_t result = scan_window(d->op == COMPUTED_RMS, ring, n, update);
    if (result != COMPUTED_OK)
        *update = (computed_update_t){0};
    return result;
}

computed_result_t computed_evaluate(const computed_definition_t *d, const computed_state_t *state,
                                    const double *ring, size_t capacity,
                                    const computed_sample_t *sample, computed_update_t *update)
{
    if (!update)
        return COMPUTED_INVALID_INPUT;
    *update = (computed_update_t){0};
    if (!computed_definition_valid(d))
        return COMPUTED_INVALID_DEFINITION;
    if (!state || !sample)
        return COMPUTED_INVALID_INPUT;
    if (!isfinite(sample->x) || (d->arity == 2 && !isfinite(sample->y)))
        return COMPUTED_RANGE_ERROR;
    if (d->window)
        return window_value(d, state, ring, capacity, sample, update);
    if (d->op == COMPUTED_DELTA || d->op == COMPUTED_RATE)
        return change_value(d->op == COMPUTED_RATE, state, sample, update);
    return point_value(d, sample->x, d->arity == 2 ? sample->y : 0, update);
}
