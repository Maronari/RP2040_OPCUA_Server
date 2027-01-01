/**
 * @file
 * @brief Implementation of the prior-schema binary decoder declared in
 * `services/config_compat.h`.
 *
 * Responsibilities: describe three frozen, byte-exact prior on-Flash
 * `device_profile_config_t` layouts (v0.4.0 in two variants,
 * v0.4.1/v0.4.2) as local struct types, and expand each into the current
 * live layout by copying ABI-stable prefixes/suffixes and per-channel
 * settings via `config_compat_expand_profile()`; also owns the
 * `schema_version`-keyed migration table (`config_compat_decode_versioned()`)
 * that wraps this size-based decoder as the current schema's entry and
 * rejects any unrecognized version outright.
 *
 * Ownership: no persistent state; every function operates on caller-owned
 * buffers.
 *
 * Concurrency: no internal synchronization; pure functions over
 * caller-provided memory.
 *
 * Frozen-layout discipline: `config_compat_channel_settings_t`,
 * `config_compat_channel_definition_t`, `config_compat_v040_profile_t`, and
 * `config_compat_v042_profile_t` must never be edited to track the live
 * struct — they exist specifically to describe historical on-Flash byte
 * layouts. The `_Static_assert`s below pin the ABI assumptions this file
 * relies on.
 */
#include "services/config_compat.h"

#include <float.h>
#include <stddef.h>
#include <string.h>

#include "services/config_wire.h"

#define CONFIG_COMPAT_LEGACY_ASSET_ID_MAX_LEN 32u

/**
 * @brief Frozen pre-v0.4.3 `telemetry_channel_settings_t` layout.
 *
 * v0.4.3 appends new alarm-tuning fields (low/low-low thresholds,
 * hysteresis, debounce) after `critical_threshold`; every field up to and
 * including `critical_threshold` keeps the exact same offsets in the live
 * struct, so this frozen shape is only needed to describe the *old*,
 * shorter on-Flash record for migration — it must never be changed to
 * track the live struct.
 */
typedef struct
{
    bool enabled;
    uint32_t sample_period_ms;
    uint32_t publish_period_ms;
    uint32_t history_interval_ms;
    double scale;
    double offset;
    double warning_threshold;
    double critical_threshold;
} config_compat_channel_settings_t;

/**
 * @brief Frozen pre-v0.4.3 `config_channel_definition_t` layout (same field
 * list as the live struct except for the trailing settings sub-struct
 * above).
 *
 * Used to decode both the v0.4.0 legacy record and the v0.4.1/v0.4.2
 * record, since `telemetry_channel_settings_t` was unchanged across those
 * releases.
 */
typedef struct
{
    uint8_t in_use;
    uint8_t kind;
    uint8_t value_type;
    uint8_t driver_id;
    uint8_t source_index;
    uint8_t source_flags;
    uint8_t has_minimum;
    uint8_t has_maximum;
    char id[CONFIG_SERVICE_CHANNEL_ID_MAX_LEN];
    char name[CONFIG_SERVICE_CHANNEL_NAME_MAX_LEN];
    char description[CONFIG_SERVICE_CHANNEL_DESCRIPTION_MAX_LEN];
    char unit[CONFIG_SERVICE_CHANNEL_UNIT_MAX_LEN];
    uint32_t flags;
    double minimum;
    double maximum;
    config_compat_channel_settings_t settings;
} config_compat_channel_definition_t;

/**
 * @brief Frozen native payload written by v0.4.0 on the same ARM ABI.
 *
 * This is a compatibility decoder only; new records always use
 * `device_profile_config_t`. Two distinct v0.4.0 on-Flash sizes exist (see
 * `config_compat_decode_v040_legacy()`): this struct's exact size, and an
 * older size with a shorter `asset_id`.
 */
