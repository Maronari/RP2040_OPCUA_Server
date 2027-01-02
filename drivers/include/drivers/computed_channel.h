#ifndef DRIVERS_COMPUTED_CHANNEL_H
#define DRIVERS_COMPUTED_CHANNEL_H

#include "services/telemetry_channel.h"

#define COMPUTED_WINDOW_MIN 2u
#define COMPUTED_WINDOW_MAX 32u

typedef enum
{
    COMPUTED_LINEAR = 1,
    COMPUTED_SUM = 2,
    COMPUTED_DIFFERENCE = 3,
    COMPUTED_RATIO = 4,
    COMPUTED_MIN = 5,
    COMPUTED_MAX = 6,
    COMPUTED_MOVING_AVERAGE = 7,
    COMPUTED_RMS = 8,
    COMPUTED_DELTA = 9,
    COMPUTED_RATE = 10
} computed_operation_t;

typedef enum
{
    COMPUTED_OK,
    COMPUTED_NEED_MORE,
    COMPUTED_INVALID_DEFINITION,
    COMPUTED_INVALID_INPUT,
    COMPUTED_RANGE_ERROR,
    COMPUTED_INVALID_INTERVAL
} computed_result_t;

/* Numeric fields only. This is not a serialized profile record. */
typedef struct
{
    double a, b;
    uint8_t op, arity, window;
} computed_definition_t;

typedef struct
{
    double x, y;
    uint32_t tick_ms;
    bool discontinuity;
} computed_sample_t;

/* Zero-initialize on activation, definition change or input quality loss.
 * fill is 0 or 1 for delta/rate. cursor is the next insertion for a ring. */
typedef struct
{
    double previous;
    uint32_t previous_ms;
    uint8_t fill, cursor;
} computed_state_t;

typedef struct
{
    computed_state_t next;
    double insertion;
    double value;
    uint8_t insertion_index;
} computed_update_t;

bool computed_definition_valid(const computed_definition_t *definition);

/* On failure the destination is unchanged. Check before staging a tuple. */
computed_result_t computed_to_double(telemetry_channel_value_type_t type,
                                     const telemetry_channel_value_t *input, double *value);

/* Supply one fresh, converted tuple. All storage is caller-owned and disjoint.
 * For a window, ring has capacity doubles. Only initialized entries are read.
 * No pointer is retained. Discard update on a generation mismatch.
 * On OK or NEED_MORE, write insertion to ring[insertion_index] for window
 * operations, then replace state with next. Only OK supplies a usable value.
 * On failure next is reset, no ring write is permitted. On a discontinuity
 * rate rejects the tuple, delta/windows start a new sequence. */
computed_result_t computed_evaluate(const computed_definition_t *definition,
                                    const computed_state_t *state, const double *ring, size_t capacity,
                                    const computed_sample_t *sample, computed_update_t *update);

#endif
