#pragma once
/* One script per single-threaded host fixture. No external control interface. */
#if defined(PICO_ON_DEVICE) || defined(__arm__) || defined(__thumb__) || defined(__riscv) || defined(NDEBUG)
#error "T6 requires a native host fixture with assertions enabled"
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Evaluate state transitions exactly once, including negative test cases. */
#define T6_REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        abort(); \
    } \
} while (0)

typedef enum {
    T6_ALLOC = 1, T6_FLASH, T6_CONFIG, T6_TIMEOUT, T6_LINK, T6_CUT
} t6_point_t;

typedef struct {
    t6_point_t point;
    unsigned skip, remaining, fired;
} t6_plan_t;

static inline bool t6_fault_arm(t6_plan_t *p, t6_point_t point, unsigned skip, unsigned count)
{
    if (!p || p->remaining || point < T6_ALLOC || point > T6_CUT ||
        skip > 65535u || !count || count > 256u)
        return false;
    *p = (t6_plan_t){point, skip, count, 0};
    return true;
}

static inline bool t6_fault_hit(t6_plan_t *p, t6_point_t point)
{
    if (!p || !p->remaining || p->point != point)
        return false;
    if (p->skip) {
        --p->skip;
        return false;
    }
    --p->remaining;
    ++p->fired;
    return true;
}

#include "peak.h"
