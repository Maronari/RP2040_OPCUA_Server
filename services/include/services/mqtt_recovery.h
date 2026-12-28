#pragma once
#include <stdint.h>
#include <stdbool.h>

/* One owner per server lifetime. Millisecond ticks wrap modulo 2^32.
 * A short-lived TCP open must not reset a broker failure streak. */
typedef struct {
    uint32_t since;
    uint32_t delay;
    bool running;
} mqtt_recovery_t;

static inline bool mqtt_recovery_due(const mqtt_recovery_t *r, uint32_t now)
{
    return !r->running && now - r->since >= r->delay;
}

static inline void mqtt_recovery_started(mqtt_recovery_t *r, uint32_t now)
{
    r->since = now;
    r->running = true;
}

static inline void mqtt_recovery_failed(mqtt_recovery_t *r, uint32_t now)
{
    if (r->running && now - r->since >= 60000u)
        r->delay = 0;
    r->running = false;
    r->since = now;
    r->delay = !r->delay ? 2000u : (r->delay >= 30000u ? 60000u : 2u * r->delay);
}
