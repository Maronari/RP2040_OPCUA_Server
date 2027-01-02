#include "computed_profile.h"
#include <string.h>
#include <stddef.h>

enum { RTU_OFFSET = 5616, TCP_OFFSET = 5688, TABLE_OFFSET = 5768 };
_Static_assert(CONFIG_PROFILE_V1_BYTES == RTU_OFFSET, "legacy prefix");
_Static_assert(TABLE_OFFSET + sizeof(computed_table_t) == COMPUTED_WIRE_BYTES, "schema 4");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && sizeof(double) == 8, "wire scalars");
#if FIRMWARE_ENABLE_MODBUS_RTU
_Static_assert(sizeof(modbus_rtu_config_t) == TCP_OFFSET - RTU_OFFSET, "RTU span");
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
_Static_assert(sizeof(mb_config_t) == TABLE_OFFSET - TCP_OFFSET, "TCP span");
#endif

bool computed_profile_uses(const device_profile_config_t *p, unsigned id)
{
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        if (p->channels[i].in_use && p->channels[i].driver_id == id)
            return true;
    return false;
}

/* Reuse the frozen legacy prefix. Extension offsets never depend on the
 * selected adapters. Only validated definitions have canonical padding. */
bool computed_profile_encode(const device_profile_config_t *p, const computed_table_t *table,
                             uint8_t *wire, size_t size)
{
    if (!p || !table || !wire || size != COMPUTED_WIRE_BYTES)
        return false;
    computed_graph_t graph;
    const computed_profile_t request = {p, table, COMPUTED_WINDOW_BUDGET, false};
    if (config_validate_service_prepare_graph(&request, &graph, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
    memcpy(wire, p, RTU_OFFSET);
    memset(wire + RTU_OFFSET, 0, TABLE_OFFSET - RTU_OFFSET);
#if FIRMWARE_ENABLE_MODBUS_RTU
    memcpy(wire + RTU_OFFSET, &p->modbus_rtu, sizeof(p->modbus_rtu));
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    memcpy(wire + TCP_OFFSET, &p->modbus_tcp, sizeof(p->modbus_tcp));
#endif
    memcpy(wire + TABLE_OFFSET, table, sizeof(*table));
    return true;
}

/* Reject invalid _Bool representations before the validator reads the native prefix. */
static bool valid_boolean_bytes(const uint8_t *wire)
{
    static const size_t fields[] = {
        offsetof(device_profile_config_t, enable_heap_diagnostics),
        offsetof(device_profile_config_t, enable_task_diagnostics),
        offsetof(device_profile_config_t, enable_alarm_ack_method),
        offsetof(device_profile_config_t, enable_mqtt_pubsub),
        offsetof(device_profile_config_t, mqtt_pubsub_use_json)
    };
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        if (wire[fields[i]] > 1)
            return false;
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        if (wire[offsetof(device_profile_config_t, channels) + i * sizeof(config_channel_definition_t) +
                 offsetof(config_channel_definition_t, settings.enabled)] > 1)
            return false;
    return true;
}

bool computed_profile_decode(const uint8_t *wire, size_t size, device_profile_config_t *p,
                             computed_table_t *table)
{
    if (!p || !table || !wire || size != COMPUTED_WIRE_BYTES)
        return false;
    if (!valid_boolean_bytes(wire))
        return false;
    memset(p, 0, sizeof(*p));
    memcpy(p, wire, RTU_OFFSET);
#if FIRMWARE_ENABLE_MODBUS_RTU
    memcpy(&p->modbus_rtu, wire + RTU_OFFSET, sizeof(p->modbus_rtu));
#else
    for (unsigned i = RTU_OFFSET; i < TCP_OFFSET; ++i)
        if (wire[i])
            return false;
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    memcpy(&p->modbus_tcp, wire + TCP_OFFSET, sizeof(p->modbus_tcp));
#else
    for (unsigned i = TCP_OFFSET; i < TABLE_OFFSET; ++i)
        if (wire[i])
            return false;
#endif
    memcpy(table, wire + TABLE_OFFSET, sizeof(*table));
    computed_graph_t graph;
    const computed_profile_t request = {p, table, COMPUTED_WINDOW_BUDGET, true};
    return config_validate_service_prepare_graph(&request, &graph, NULL, 0) == CONFIG_VALIDATE_RESULT_OK &&
           computed_profile_fits(p, table);
}