typedef struct
{
    char manufacturer[CONFIG_SERVICE_TEXT_MAX_LEN];
    char model[CONFIG_SERVICE_TEXT_MAX_LEN];
    char serial_number[CONFIG_SERVICE_TEXT_MAX_LEN];
    char hw_revision[CONFIG_SERVICE_TEXT_MAX_LEN];
    char fw_revision[CONFIG_SERVICE_TEXT_MAX_LEN];
    char build_time[CONFIG_SERVICE_TEXT_MAX_LEN];
    char git_hash[CONFIG_SERVICE_TEXT_MAX_LEN];
    char device_name[CONFIG_SERVICE_TEXT_MAX_LEN];
    char opcua_hostname[CONFIG_SERVICE_TEXT_MAX_LEN];
    char ntp_server[CONFIG_SERVICE_TEXT_MAX_LEN];
    char mqtt_broker_url[CONFIG_SERVICE_TEXT_MAX_LEN];
    char mqtt_topic_root[CONFIG_SERVICE_TEXT_MAX_LEN];
    bool enable_heap_diagnostics;
    bool enable_task_diagnostics;
    bool enable_alarm_ack_method;
    bool enable_mqtt_pubsub;
    bool mqtt_pubsub_use_json;
    uint16_t opcua_port;
    int16_t timezone_offset_minutes;
    uint32_t watchdog_timeout_ms;
    uint8_t mac[6];
    network_mode_t network_mode;
    uint8_t static_ip[4];
    uint8_t static_netmask[4];
    uint8_t static_gateway[4];
    uint8_t static_dns[4];
    config_compat_channel_definition_t channels[CONFIG_COMPAT_V040_CHANNEL_LIMIT];
    char product_instance_uri[CONFIG_SERVICE_URI_MAX_LEN];
    char asset_id[CONFIG_SERVICE_ASSET_ID_MAX_LEN];
    int64_t manufacture_date_utc;
    int64_t calibration_date_utc;
    char location[CONFIG_SERVICE_LOCATION_MAX_LEN];
    char asset_class[CONFIG_SERVICE_ASSET_CLASS_MAX_LEN];
    char hierarchical_location_path[CONFIG_SERVICE_LOCATION_PATH_MAX_LEN];
    char operational_location_path[CONFIG_SERVICE_LOCATION_PATH_MAX_LEN];
} config_compat_v040_profile_t;

/**
 * @brief Frozen v0.4.1/v0.4.2 `device_profile_config_t` layout: identical to
 * the live struct in every respect except that `telemetry_channel_settings_t`
 * (nested inside each channel) has not yet grown the v0.4.3 alarm-tuning
 * fields.
 *
 * `PLATFORM_CHANNEL_LIMIT` is shared with the live struct because the
 * channel capacity did not change between v0.4.1 and v0.4.3.
 */
typedef struct
{
    char manufacturer[CONFIG_SERVICE_TEXT_MAX_LEN];
    char model[CONFIG_SERVICE_TEXT_MAX_LEN];
    char serial_number[CONFIG_SERVICE_TEXT_MAX_LEN];
    char hw_revision[CONFIG_SERVICE_TEXT_MAX_LEN];
    char fw_revision[CONFIG_SERVICE_TEXT_MAX_LEN];
    char build_time[CONFIG_SERVICE_TEXT_MAX_LEN];
    char git_hash[CONFIG_SERVICE_TEXT_MAX_LEN];
    char device_name[CONFIG_SERVICE_TEXT_MAX_LEN];
    char opcua_hostname[CONFIG_SERVICE_TEXT_MAX_LEN];
    char ntp_server[CONFIG_SERVICE_TEXT_MAX_LEN];
    char mqtt_broker_url[CONFIG_SERVICE_TEXT_MAX_LEN];
    char mqtt_topic_root[CONFIG_SERVICE_TEXT_MAX_LEN];
    bool enable_heap_diagnostics;
    bool enable_task_diagnostics;
    bool enable_alarm_ack_method;
    bool enable_mqtt_pubsub;
    bool mqtt_pubsub_use_json;
    uint16_t opcua_port;
    int16_t timezone_offset_minutes;
    uint32_t watchdog_timeout_ms;
    uint8_t mac[6];
    network_mode_t network_mode;
    uint8_t static_ip[4];
    uint8_t static_netmask[4];
    uint8_t static_gateway[4];
    uint8_t static_dns[4];
    config_compat_channel_definition_t channels[PLATFORM_CHANNEL_LIMIT];
    char product_instance_uri[CONFIG_SERVICE_URI_MAX_LEN];
    char asset_id[CONFIG_SERVICE_ASSET_ID_MAX_LEN];
    int64_t manufacture_date_utc;
    int64_t calibration_date_utc;
    char location[CONFIG_SERVICE_LOCATION_MAX_LEN];
    char asset_class[CONFIG_SERVICE_ASSET_CLASS_MAX_LEN];
    char hierarchical_location_path[CONFIG_SERVICE_LOCATION_PATH_MAX_LEN];
    char operational_location_path[CONFIG_SERVICE_LOCATION_PATH_MAX_LEN];
} config_compat_v042_profile_t;

_Static_assert(offsetof(config_channel_definition_t, settings) ==
                   offsetof(config_compat_channel_definition_t, settings),
               "frozen and live channel prefixes must remain ABI-compatible");
