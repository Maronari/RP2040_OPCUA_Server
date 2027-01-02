#ifndef SERVICES_COMPUTED_GRAPH_H
#define SERVICES_COMPUTED_GRAPH_H

#include "services/config_validate_service.h"
#include "drivers/computed_channel.h"
#include "services/driver_catalog.h"

/* In-memory preparation only. No schema decoder or runtime vtable at T2. */
#define COMPUTED_DRIVER_ID CONFIG_CHANNEL_DRIVER_COMPUTED
#define COMPUTED_OUTPUT_LIMIT 8u
#define COMPUTED_WINDOW_BUDGET 128u

typedef struct
{
    uint8_t op, arity, window, reserved[5];
    double a, b;
    char input[2][CONFIG_SERVICE_CHANNEL_ID_MAX_LEN];
} computed_record_t;

typedef struct
{
    computed_record_t records[COMPUTED_OUTPUT_LIMIT];
} computed_table_t;

/* All destinations, input indices and leaf bits refer to packed registry
 * positions. Routes are stored in evaluation order. Disabled definitions
 * are validated and charged but do not produce executable routes. */
typedef struct
{
    uint32_t period_ms, identity;
    uint16_t leaves;
    uint8_t destination, input[2], definition, depth, op, window, offset;
} computed_route_t;

typedef struct
{
    computed_route_t routes[COMPUTED_OUTPUT_LIMIT];
    uint8_t count, references, window_samples, reserved_samples;
} computed_graph_t;

typedef struct
{
    const device_profile_config_t *profile;
    const computed_table_t *table;
    size_t available_samples;
    bool saved; /* Boot and LKG use the same semantic checks as candidates. */
} computed_profile_t;

/* Prepare into caller-owned storage separate from the live bank. On any
 * error the destination is unchanged. No input pointers are retained. */
config_validate_service_result_t config_validate_service_prepare_graph(
    const computed_profile_t *request, computed_graph_t *out, char *message, size_t size);

/* Internal helpers. Compile only after the common driver/claim/ID checks. */
config_validate_service_result_t computed_graph_compile(const computed_profile_t *request,
                                                         computed_graph_t *out, char *message, size_t size);
const char *driver_catalog_computed_error(const config_channel_definition_t *channel);
uint32_t config_service_computed_identity(const device_profile_config_t *profile, unsigned slot,
                                         const computed_record_t *record, const uint32_t inputs[2]);

#endif
