/* Host tests. The Python runner supplies independent decimal vectors. */
#include "drivers/computed_channel.h"

#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>

typedef struct
{
    computed_state_t state;
    double ring[COMPUTED_WINDOW_MAX];
} fixture_t;

static computed_result_t step(fixture_t *f, computed_definition_t d, computed_sample_t sample,
                              double *output)
{
    computed_update_t update;
    computed_result_t result = computed_evaluate(&d, &f->state, f->ring, d.window, &sample, &update);
    if (result == COMPUTED_OK)
    {
        assert(isfinite(update.value));
        assert(update.value != 0 || !signbit(update.value));
        *output = update.value;
    }
    if (result != COMPUTED_OK && result != COMPUTED_NEED_MORE)
    {
        assert(!update.next.fill && !update.next.cursor && !update.next.previous_ms);
        assert(update.next.previous == 0);
    }
    else if (d.window)
    {
        assert(update.insertion_index < d.window);
        f->ring[update.insertion_index] = update.insertion;
    }
    f->state = update.next;
    return result;
}

static void conversions(void)
{
    double v = -1;
    telemetry_channel_value_t input = {.f32 = FLT_TRUE_MIN};
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_FLOAT, &input, &v) == COMPUTED_OK);
    assert(v == (double)FLT_TRUE_MIN);
    input.i32 = INT32_MIN;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_INT32, &input, &v) == COMPUTED_OK && v == INT32_MIN);
    input.u32 = UINT32_MAX;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_UINT32, &input, &v) == COMPUTED_OK && v == UINT32_MAX);
    input.f64 = DBL_MAX;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_DOUBLE, &input, &v) == COMPUTED_OK && v == DBL_MAX);
    input.f64 = NAN;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_DOUBLE, &input, &v) == COMPUTED_RANGE_ERROR);
    input.f32 = -INFINITY;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_FLOAT, &input, &v) == COMPUTED_RANGE_ERROR);
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_BOOLEAN, &input, &v) == COMPUTED_INVALID_INPUT);
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_STRING, &input, &v) == COMPUTED_INVALID_INPUT);
    assert(computed_to_double(99, &input, &v) == COMPUTED_INVALID_INPUT);
    assert(computed_to_double(0, NULL, &v) == COMPUTED_INVALID_INPUT);
    assert(computed_to_double(0, &input, NULL) == COMPUTED_INVALID_INPUT);
    assert(v == DBL_MAX);
}

static void integer_limits(void)
{
    const int64_t k = INT64_C(1) << 53;
    const int64_t bad[] = {-k - 1, k + 1, k + 2, INT64_MIN, INT64_MAX};
    telemetry_channel_value_t input;
    double v;
    for (int sign = -1; sign <= 1; sign += 2)
    {
        input.i64 = sign * k;
        assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_INT64, &input, &v) == COMPUTED_OK);
        assert(v == sign * 0x1p53);
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i)
    {
        input.i64 = bad[i];
        assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_INT64, &input, &v) == COMPUTED_RANGE_ERROR);
    }
    input.u64 = k;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_UINT64, &input, &v) == COMPUTED_OK && v == 0x1p53);
    ++input.u64;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_UINT64, &input, &v) == COMPUTED_RANGE_ERROR);
    input.u64 = UINT64_MAX;
    assert(computed_to_double(TELEMETRY_CHANNEL_VALUE_UINT64, &input, &v) == COMPUTED_RANGE_ERROR);
    assert(v == 0x1p53);
}

static void definitions(void)
{
    const computed_definition_t bad[] = {
        {0, 0, 0, 1, 0}, {0, 0, 11, 1, 0}, {0, 0, 255, 1, 0},
        {0, 0, 1, 0, 0}, {0, 0, 2, 1, 0}, {0, 0, 6, 3, 0}, {0, 0, 10, 2, 0},
        {0, 0, 7, 1, 1}, {0, 0, 8, 1, 33}, {0, 0, 9, 1, 2},
        {NAN, 1, 1, 1, 0}, {1, INFINITY, 1, 1, 0}, {-0.0, 0, 1, 1, 0},
        {1, 0, 3, 2, 0}, {0, -0.0, 8, 1, 2}, {0, 1, 9, 1, 0}
    };
    fixture_t f = {0};
    double v = 13;
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i)
        assert(step(&f, bad[i], (computed_sample_t){0}, &v) == COMPUTED_INVALID_DEFINITION);
    assert(!computed_definition_valid(NULL));
    assert(v == 13);
}

static void invalid_storage(void)
{
    computed_definition_t d = {.op = COMPUTED_RMS, .arity = 1, .window = 2};
    computed_state_t s = {0};
    computed_update_t u;
    computed_sample_t sample = {.x = 2};
    double ring[2] = {NAN, NAN};
    assert(computed_evaluate(NULL, &s, ring, 2, &sample, &u) == COMPUTED_INVALID_DEFINITION);
    assert(computed_evaluate(&d, NULL, ring, 2, &sample, &u) == COMPUTED_INVALID_INPUT);
    assert(computed_evaluate(&d, &s, ring, 2, NULL, &u) == COMPUTED_INVALID_INPUT);
    assert(computed_evaluate(&d, &s, ring, 2, &sample, NULL) == COMPUTED_INVALID_INPUT);
    assert(computed_evaluate(&d, &s, NULL, 2, &sample, &u) == COMPUTED_INVALID_INPUT);
    assert(computed_evaluate(&d, &s, ring, 1, &sample, &u) == COMPUTED_INVALID_INPUT);
    s.fill = 3;
    assert(computed_evaluate(&d, &s, ring, 2, &sample, &u) == COMPUTED_INVALID_INPUT);
    s.fill = 1;
    assert(computed_evaluate(&d, &s, ring, 2, &sample, &u) == COMPUTED_INVALID_INPUT);
    s.cursor = 2;
    assert(computed_evaluate(&d, &s, ring, 2, &sample, &u) == COMPUTED_INVALID_INPUT);
    s.cursor = 1;
    assert(computed_evaluate(&d, &s, ring, 2, &sample, &u) == COMPUTED_RANGE_ERROR);
    assert(!u.next.fill);
}