_Static_assert(offsetof(device_profile_config_t, channels) ==
                   offsetof(config_compat_v040_profile_t, channels),
               "frozen v0.4.0 profile prefix must remain ABI-compatible");
_Static_assert(offsetof(device_profile_config_t, channels) ==
                   offsetof(config_compat_v042_profile_t, channels),
               "frozen v0.4.2 profile prefix must remain ABI-compatible");

/** @brief Rounds @p value up to the next multiple of @p alignment (returns @p value unchanged if @p alignment is 0). */
static size_t config_compat_align_up(size_t value, size_t alignment)
{
    return alignment == 0u ? value : ((value + alignment - 1u) / alignment) * alignment;
}

/* Move the suffix before widening slots, working backwards so an in-place
 * decode needs no second profile. The settings prefix is ABI-compatible. */
static void config_compat_expand_profile(const uint8_t *payload, size_t size, size_t suffix,
                                         size_t count, device_profile_config_t *out)
{
    const size_t prefix = offsetof(device_profile_config_t, channels);
    const size_t tail = offsetof(device_profile_config_t, product_instance_uri);
    const size_t stride = sizeof(config_compat_channel_definition_t);
    const size_t copied = offsetof(config_compat_channel_definition_t, settings) +
                          sizeof(config_compat_channel_settings_t);
    uint8_t *bytes = (uint8_t *)out;
    memmove(bytes + tail, payload + suffix, size - suffix);
    memset(bytes + tail + (size - suffix), 0, sizeof(*out) - tail - (size - suffix));
    memmove(bytes, payload, prefix);
    memset(bytes + prefix + count * sizeof(out->channels[0]), 0,
           tail - prefix - count * sizeof(out->channels[0]));
    while (count)
    {
        --count;
        config_channel_definition_t *channel = &out->channels[count];
        memmove(channel, payload + prefix + count * stride, copied);
        memset((uint8_t *)channel + copied, 0, sizeof(*channel) - copied);
        channel->settings.low_threshold = DBL_MAX;
        channel->settings.low_low_threshold = DBL_MAX;
    }
}

/**
 * @brief Checks that a v0.4.0 payload's channel slots beyond
 * `PLATFORM_CHANNEL_LIMIT` (if the current build's limit is smaller than
 * `CONFIG_COMPAT_V040_CHANNEL_LIMIT`) are all unused, so they can be safely
 * dropped during migration.
 * @return true if every such slot has `in_use == 0`, or if
 * `PLATFORM_CHANNEL_LIMIT >= CONFIG_COMPAT_V040_CHANNEL_LIMIT` (nothing to
 * check); false if a configured channel would be silently discarded.
 */
static bool config_compat_v040_channels_fit(const uint8_t *payload)
{
    const size_t channels_offset = offsetof(config_compat_v040_profile_t, channels);
    const size_t copied_channels = PLATFORM_CHANNEL_LIMIT < CONFIG_COMPAT_V040_CHANNEL_LIMIT ?
                                       PLATFORM_CHANNEL_LIMIT : CONFIG_COMPAT_V040_CHANNEL_LIMIT;

    for (size_t index = copied_channels; index < CONFIG_COMPAT_V040_CHANNEL_LIMIT; ++index)
    {
        const size_t channel_offset = channels_offset +
                                      index * sizeof(config_compat_channel_definition_t);
        if (payload[channel_offset + offsetof(config_compat_channel_definition_t, in_use)] != 0u)
        {
            return false;
        }
    }
    return true;
}

/**
 * @brief Expands a frozen v0.4.0-sized (`sizeof(config_compat_v040_profile_t)`)
 * payload into @p out_config.
 * @return false if `config_compat_v040_channels_fit()` rejects the channel
 * array; true otherwise.
 * @note @p out_config is fully zeroed first, then the ABI-stable prefix,
 * each migrated channel, and the tail suffix (from `product_instance_uri`
 * onward, whatever length @p payload_size provides) are copied in.
 */
static bool config_compat_expand_v040(const uint8_t *payload,
                                      size_t payload_size,
                                      device_profile_config_t *out_config)
{
    if (!config_compat_v040_channels_fit(payload))
        return false;
    config_compat_expand_profile(payload, payload_size, offsetof(config_compat_v040_profile_t, product_instance_uri),
                                 PLATFORM_CHANNEL_LIMIT < CONFIG_COMPAT_V040_CHANNEL_LIMIT ?
                                     PLATFORM_CHANNEL_LIMIT : CONFIG_COMPAT_V040_CHANNEL_LIMIT, out_config);
    return true;
}

