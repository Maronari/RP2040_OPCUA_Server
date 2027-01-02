#include "drivers/computed_driver.h"

static telemetry_driver_result_t start(telemetry_channel_t *channel)
{
    return channel && channel->metadata.value_type == TELEMETRY_CHANNEL_VALUE_DOUBLE &&
           !(channel->metadata.flags & TELEMETRY_CHANNEL_FLAG_WRITABLE) ?
           TELEMETRY_DRIVER_RESULT_OK : TELEMETRY_DRIVER_RESULT_INVALID_ARGUMENT;
}

static telemetry_driver_result_t stop(telemetry_channel_t *channel)
{
    return channel ? TELEMETRY_DRIVER_RESULT_OK : TELEMETRY_DRIVER_RESULT_INVALID_ARGUMENT;
}

static telemetry_driver_result_t read_tuple(telemetry_channel_t *channel, uint32_t now_ms)
{
    (void)now_ms;
    computed_read_t *request = channel ? channel->driver_context : NULL;
    if (!request || !request->definition)
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    request->result = computed_evaluate(request->definition, request->state, request->ring,
                                       request->definition->window, request->sample, request->update);
    switch (request->result)
    {
    case COMPUTED_OK:
        channel->runtime.value.f64 = request->update->value;
        return TELEMETRY_DRIVER_RESULT_OK;
    case COMPUTED_NEED_MORE:
        return TELEMETRY_DRIVER_RESULT_PENDING;
    case COMPUTED_INVALID_DEFINITION:
    case COMPUTED_INVALID_INTERVAL:
        return TELEMETRY_DRIVER_RESULT_INVALID_STATE;
    default:
        return TELEMETRY_DRIVER_RESULT_OUT_OF_RANGE;
    }
}

const telemetry_driver_vtbl_t computed_driver = {.start = start, .stop = stop, .read = read_tuple};