static void abort_and_reset(void)
{
    const computed_definition_t d = {.op = COMPUTED_MOVING_AVERAGE, .arity = 1, .window = 2};
    fixture_t f = {0};
    double v = 17;
    assert(step(&f, d, (computed_sample_t){.x = 2}, &v) == COMPUTED_NEED_MORE && v == 17);
    assert(step(&f, d, (computed_sample_t){.x = 4}, &v) == COMPUTED_OK && v == 3);
    computed_update_t discarded;
    computed_sample_t input = {.x = 100};
    assert(computed_evaluate(&d, &f.state, f.ring, 2, &input, &discarded) == COMPUTED_OK);
    assert(f.state.cursor == 0 && f.ring[0] == 2 && f.ring[1] == 4);
    assert(step(&f, d, (computed_sample_t){.x = 6}, &v) == COMPUTED_OK && v == 5);
    assert(step(&f, d, (computed_sample_t){.x = 8, .discontinuity = true}, &v) == COMPUTED_NEED_MORE);
    assert(step(&f, d, (computed_sample_t){.x = 10}, &v) == COMPUTED_OK && v == 9);
    assert(step(&f, d, (computed_sample_t){.x = NAN}, &v) == COMPUTED_RANGE_ERROR && v == 9);
    assert(step(&f, d, (computed_sample_t){.x = 1}, &v) == COMPUTED_NEED_MORE);
    assert(step(&f, d, (computed_sample_t){.x = 3}, &v) == COMPUTED_OK && v == 2);
}

static void delta_reset(void)
{
    const computed_definition_t d = {.op = COMPUTED_DELTA, .arity = 1};
    fixture_t f = {0};
    double v = 13;
    assert(step(&f, d, (computed_sample_t){.x = 2}, &v) == COMPUTED_NEED_MORE);
    assert(step(&f, d, (computed_sample_t){.x = 4, .discontinuity = true}, &v) == COMPUTED_NEED_MORE);
    assert(step(&f, d, (computed_sample_t){.x = 1}, &v) == COMPUTED_OK && v == -3);
    f.state.fill = 2;
    assert(step(&f, d, (computed_sample_t){.x = 2}, &v) == COMPUTED_INVALID_INPUT);
    assert(step(&f, d, (computed_sample_t){.x = 3}, &v) == COMPUTED_NEED_MORE);
    assert(step(&f, d, (computed_sample_t){.x = 4}, &v) == COMPUTED_OK && v == 1);
}

static void rate_reset(void)
{
    const computed_definition_t d = {.op = COMPUTED_RATE, .arity = 1};
    const uint32_t invalid[] = {0, UINT32_C(0x80000000), UINT32_MAX, 1};
    for (unsigned i = 0; i < 4; ++i)
    {
        fixture_t f = {0};
        double v = 42;
        computed_sample_t sample = {.x = 1};
        assert(step(&f, d, sample, &v) == COMPUTED_NEED_MORE);
        sample.tick_ms = invalid[i];
        sample.discontinuity = i == 3;
        assert(step(&f, d, sample, &v) == COMPUTED_INVALID_INTERVAL && v == 42);
        sample = (computed_sample_t){.x = 1, .tick_ms = UINT32_C(0xfffffff0)};
        assert(step(&f, d, sample, &v) == COMPUTED_NEED_MORE);
        sample = (computed_sample_t){.x = 3, .tick_ms = 16};
        assert(step(&f, d, sample, &v) == COMPUTED_OK && v == 62.5);
    }
}

typedef struct
{
    computed_definition_t definition;
    computed_sample_t sample;
    bool reset;
    computed_result_t result;
    double expected, tolerance;
} vector_t;

static const vector_t vectors[] = {
#include "vectors.inc"
};

static void check_vectors(void)
{
    fixture_t f = {0};
    for (size_t i = 0; i < sizeof(vectors) / sizeof(*vectors); ++i)
    {
        const vector_t *test = &vectors[i];
        if (test->reset)
            f.state = (computed_state_t){0};
        double value = 123;
        computed_result_t result = step(&f, test->definition, test->sample, &value);
        const bool ok = result == COMPUTED_OK ? fabs(value - test->expected) <= test->tolerance : value == 123;
        if (result != test->result || !ok)
        {
            fprintf(stderr, "vector %zu op %u: status %d/%d value %.17g expected %.17g\n",
                    i, test->definition.op, result, test->result, value, test->expected);
            assert(false);
        }
    }
}

int main(void)
{
    conversions();
    integer_limits();
    definitions();
    invalid_storage();
    abort_and_reset();
    delta_reset();
    rate_reset();
    check_vectors();
    printf("computed math: PASS (%zu reference vectors)\n", sizeof(vectors) / sizeof(*vectors));
    return 0;
}