/**
 * @brief Expands a frozen v0.4.1/v0.4.2-sized payload into @p out_config.
 *
 * v0.4.1/v0.4.2 records share `PLATFORM_CHANNEL_LIMIT` with the live
 * struct, so this migration is a straight per-channel expand plus a
 * by-name copy of the fields that follow the channel array (their absolute
 * offsets differ from the live struct only because of the settings size
 * change).
 * @return Always true (no channel-count mismatch is possible for this
 * layout, unlike the v0.4.0 case).
 */
static bool config_compat_expand_v042(const uint8_t *payload,
                                      device_profile_config_t *out_config)
{
    config_compat_expand_profile(payload, sizeof(config_compat_v042_profile_t),
                                 offsetof(config_compat_v042_profile_t, product_instance_uri),
                                 PLATFORM_CHANNEL_LIMIT, out_config);
    return true;
}

/**
 * @brief Decodes either v0.4.0 payload size variant: the "previous" size
 * (delegated to `config_compat_expand_v040()`) or the oldest, shorter
 * `asset_id` variant (decoded directly here).
 *
 * The oldest record shortened only `asset_id` (to
 * `CONFIG_COMPAT_LEGACY_ASSET_ID_MAX_LEN` bytes); this function decodes its
 * fixed prefix and channels directly, then maps its shifted-but-otherwise
 * unchanged tail (from `manufacture_date_utc` onward) explicitly, since the
 * shorter `asset_id` shifts every subsequent field's absolute offset.
 *
 * @return false if @p payload_size matches neither known v0.4.0 size, or if
 * `config_compat_v040_channels_fit()` rejects the channel array for the
 * legacy-size path; true on successful decode.
 */
static bool config_compat_decode_v040_legacy(const uint8_t *payload,
                                             size_t payload_size,
                                             device_profile_config_t *out_config)
{
    const size_t asset_offset = offsetof(config_compat_v040_profile_t, asset_id);
    const size_t tail_offset = offsetof(config_compat_v040_profile_t, manufacture_date_utc);
    const size_t previous_size = offsetof(config_compat_v040_profile_t,
                                          hierarchical_location_path);
    const size_t legacy_tail_offset =
        config_compat_align_up(asset_offset + CONFIG_COMPAT_LEGACY_ASSET_ID_MAX_LEN,
                               _Alignof(int64_t));
    const size_t legacy_size = legacy_tail_offset + previous_size - tail_offset;

    if (payload_size == previous_size)
    {
        return config_compat_expand_v040(payload, payload_size, out_config);
    }
    if (payload_size != legacy_size)
    {
        return false;
    }
    if (!config_compat_expand_v040(payload, payload_size, out_config))
        return false;
    /* Widen the oldest asset_id after the channel suffix is in place. */
    uint8_t *dates = (uint8_t *)out_config + offsetof(device_profile_config_t, manufacture_date_utc);
    memmove(dates, dates - (tail_offset - legacy_tail_offset), previous_size - tail_offset);
    memset(out_config->asset_id + CONFIG_COMPAT_LEGACY_ASSET_ID_MAX_LEN, 0,
           sizeof(out_config->asset_id) - CONFIG_COMPAT_LEGACY_ASSET_ID_MAX_LEN);
    return true;
}

bool config_compat_decode_binary(const uint8_t *payload,
                                 size_t payload_size,
                                 device_profile_config_t *out_config,
                                 bool *out_migrated)
{
    if (payload == NULL || out_config == NULL)
    {
        return false;
    }
    if (out_migrated != NULL)
    {
        *out_migrated = false;
    }
    if (payload_size == CONFIG_PROFILE_V1_BYTES)
    {
        if ((const void *)out_config != (const void *)payload)
        {
            memmove(out_config, payload, CONFIG_PROFILE_V1_BYTES);
        }
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        memset((uint8_t *)out_config + CONFIG_PROFILE_V1_BYTES, 0, sizeof(*out_config)-CONFIG_PROFILE_V1_BYTES);
#endif
        return true;
    }
    if (payload_size == sizeof(config_compat_v042_profile_t))
    {
        if (!config_compat_expand_v042(payload, out_config))
        {
            return false;
        }
    }
    else if (payload_size == sizeof(config_compat_v040_profile_t))
    {
        if (!config_compat_expand_v040(payload, payload_size, out_config))
        {
            return false;
        }
    }
    else if (!config_compat_decode_v040_legacy(payload, payload_size, out_config))
    {
        return false;
    }

    if (out_migrated != NULL)
    {
        *out_migrated = true;
    }
    return true;
}

