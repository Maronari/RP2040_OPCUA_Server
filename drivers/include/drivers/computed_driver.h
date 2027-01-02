#ifndef DRIVERS_COMPUTED_DRIVER_H
#define DRIVERS_COMPUTED_DRIVER_H

#include "drivers/computed_channel.h"
#include "services/telemetry_driver.h"

/* A synchronous read borrows one prepared tuple and stages a kernel update.
 * Only the scheduler supplies this context. No pointer survives the call. */
typedef struct
{
    const computed_definition_t *definition;
    const computed_state_t *state;
    const double *ring;
    const computed_sample_t *sample;
    computed_update_t *update;
    computed_result_t result;
} computed_read_t;

extern const telemetry_driver_vtbl_t computed_driver;
#endif