size_t config_compat_v040_payload_size(void)
{
    return sizeof(config_compat_v040_profile_t);
}

size_t config_compat_v042_payload_size(void)
{
    return sizeof(config_compat_v042_profile_t);
}

/**
 * @brief One `schema_version` -> decode/migrate function entry.
 * @note Preserve the schema 1 decoder for all historical layouts. Only
 * builds with the RTU driver accept the extended schema 2 payload.
 */
typedef struct
{
    uint32_t schema_version;
    config_compat_migrate_fn decode;
} config_compat_migration_entry_t;

#if FIRMWARE_ENABLE_MODBUS_RTU
#if defined(__arm__)
_Static_assert(CONFIG_PROFILE_V1_BYTES == 1520u + PLATFORM_CHANNEL_LIMIT * 256u, "schema 1 layout");
_Static_assert(offsetof(device_profile_config_t, channels) == 808u, "channel prefix");
#endif
_Static_assert(sizeof(modbus_rtu_config_t) == 72u, "schema 2 layout");
_Static_assert(offsetof(modbus_rtu_config_t, points) == 8u && sizeof(modbus_rtu_mapping_t) == 8u,
               "RTU record layout");

static bool decode_rtu(const uint8_t *payload, size_t size, device_profile_config_t *out, bool *migrated)
{
    if (!payload || !out || size != CONFIG_PROFILE_V1_BYTES + 72u ||
        !memcmp(payload + CONFIG_PROFILE_V1_BYTES, (const uint8_t[4]){0}, 4))
        return false;
    memmove(out, payload, size);
#if FIRMWARE_ENABLE_MODBUS_TCP
    memset(&out->modbus_tcp, 0, sizeof(out->modbus_tcp));
#endif
    if (migrated)
        *migrated = false;
    return true;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_TCP
_Static_assert(sizeof(device_profile_config_t) == CONFIG_PROFILE_V1_BYTES + 152u &&
               offsetof(device_profile_config_t, modbus_tcp) == CONFIG_PROFILE_V1_BYTES + 72u &&
               offsetof(mb_config_t, points) == 16 && sizeof(mb_mapping_t) == 8, "schema 3 layout");

static bool decode_tcp(const uint8_t *payload, size_t size, device_profile_config_t *out, bool *migrated)
{
    if (!payload || !out || size != sizeof(*out))
        return false;
#if !FIRMWARE_ENABLE_MODBUS_RTU
    if (memcmp(payload + CONFIG_PROFILE_V1_BYTES, (const uint8_t[72]){0}, 72))
        return false;
#endif
    memmove(out, payload, size);
    if (migrated)
        *migrated = false;
    return config_profile_schema(out) == CONFIG_STORE_SCHEMA_VERSION_TCP;
}
#endif

static const config_compat_migration_entry_t CONFIG_COMPAT_MIGRATIONS[] = {
#if FIRMWARE_ENABLE_MODBUS_TCP
    {CONFIG_STORE_SCHEMA_VERSION_TCP, decode_tcp},
#endif
    {CONFIG_STORE_SCHEMA_VERSION_CURRENT, config_compat_decode_binary},
#if FIRMWARE_ENABLE_MODBUS_RTU
    {CONFIG_STORE_SCHEMA_VERSION_RTU, decode_rtu},
#endif
};

#define CONFIG_COMPAT_MIGRATION_COUNT \
    (sizeof(CONFIG_COMPAT_MIGRATIONS) / sizeof(CONFIG_COMPAT_MIGRATIONS[0]))

static const config_compat_migration_entry_t *config_compat_find_migration(uint32_t schema_version)
{
    for (size_t index = 0u; index < CONFIG_COMPAT_MIGRATION_COUNT; ++index)
    {
        if (CONFIG_COMPAT_MIGRATIONS[index].schema_version == schema_version)
        {
            return &CONFIG_COMPAT_MIGRATIONS[index];
        }
    }
    return NULL;
}

bool config_compat_schema_version_is_supported(uint32_t schema_version)
{
    return config_compat_find_migration(schema_version) != NULL;
}

bool config_compat_decode_versioned(uint32_t schema_version,
                                    const uint8_t *payload,
                                    size_t payload_size,
                                    device_profile_config_t *out_config,
                                    bool *out_migrated)
{
    const config_compat_migration_entry_t *entry = config_compat_find_migration(schema_version);

    if (entry == NULL)
    {
        return false;
    }
    return entry->decode(payload, payload_size, out_config, out_migrated);
}
