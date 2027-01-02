/**
 * @file
 * @brief Implementation of the device configuration service: running/staged
 * `device_profile_config_t` state, field normalization, revision counters,
 * and the transactional apply/replace-and-save paths declared in
 * `services/config_service.h`.
 *
 * Responsibilities:
 * - Own the single PSRAM (or static fallback) block holding
 *   `g_running_config`/`g_staged_config`/`g_default_config` plus a scratch
 *   decode buffer for the persisted payload.
 * - Normalize every candidate configuration (text NUL-termination, channel
 *   defaulting/clamping, network/location defaults) before it can be staged
 *   as running.
 * - Load persisted configuration at boot via `config_store_service`/
 *   `config_compat`, including one-shot migration from the legacy read-only
 *   Flash importer.
 *
 * Ownership: all `device_profile_config_t` instances referenced here belong
 * to `config_service`; see `services/config_service.h` for the pointer
 * lifetime contract of `config_service_get()`/`config_service_get_staged()`.
 *
 * Concurrency: every read/write of `g_running_config`, `g_staged_config`,
 * `g_running_revision`, `g_staged_revision`, and `g_runtime_apply_callback`
 * is wrapped in `taskENTER_CRITICAL()`/`taskEXIT_CRITICAL()`. Apply-style
 * operations additionally take `g_transaction_active` via
 * `config_service_begin_transaction()`/`config_service_end_transaction()` so
 * only one such operation runs at a time; the runtime-apply callback and any
 * Flash write always happen outside the critical section.
 */
#include "services/config_service.h"
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_profile.h"
#include "computed_runtime.h"
#include "psram_allocator.h"
#endif

#include <stdio.h>
#include <string.h>

#include <FreeRTOS.h>
#include <task.h>

#include <config_store_limits.h>
#include "services/alarm_service.h"
#include "services/benchmark_profile.h"
#include "services/config_compat.h"
#include "services/config_store_service.h"
#include "services/config_validate_service.h"
#include "services/history_service.h"
#include "services/ota_boot_window.h"
#include "pico/unique_id.h"

#if defined(RP2_BOARD_PSRAM_CS_PIN)
#include "psram_allocator.h"
#endif

#if RP2_BENCHMARK_PROFILE_ENABLED
#define CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() benchmark_profile_is_enabled()
#else
#define CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() false
#endif

_Static_assert(sizeof(device_profile_config_t) <= CONFIG_STORE_MAX_PAYLOAD_SIZE_BYTES,
               "device_profile_config_t must fit in one config storage slot");

/**
 * @brief Scratch decode buffer for the raw persisted payload read back from
 * `config_store_load_active()`, sized
 * to the current (largest) `device_profile_config_t` layout so any frozen
 * `config_compat` layout also fits.
 */
typedef union
{
    uint8_t payload[sizeof(device_profile_config_t)];
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    struct
    {
        telemetry_channel_runtime_t backup[PLATFORM_CHANNEL_LIMIT];
        computed_table_t *table;
        uint32_t identities[COMPUTED_OUTPUT_LIMIT];
    } derived;
#endif
    device_profile_config_t config;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* Decoding is complete before runtime apply. No further decode can run
     * until this transaction commits or restores the previous bank. */
    telemetry_channel_runtime_t rollback_samples[PLATFORM_CHANNEL_LIMIT];
#endif
} config_service_persisted_scratch_t;

/**
 * @brief Single allocation holding all configuration-service runtime state.
 *
 * Owner: `config_service`, lifetime from `config_service_init()` until
 * reboot. Allocated from PSRAM on boards whose header defines
 * `RP2_BOARD_PSRAM_CS_PIN` (`g_config_state`), or a static fallback instance otherwise
 * (`g_config_state_fallback`) — kept out of the default `.bss`/stack budget
 * on the PSRAM target because `device_profile_config_t` (three copies, plus
 * scratch) is large. Synchronization: see file-level comment.
 */
typedef struct
{
    device_profile_config_t running_config;
    device_profile_config_t staged_config;
    device_profile_config_t default_config;
    config_service_persisted_scratch_t persisted;
} config_service_state_t;

static config_service_state_t *g_config_state;
#if !defined(RP2_BOARD_PSRAM_CS_PIN)
static config_service_state_t g_config_state_fallback;
#endif

#define g_running_config (g_config_state->running_config)
#define g_staged_config (g_config_state->staged_config)
#define g_default_config (g_config_state->default_config)
#define g_persisted_payload (g_config_state->persisted.payload)
static bool g_default_config_valid = false;
static uint32_t g_running_revision = 0u;
static uint32_t g_staged_revision = 0u;
static config_service_runtime_apply_fn g_runtime_apply_callback;
static config_service_restart_fn g_restart_callback;
static bool g_transaction_active;

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
static uint32_t g_acquisition_revision;

uint32_t config_service_get_acquisition_revision(void)
{
    taskENTER_CRITICAL();
    const uint32_t revision = g_acquisition_revision;
    taskEXIT_CRITICAL();
    return revision;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
static uint32_t mix_source(uint32_t hash, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    for (size_t i = 0; i < length; ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
static bool mapped_driver(unsigned driver)
{
    return driver == CONFIG_CHANNEL_DRIVER_MODBUS_RTU || driver == CONFIG_CHANNEL_DRIVER_MODBUS_TCP;
}

static uint32_t mapping_hash(const device_profile_config_t *cfg, const config_channel_definition_t *c)
{
    const unsigned k = c->source_index;
    if (k >= MODBUS_RTU_POINTS)
        return 0;
    uint32_t hash = 2166136261u;
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (c->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_TCP)
    {
        const mb_mapping_t *m = &cfg->modbus_tcp.points[k];
        if (m->endpoint >= MB_PEERS)
            return 0;
        hash = mix_source(hash, "TCP", 3);
        hash = mix_source(hash, &cfg->modbus_tcp.devices[m->endpoint], sizeof(mb_device_t));
        hash = mix_source(hash, &c->source_index, sizeof(c->source_index));
        hash = mix_source(hash, m, sizeof(*m));
    }
    else
#endif
    {
        const modbus_rtu_config_t *bus = &cfg->modbus_rtu;
        hash = mix_source(hash, bus, offsetof(modbus_rtu_config_t, points));
        hash = mix_source(hash, &c->source_index, sizeof(c->source_index));
        hash = mix_source(hash, &bus->points[k], sizeof(bus->points[0]));
    }
    hash = mix_source(hash, &c->settings.scale, sizeof(c->settings.scale));
    hash = mix_source(hash, &c->settings.offset, sizeof(c->settings.offset));
    return hash ? hash : 1u;
}

#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#define g_derived (g_config_state->persisted.derived)

const computed_table_t *config_service_definitions(const device_profile_config_t *profile)
{
    if (!g_config_state || !profile || (profile != &g_running_config && profile != &g_staged_config) ||
        !computed_profile_uses(profile, COMPUTED_DRIVER_ID))
        return NULL;
    return g_derived.table;
}

static bool prepare_identities(const device_profile_config_t *profile, const computed_table_t *table,
                               uint32_t ids[COMPUTED_OUTPUT_LIMIT])
{
    const computed_profile_t request = {profile, table, COMPUTED_WINDOW_BUDGET, true};
    computed_graph_t graph;
    if (config_validate_service_prepare_graph(&request, &graph, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
    memset(ids, 0, sizeof(g_derived.identities));
    for (unsigned i = 0; i < graph.count; ++i)
        ids[graph.routes[i].definition] = graph.routes[i].identity;
    return true;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* Reconstruct from the committed profile, including on the first boot
 * after promotion. Hash only source fields, never padding or periods. */
static uint32_t history_source_locked(const char *id)
{
    const device_profile_config_t *cfg = &g_running_config;
    for (size_t i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
    {
        const config_channel_definition_t *c = &cfg->channels[i];
        if (!c->in_use || strncmp(id, c->id, sizeof(c->id)))
            continue;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (c->driver_id == COMPUTED_DRIVER_ID && c->source_index < COMPUTED_OUTPUT_LIMIT)
            return g_derived.identities[c->source_index];
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        if (mapped_driver(c->driver_id))
            return mapping_hash(cfg, c);
#endif
    }
    return 0;
}

uint32_t config_service_history_source(const char *id)
{
    taskENTER_CRITICAL();
    const uint32_t source = id && g_config_state ? history_source_locked(id) : 0;
    taskEXIT_CRITICAL();
    return source;
}

telemetry_channel_runtime_t *config_service_rollback_samples(void)
{
    return g_config_state->persisted.rollback_samples;
}

#endif

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
bool config_service_transaction_active(void)
{
    taskENTER_CRITICAL();
    const bool active = g_transaction_active;
    taskEXIT_CRITICAL();
    return active;
}
#endif

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* The existing Modbus mapping hash and scalar fields use RP2 little endian. */
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "computed source encoding");

static uint32_t mix_text(uint32_t hash, const char *text)
{
    const uint8_t length = (uint8_t)strlen(text); /* bounded ID or unit checked by the graph compiler */
    return mix_source(mix_source(hash, &length, 1), text, length);
}

uint32_t config_service_computed_identity(const device_profile_config_t *profile, unsigned slot,
                                         const computed_record_t *record, const uint32_t inputs[2])
{
    const config_channel_definition_t *c = &profile->channels[slot];
    uint32_t hash = mix_text(mix_source(2166136261u, "CMP4", 4), c->id);
    hash = mix_text(hash, c->unit);
    hash = mix_source(hash, &c->value_type, 1);
    hash = mix_source(hash, &c->settings.sample_period_ms, sizeof(uint32_t));
    if (record)
    {
        hash = mix_source(hash, &record->op, 1);
        hash = mix_source(hash, &record->window, 1);
        hash = mix_source(hash, &record->a, sizeof(double));
        hash = mix_source(hash, &record->b, sizeof(double));
        hash = mix_source(hash, inputs, record->arity * sizeof(uint32_t));
    }
    else
    {
        const uint8_t source[] = {c->driver_id, c->source_index, c->source_flags, c->kind};
        hash = mix_source(hash, source, sizeof(source));
        hash = mix_source(hash, &c->settings.scale, sizeof(double));
        hash = mix_source(hash, &c->settings.offset, sizeof(double));
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        if (mapped_driver(c->driver_id))
        {
            const uint32_t mapping = mapping_hash(profile, c);
            hash = mix_source(hash, &mapping, sizeof(mapping));
        }
#endif
    }
    return hash ? hash : 1u;
}
#endif

/**
 * @brief Attempts to acquire the single-flight apply-transaction lock.
 * @return true if `g_transaction_active` was false and is now claimed by the
 * caller; false if another apply-style transaction is already in progress.
 * @note Synchronized with `taskENTER_CRITICAL()`/`taskEXIT_CRITICAL()`.
 */
static bool config_service_begin_transaction(void)
{
    bool acquired = false;
    taskENTER_CRITICAL();
    if (!g_transaction_active)
    {
        g_transaction_active = true;
        acquired = true;
    }
    taskEXIT_CRITICAL();
    return acquired;
}

/**
 * @brief Releases the single-flight apply-transaction lock.
 * @note Synchronized with `taskENTER_CRITICAL()`/`taskEXIT_CRITICAL()`.
 */
static void config_service_end_transaction(void)
{
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    sensor_manager_finish_graph();
#endif
    taskENTER_CRITICAL();
    g_transaction_active = false;
    taskEXIT_CRITICAL();
}

/**
 * @brief T7: finds every channel present (`in_use`) in @p previous_config
 * that is either absent from @p new_config or present there with a
 * different `driver_id`/`value_type`, and clears its history/alarm state.
 *
 * Per docs/releases/v0.5.0.md scope decision 7, deletion and modification
 * (same `channel_id`, different driver/value type) are treated identically
 * -- as delete+recreate -- and a channel whose only change is some other
 * field (e.g. sample period) is left untouched. Comparison is by
 * `channel_id` string, never array index: index does not identify a
 * channel across a reconfiguration (channels can be reordered).
 *
 * @param new_config The just-committed configuration.
 * @param previous_config The running configuration @p new_config replaced.
 */
static void config_service_clear_stale_channel_state(const device_profile_config_t *new_config,
                                                      const device_profile_config_t *previous_config)
{
    for (size_t prev_index = 0u; prev_index < PLATFORM_CHANNEL_LIMIT; ++prev_index)
    {
        const config_channel_definition_t *prev_channel = &previous_config->channels[prev_index];
        const config_channel_definition_t *matched = NULL;

        if (!prev_channel->in_use || prev_channel->id[0] == '\0')
        {
            continue;
        }

        for (size_t new_index = 0u; new_index < PLATFORM_CHANNEL_LIMIT; ++new_index)
        {
            const config_channel_definition_t *new_channel = &new_config->channels[new_index];

            if (new_channel->in_use &&
                strncmp(new_channel->id, prev_channel->id, sizeof(new_channel->id)) == 0)
            {
                matched = new_channel;
                break;
            }
        }

        if (matched == NULL || matched->driver_id != prev_channel->driver_id ||
            matched->value_type != prev_channel->value_type
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
            || (mapped_driver(matched->driver_id) &&
                mapping_hash(new_config, matched) != mapping_hash(previous_config, prev_channel))
#endif
        )
        {
            (void)history_service_clear_channel(prev_channel->id);
            (void)alarm_service_clear_channel(prev_channel->id);
        }
    }
}

/**
 * @brief Commit-step extension point (v0.5.0 T4): invoked synchronously
 * immediately after a transaction's Flash commit succeeded and the RAM
 * running configuration has been updated, still inside the transaction
 * lock, before the transaction's caller regains control.
 *
 * Per docs/releases/v0.5.0.md's "Architecture and public-contract rules",
 * two actions run here, in this exact order:
 *   1. T7: an explicit per-channel history/alarm clear
 *      (`history_service_clear_channel()`/`alarm_service_clear_channel()`,
 *      via config_service_clear_stale_channel_state()) for every channel
 *      deleted or modified (same `channel_id`, different driver/value_type)
 *      between @p previous_config and @p new_config. Runs immediately above
 *      the restart callback below -- not after it -- so no live server ever
 *      serves the old namespace against already-cleared history/alarm
 *      state.
 *   2. T6 (this function): unconditionally invokes the registered restart
 *      callback (`config_service_set_restart_callback()`), passing both
 *      configs. `config_service` does not itself decide whether a rebuild
 *      is warranted -- see `config_service_restart_fn`'s doc comment --
 *      the callback (`opcua_model`'s `model_config_requires_server_reboot()`
 *      consumer) makes that call and, if the answer is yes, performs (or
 *      arms) a synchronous, controlled full OPC UA server restart.
 * Both must run synchronously and in this order before this function (and
 * therefore config_service_apply()/config_service_replace_and_save())
 * returns to its own caller.
 *
 * @param new_config The just-committed configuration, now `g_running_config`.
 * @param previous_config The running configuration @p new_config replaced.
 */
static void config_service_run_commit_extensions(const device_profile_config_t *new_config,
                                                  const device_profile_config_t *previous_config)
{
    config_service_restart_fn restart_callback;

    taskENTER_CRITICAL();
    restart_callback = g_restart_callback;
    taskEXIT_CRITICAL();

    config_service_clear_stale_channel_state(new_config, previous_config);

    if (restart_callback != NULL)
    {
        restart_callback(new_config, previous_config);
    }
}

static bool config_service_is_valid_timezone_offset_minutes(int16_t value)
{
    return value >= -720 && value <= 840;
}

/**
 * @brief Forces the last byte of a fixed-size text buffer to NUL.
 * @param text Buffer to terminate; no-op if NULL.
 * @param size Buffer capacity in bytes; no-op if 0.
 * @note Does not scan for or reject embedded NULs — only guarantees the
 * buffer is not read out-of-bounds by later string operations.
 */
static void config_service_force_terminated(char *text, size_t size)
{
    if (text == NULL || size == 0u)
    {
        return;
    }

    text[size - 1u] = '\0';
}

/**
 * @brief Overwrites `fw_revision`/`build_time`/`git_hash` in @p config with
 * the values from the compiled default profile.
 *
 * Firmware provenance belongs to the running image, not to the persisted
 * device configuration. A configuration slot may have been written by an
 * older firmware image, so this retains its other configurable fields but
 * always exposes the identity embedded in the current compiled profile.
 * Called from `config_service_normalize()`, i.e. on every normalize pass.
 * @param config Configuration to patch in place; no-op if NULL or if
 * `config_service_init()` was never given a valid `defaults` argument.
 */
static void config_service_apply_runtime_identity(device_profile_config_t *config)
{
    if (config == NULL || !g_default_config_valid)
    {
        return;
    }

    memcpy(config->fw_revision,
           g_default_config.fw_revision,
           sizeof(config->fw_revision));
    memcpy(config->build_time,
           g_default_config.build_time,
           sizeof(config->build_time));
    memcpy(config->git_hash,
           g_default_config.git_hash,
           sizeof(config->git_hash));
}

bool config_service_location_path_is_valid(const char *value)
{
    size_t depth = 0u;
    size_t segment_length = 0u;

    if (value == NULL)
    {
        return false;
    }
    if (value[0] == '\0')
    {
        return true;
    }

    for (const unsigned char *cursor = (const unsigned char *)value;
         *cursor != '\0';
         ++cursor)
    {
        if (*cursor < 0x20u || *cursor == 0x7fu)
        {
            return false;
        }
        if (*cursor == (unsigned char)'/')
        {
            if (segment_length == 0u)
            {
                return false;
            }
            depth++;
            if (depth >= CONFIG_SERVICE_LOCATION_MAX_DEPTH)
            {
                return false;
            }
            segment_length = 0u;
            continue;
        }

        segment_length++;
        if (segment_length > CONFIG_SERVICE_LOCATION_SEGMENT_MAX_LEN)
        {
            return false;
        }
    }

    return segment_length > 0u;
}

static bool config_service_ipv4_is_zero(const uint8_t address[4])
{
    return address == NULL ||
           (address[0] == 0u && address[1] == 0u && address[2] == 0u && address[3] == 0u);
}

/**
 * @brief Forces NUL-termination on every fixed-size text field of @p config.
 * @param config Configuration to patch in place; no-op if NULL.
 * @note Does not validate content, only bounds; called at the start of
 * `config_service_normalize()`.
 */
static void config_service_normalize_text_fields(device_profile_config_t *config)
{
    if (config == NULL)
    {
        return;
    }

    config_service_force_terminated(config->manufacturer, sizeof(config->manufacturer));
    config_service_force_terminated(config->model, sizeof(config->model));
    config_service_force_terminated(config->serial_number, sizeof(config->serial_number));
    config_service_force_terminated(config->hw_revision, sizeof(config->hw_revision));
    config_service_force_terminated(config->fw_revision, sizeof(config->fw_revision));
    config_service_force_terminated(config->build_time, sizeof(config->build_time));
    config_service_force_terminated(config->git_hash, sizeof(config->git_hash));
    config_service_force_terminated(config->device_name, sizeof(config->device_name));
    config_service_force_terminated(config->opcua_hostname, sizeof(config->opcua_hostname));
    config_service_force_terminated(config->ntp_server, sizeof(config->ntp_server));
    config_service_force_terminated(config->mqtt_broker_url, sizeof(config->mqtt_broker_url));
    config_service_force_terminated(config->mqtt_topic_root, sizeof(config->mqtt_topic_root));
    config_service_force_terminated(config->product_instance_uri, sizeof(config->product_instance_uri));
    config_service_force_terminated(config->asset_id, sizeof(config->asset_id));
    config_service_force_terminated(config->location, sizeof(config->location));
    config_service_force_terminated(config->asset_class, sizeof(config->asset_class));
    config_service_force_terminated(config->hierarchical_location_path,
                                    sizeof(config->hierarchical_location_path));
    config_service_force_terminated(config->operational_location_path,
                                    sizeof(config->operational_location_path));
}

static void normalize_sample_settings(config_channel_definition_t *channel, bool analog_source)
{
    if (channel->settings.sample_period_ms == 0u)
    {
        channel->settings.sample_period_ms = 1000u;
    }

    if (channel->settings.publish_period_ms == 0u)
    {
        channel->settings.publish_period_ms = channel->settings.sample_period_ms;
    }

    if (channel->settings.history_interval_ms == 0u)
    {
        channel->settings.history_interval_ms = channel->settings.sample_period_ms;
    }

    if (channel->settings.scale == 0.0 && analog_source)
    {
        channel->settings.scale = 1.0;
    }

    if (!analog_source)
    {
        channel->settings.scale = 1.0;
        channel->settings.offset = 0.0;
        channel->has_minimum = 0u;
        channel->has_maximum = 0u;
    }

    if (channel->settings.critical_threshold < channel->settings.warning_threshold)
    {
        channel->settings.critical_threshold = channel->settings.warning_threshold;
    }

    /* Symmetric low-side clamp: low-low must be at or below low, mirroring
     * the existing critical/warning clamp above. */
    if (channel->settings.low_low_threshold > channel->settings.low_threshold)
    {
        channel->settings.low_low_threshold = channel->settings.low_threshold;
    }

    if (channel->settings.alarm_hysteresis < 0.0)
    {
        channel->settings.alarm_hysteresis = 0.0;
    }

    if (!channel->settings.enabled)
    {
        channel->flags &= ~TELEMETRY_CHANNEL_FLAG_ENABLED;
    }
}

/**
 * @brief Normalizes and defaults a single channel slot in place.
 *
 * Behavior:
 * - `in_use == 0` zeroes the entire slot and returns.
 * - Unknown `driver_id` (not found in `driver_catalog`), or a driver-refused
 *   `source_index`/`source_flags` combination, leaves the slot otherwise
 *   untouched (aside from text termination) so downstream validation can
 *   reject it explicitly.
 * - `flags == 0` (a never-configured slot) adopts the driver's default
 *   kind/value-type/flags; a non-zero `flags` is left as-is so an explicit
 *   invalid/unsupported value set by a caller is never silently coerced —
 *   validation must reject it instead.
 * - Empty id/name/description/unit are filled with generated defaults
 *   (`channel.<n>`, `Channel<n>`, etc.) or the driver's default unit.
 * - Zero sample/publish/history periods default to 1000 ms (publish/history
 *   further default to the sample period).
 * - Non-analog sources force `scale = 1.0`, `offset = 0.0`, and clear
 *   `has_minimum`/`has_maximum`.
 * - `critical_threshold` is clamped up to at least `warning_threshold`;
 *   symmetrically, `low_low_threshold` is clamped down to at most
 *   `low_threshold`. `alarm_hysteresis` is clamped to `>= 0.0`.
 * - `settings.enabled == false` clears `TELEMETRY_CHANNEL_FLAG_ENABLED` in
 *   `flags`.
 *
 * @param channel Channel slot to normalize in place; no-op if NULL.
 * @param index Zero-based slot index, used only to generate default
 * id/name/description text.
 */
static void config_service_normalize_channel(config_channel_definition_t *channel, size_t index)
{
    const driver_catalog_entry_t *driver = NULL;
    const bool analog_source = channel != NULL &&
                               (driver = driver_catalog_get_by_id(channel->driver_id)) != NULL &&
                               driver->analog;

    if (channel == NULL)
    {
        return;
    }

    config_service_force_terminated(channel->id, sizeof(channel->id));
    config_service_force_terminated(channel->name, sizeof(channel->name));
    config_service_force_terminated(channel->description, sizeof(channel->description));
    config_service_force_terminated(channel->unit, sizeof(channel->unit));

    if (channel->in_use == 0u)
    {
        memset(channel, 0, sizeof(*channel));
        return;
    }

    if (driver == NULL)
    {
        return;
    }

    if (driver->validate_source != NULL && !driver->validate_source(channel->source_index, channel->source_flags))
    {
        return;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* An explicit disabled definition has zero flags. It is not a request
     * for legacy driver defaults or a 1 s minimum period. */
    if (channel->driver_id == COMPUTED_DRIVER_ID)
        return;
#endif
    if (channel->flags == 0u)
    {
        channel->kind = (uint8_t)driver->default_kind;
        channel->value_type = (uint8_t)driver->default_value_type;
        channel->flags = driver->default_flags;
    }
    else
    {
        /* Preserve explicit invalid/unsupported values for validation.  They
         * must never be silently coerced to a driver's default type. */
    }

    if (channel->id[0] == '\0')
    {
        (void)snprintf(channel->id, sizeof(channel->id), "channel.%u", (unsigned)(index + 1u));
    }

    if (channel->name[0] == '\0')
    {
        (void)snprintf(channel->name, sizeof(channel->name), "Channel%u", (unsigned)(index + 1u));
    }

    if (channel->description[0] == '\0')
    {
        (void)snprintf(channel->description, sizeof(channel->description), "Configurable telemetry channel %u", (unsigned)(index + 1u));
    }

    if (channel->unit[0] == '\0' && driver->default_unit != NULL)
    {
        strncpy(channel->unit, driver->default_unit, sizeof(channel->unit));
        channel->unit[sizeof(channel->unit) - 1u] = '\0';
    }

    normalize_sample_settings(channel, analog_source);

}

/**
 * @brief Fills an empty `serial_number` from the RP2350's factory-programmed
 * unique board ID, hex-encoded.
 * @param config Configuration to patch in place; no-op if NULL or if
 * `serial_number` is already non-empty.
 * @note Reads hardware identity via `pico_get_unique_board_id()`.
 */
static void config_service_populate_serial_number(device_profile_config_t *config)
{
    pico_unique_board_id_t board_id;
    size_t offset = 0;

    if (config == NULL || config->serial_number[0] != '\0')
    {
        return;
    }

    pico_get_unique_board_id(&board_id);

    for (size_t index = 0; index < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; ++index)
    {
        if ((offset + 2u) >= sizeof(config->serial_number))
        {
            break;
        }

        offset += (size_t)snprintf(&config->serial_number[offset],
                                   sizeof(config->serial_number) - offset,
                                   "%02X",
                                   board_id.id[index]);
    }
}

/**
 * @brief Fills an empty `product_instance_uri` as `urn:rp2-opcua:<serial>`
 * (or `...:device` if no serial number is set).
 * @param config Configuration to patch in place; no-op if NULL or if
 * `product_instance_uri` is already non-empty.
 * @note Must run after `config_service_populate_serial_number()` in the same
 * normalize pass to pick up a freshly generated serial number.
 */
static void config_service_populate_product_instance_uri(device_profile_config_t *config)
{
    if (config == NULL || config->product_instance_uri[0] != '\0')
    {
        return;
    }

    (void)snprintf(config->product_instance_uri,
                   sizeof(config->product_instance_uri),
                   "urn:rp2-opcua:%s",
                   config->serial_number[0] != '\0' ? config->serial_number : "device");
    config->product_instance_uri[sizeof(config->product_instance_uri) - 1u] = '\0';
}

static void normalize_network_settings(device_profile_config_t *config)
{
    if (config->opcua_port == 0u)
    {
        config->opcua_port = 4840u;
    }

    if (config->network_mode != NETWORK_MODE_DHCP && config->network_mode != NETWORK_MODE_STATIC)
    {
        config->network_mode = NETWORK_MODE_DHCP;
    }

    if (config_service_ipv4_is_zero(config->static_netmask))
    {
        config->static_netmask[0] = 255u;
        config->static_netmask[1] = 255u;
        config->static_netmask[2] = 255u;
        config->static_netmask[3] = 0u;
    }

    if (config_service_ipv4_is_zero(config->static_dns))
    {
        config->static_dns[0] = 8u;
        config->static_dns[1] = 8u;
        config->static_dns[2] = 8u;
        config->static_dns[3] = 8u;
    }

    if (config->device_name[0] == '\0' && config->opcua_hostname[0] != '\0')
    {
        strncpy(config->device_name, config->opcua_hostname, sizeof(config->device_name));
        config->device_name[sizeof(config->device_name) - 1] = '\0';
    }

    if (config->opcua_hostname[0] == '\0' && config->device_name[0] != '\0')
    {
        strncpy(config->opcua_hostname, config->device_name, sizeof(config->opcua_hostname));
        config->opcua_hostname[sizeof(config->opcua_hostname) - 1] = '\0';
    }

    if (config->ntp_server[0] == '\0')
    {
        strncpy(config->ntp_server, "pool.ntp.org", sizeof(config->ntp_server));
        config->ntp_server[sizeof(config->ntp_server) - 1] = '\0';
    }

    if (config->mqtt_broker_url[0] == '\0')
    {
        strncpy(config->mqtt_broker_url, "opc.mqtt://127.0.0.1:1883", sizeof(config->mqtt_broker_url));
        config->mqtt_broker_url[sizeof(config->mqtt_broker_url) - 1] = '\0';
    }

    if (config->mqtt_topic_root[0] == '\0')
    {
        (void)snprintf(config->mqtt_topic_root,
                       sizeof(config->mqtt_topic_root),
                       "devices/%s",
                       config->opcua_hostname[0] != '\0' ? config->opcua_hostname : "device");
        config->mqtt_topic_root[sizeof(config->mqtt_topic_root) - 1] = '\0';
    }
}

/**
 * @brief Full normalization pass applied to every configuration candidate
 * before it can be validated/activated/persisted.
 *
 * Order: NUL-terminate text fields -> clamp timezone/port/network-mode to
 * valid defaults -> default static netmask/DNS if zero -> mirror
 * device_name/opcua_hostname when only one is set -> default NTP/MQTT
 * broker/topic -> normalize every channel slot
 * (`config_service_normalize_channel()`) -> populate serial number and
 * product instance URI -> validate/mirror the two location-path fields
 * against the legacy `location` field -> reapply runtime firmware identity
 * (`config_service_apply_runtime_identity()`, always last so nothing above
 * can override it).
 *
 * @param config Configuration to normalize in place; no-op if NULL.
 * @note Pure in-memory transform — never touches Flash or hardware other
 * than reading the unique board ID via
 * `config_service_populate_serial_number()`.
 */
static void config_service_normalize(device_profile_config_t *config)
{
    if (config == NULL)
    {
        return;
    }

    config_service_normalize_text_fields(config);

    if (!config_service_is_valid_timezone_offset_minutes(config->timezone_offset_minutes))
    {
        config->timezone_offset_minutes = 0;
    }

    normalize_network_settings(config);

    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        config_service_normalize_channel(&config->channels[index], index);
    }

    config_service_populate_serial_number(config);
    config_service_populate_product_instance_uri(config);

    if (!config_service_location_path_is_valid(config->hierarchical_location_path))
    {
        config->hierarchical_location_path[0] = '\0';
    }
    if (!config_service_location_path_is_valid(config->operational_location_path))
    {
        config->operational_location_path[0] = '\0';
    }
    if (config->hierarchical_location_path[0] == '\0' &&
        config->location[0] != '\0' &&
        config_service_location_path_is_valid(config->location))
    {
        strncpy(config->hierarchical_location_path,
                config->location,
                sizeof(config->hierarchical_location_path));
        config->hierarchical_location_path[sizeof(config->hierarchical_location_path) - 1u] = '\0';
    }
    if (config->location[0] == '\0' && config->hierarchical_location_path[0] != '\0')
    {
        strncpy(config->location, config->hierarchical_location_path, sizeof(config->location));
        config->location[sizeof(config->location) - 1u] = '\0';
    }

    config_service_apply_runtime_identity(config);
}

static bool config_service_reset_state(const device_profile_config_t *defaults)
{
#if defined(RP2_BOARD_PSRAM_CS_PIN)
    if (g_config_state == NULL)
    {
        if (!psram_allocator_is_ready())
        {
            return false;
        }
        g_config_state = (config_service_state_t *)psram_calloc(1u, sizeof(*g_config_state));
        if (g_config_state == NULL)
        {
            return false;
        }
    }
#else
    g_config_state = &g_config_state_fallback;
#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_service_definitions(&g_running_config))
        psram_free(g_derived.table);
#endif
    memset(g_config_state, 0, sizeof(*g_config_state));
    memset(&g_running_config, 0, sizeof(g_running_config));
    memset(&g_staged_config, 0, sizeof(g_staged_config));
    memset(&g_default_config, 0, sizeof(g_default_config));
    g_default_config_valid = false;
    g_running_revision = 1u;
    g_staged_revision = 1u;
    g_runtime_apply_callback = NULL;
    g_restart_callback = NULL;
    g_transaction_active = false;

    if (defaults != NULL)
    {
        g_running_config = *defaults;
        g_staged_config = *defaults;
        g_default_config = *defaults;
        g_default_config_valid = true;
    }

    return true;
}

#if !RP2_BENCHMARK_PROFILE_ENABLED
static bool load_validated_profile(config_store_record_info_t *info, bool *requires_migration)
{
    size_t size = 0u;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_store_get_active_info(info) && info->schema_version == CONFIG_STORE_SCHEMA_VERSION_COMPUTED)
    {
        uint8_t *wire = psram_calloc(1, COMPUTED_WIRE_BYTES);
        computed_table_t *table = psram_calloc(1, sizeof(*table));
        const bool ok = wire && table &&
            config_store_load_active(wire, COMPUTED_WIRE_BYTES, &size, info) &&
            info->payload_format == CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY &&
            computed_profile_decode(wire, size, &g_running_config, table) &&
            prepare_identities(&g_running_config, table, g_derived.identities);
        if (wire)
            psram_free(wire);
        if (!ok && table)
            psram_free(table);
        g_derived.table = ok ? table : NULL;
        return ok;
    }
#endif
    memset(g_persisted_payload, 0, sizeof(g_persisted_payload));
    const bool valid = config_store_load_active(g_persisted_payload, sizeof(g_persisted_payload), &size, info) &&
           info->payload_format == CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY &&
           config_compat_decode_versioned(info->schema_version, g_persisted_payload, size,
                                          &g_running_config, requires_migration) &&
           config_validate_service_validate_saved(&g_running_config) ==
               CONFIG_VALIDATE_RESULT_OK;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* Even a rejected legacy record may have copied driver 13 into RUNNING.
     * Retire the raw union member before any reset can consult its handles. */
    g_derived.table = NULL;
#endif
    return valid;
}

/* Only EMPTY permits seeding compiled defaults. Never overwrite evidence
 * of an interrupted recovery, corrupt record or incompatible schema. */
static bool recover_boot_profile(bool *save_after_normalization)
{
    const config_transaction_recovery_state_t state = config_store_get_recovery_state();
    if (state == CONFIG_TXN_RECOVERY_FATAL || state == CONFIG_TXN_RECOVERY_INDETERMINATE)
        return false;

    /* STAGED was never committed. An unconfirmed OTA boot must leave all
     * persistent state untouched, including STAGED and LAST_KNOWN_GOOD. */
    if (!ota_boot_window_is_unconfirmed())
        (void)config_store_discard_staged();

    config_store_record_info_t info = {0};
    bool requires_migration = false;
    if (!load_validated_profile(&info, &requires_migration))
    {
        if (state != CONFIG_TXN_RECOVERY_EMPTY ||
            (ota_boot_window_is_unconfirmed() && !g_default_config_valid))
            return false;
        *save_after_normalization = g_default_config_valid;
        return true;
    }

    /* Promote the selected fallback only after decoding and validating it. */
    if (!ota_boot_window_is_unconfirmed() && state == CONFIG_TXN_RECOVERY_FALLBACK_REQUIRED &&
        !config_store_recover_fallback_to_last_known_good(NULL))
        return false;
    g_staged_config = g_running_config;
    g_running_revision = info.generation > 0u ? info.generation : 1u;
    g_staged_revision = g_running_revision;
    *save_after_normalization = requires_migration;
    return true;
}
#endif

bool config_service_init(const device_profile_config_t *defaults)
{
    if (!config_service_reset_state(defaults))
        return false;

#if RP2_BENCHMARK_PROFILE_ENABLED
    /* A benchmark image is intentionally independent of Flash configuration:
     * construct its declared workload in the service-owned allocations before
     * any normalize/activation path can observe it. */
    if (!g_default_config_valid ||
        benchmark_profile_build(&g_running_config, PLATFORM_CHANNEL_LIMIT) !=
            BENCHMARK_PROFILE_BUILD_OK ||
        benchmark_profile_build(&g_staged_config, PLATFORM_CHANNEL_LIMIT) !=
            BENCHMARK_PROFILE_BUILD_OK ||
        benchmark_profile_build(&g_default_config, PLATFORM_CHANNEL_LIMIT) !=
            BENCHMARK_PROFILE_BUILD_OK)
    {
        return false;
    }
#else
    bool save_after_normalization = false;
    if (!recover_boot_profile(&save_after_normalization))
        return false;
#endif

    config_service_normalize(&g_running_config);
    config_service_normalize(&g_staged_config);
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    g_acquisition_revision = g_running_revision;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_service_definitions(&g_running_config))
    {
        if (!prepare_identities(&g_running_config, g_derived.table, g_derived.identities))
            return false;
    }
    else
#endif
    if (config_profile_schema(&g_running_config) != CONFIG_STORE_SCHEMA_VERSION_CURRENT &&
        config_validate_service_validate_saved(&g_running_config) != CONFIG_VALIDATE_RESULT_OK)
        return false;
#endif
    if (g_default_config_valid)
    {
        config_service_normalize(&g_default_config);
    }

#if !RP2_BENCHMARK_PROFILE_ENABLED
    /* Both migration and first-boot seeding are best effort. A failed
     * migration leaves the source slot intact. Before a real transaction
     * config_service_ensure_running_persisted() retries a missing seed. */
    if (save_after_normalization && !ota_boot_window_is_unconfirmed())
    {
        (void)config_store_save_payload(&g_running_config,
                                        config_profile_size(&g_running_config),
                                        CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                        config_profile_schema(&g_running_config),
                                        NULL);
    }
#endif
    return true;
}

void config_service_set_runtime_apply_callback(config_service_runtime_apply_fn callback)
{
    taskENTER_CRITICAL();
    g_runtime_apply_callback = callback;
    taskEXIT_CRITICAL();
}

void config_service_set_restart_callback(config_service_restart_fn callback)
{
    taskENTER_CRITICAL();
    g_restart_callback = callback;
    taskEXIT_CRITICAL();
}

const device_profile_config_t *config_service_get(void)
{
    return &g_running_config;
}

const device_profile_config_t *config_service_get_staged(void)
{
    return &g_staged_config;
}

bool config_service_reset_to_defaults(void)
{
#if RP2_BENCHMARK_PROFILE_ENABLED
    return false;
#else
    if (ota_boot_window_is_unconfirmed() || !g_default_config_valid)
    {
        return false;
    }

    taskENTER_CRITICAL();
    g_staged_config = g_default_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
#endif
}

/* Guards a gap in config_service_init()'s own first-boot persist (see its
 * doc comment): that persist is necessarily best-effort -- init() cannot
 * fail the entire boot over one transient Flash write -- so it can leave
 * Flash RUNNING uncommitted if that one write happened to fail. Without
 * this guard, the first real transaction after such a failure would commit
 * normally, but config_transaction_backend_commit()'s promote-RUNNING-to-
 * LAST_KNOWN_GOOD step would still have nothing to promote (RUNNING was
 * never committed), leaving LAST_KNOWN_GOOD empty exactly as if the
 * init()-time fix had never existed. Retried on every apply-style call
 * until it succeeds, rather than trusting a one-shot in-RAM flag that would
 * go stale after a single failed write and never retry; cheap on the common
 * path once RUNNING is committed (config_store_get_active_info() is a
 * metadata-only read, no Flash write).
 * @param current_running Snapshot of the configuration to persist as the
 * baseline if RUNNING is not already committed -- the caller's own
 * unmodified `previous_running`, never the candidate being applied. */
static bool config_service_ensure_running_persisted(const device_profile_config_t *current_running)
{
    if (config_store_get_active_info(NULL))
    {
        return true;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (computed_profile_uses(current_running, COMPUTED_DRIVER_ID))
        return false;
#endif
    return config_store_save_payload(current_running,
                                     config_profile_size(current_running),
                                     CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                     config_profile_schema(current_running),
                                     NULL);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
static bool apply_existing_graph(device_profile_config_t *normalized);

static bool save_existing_graph(const device_profile_config_t *profile)
{
    uint8_t *wire = psram_calloc(1, COMPUTED_WIRE_BYTES);
    const bool ok = wire && computed_profile_encode(profile, g_derived.table, wire, COMPUTED_WIRE_BYTES) &&
        computed_profile_fits(profile, g_derived.table) &&
        config_store_save_payload(wire, COMPUTED_WIRE_BYTES, CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                  CONFIG_STORE_SCHEMA_VERSION_COMPUTED, NULL);
    if (wire)
        psram_free(wire);
    return ok;
}
#endif

bool config_service_apply(void)
{
    device_profile_config_t normalized_config;
    device_profile_config_t previous_running;
    config_service_runtime_apply_fn runtime_apply;
    uint32_t candidate_revision;
    uint32_t previous_revision;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() ||
        !config_service_begin_transaction())
    {
        return false;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_service_definitions(&g_staged_config))
    {
        const bool ok = apply_existing_graph(&normalized_config);
        config_service_end_transaction();
        return ok;
    }
#endif
    taskENTER_CRITICAL();
    normalized_config = g_staged_config;
    runtime_apply = g_runtime_apply_callback;
    previous_running = g_running_config;
    previous_revision = config_service_get_acquisition_revision();
    candidate_revision = g_running_revision + 1u;
    taskEXIT_CRITICAL();

    config_service_normalize(&normalized_config);

    if (config_validate_service_validate_candidate(&normalized_config, NULL, 0u) !=
        CONFIG_VALIDATE_RESULT_OK)
    {
        config_service_end_transaction();
        return false;
    }

    if (!config_service_ensure_running_persisted(&previous_running))
    {
        config_service_end_transaction();
        return false;
    }

    /* v0.5.0 T4 frozen order: persist staged -> stop/activate/verify (one
     * call into the registered runtime-apply callback) -> commit/rollback.
     * The old activate-before-persist order must not survive this release. */
    if (!config_store_stage_payload(&normalized_config,
                                    config_profile_size(&normalized_config),
                                    CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                    config_profile_schema(&normalized_config),
                                    NULL))
    {
        config_service_end_transaction();
        return false;
    }

    /* Stop affected drivers, start/verify the candidate, and publish the
     * channel-registry generation -- all inside the one runtime-apply call
     * (sensor_manager_activate_config() as of T4). Its own internal rollback
     * already restarts the previous drivers on any failure here, including
     * a failed verify, so nothing further is needed on this path beyond
     * discarding the now-orphaned staged Flash record. */
    if (runtime_apply != NULL && !runtime_apply(&normalized_config, candidate_revision))
    {
        (void)config_store_discard_staged();
        config_service_end_transaction();
        return false;
    }

    if (!config_store_commit_staged(NULL))
    {
        (void)config_store_discard_staged();
        if (runtime_apply != NULL)
        {
            /* Best-effort: the candidate is live but Flash could not be made
             * durable for it -- restore the previous drivers so running
             * hardware state matches what Flash will report on reboot. */
            (void)runtime_apply(&previous_running, previous_revision);
        }
        config_service_end_transaction();
        return false;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    computed_table_t *old_table = config_service_definitions(&g_running_config) ? g_derived.table : NULL;
#endif
    taskENTER_CRITICAL();
    g_running_config = normalized_config;
    g_running_revision = candidate_revision;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    g_acquisition_revision = g_running_revision;
#endif
    taskEXIT_CRITICAL();

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (old_table)
        psram_free(old_table);
#endif
    config_service_run_commit_extensions(&normalized_config, &previous_running);

    config_service_end_transaction();
    return true;
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
static config_service_rollback_result_t rollback_graph_profile(void);
#else
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
static bool validate_rollback_target(device_profile_config_t *target)
{
    size_t size = 0;
    config_store_record_info_t info = {0};
    return config_store_load_last_known_good(g_persisted_payload, sizeof(g_persisted_payload), &size, &info) &&
           info.payload_format == CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY &&
           config_compat_decode_versioned(info.schema_version, g_persisted_payload, size, target, NULL) &&
           config_validate_service_validate_saved(target) == CONFIG_VALIDATE_RESULT_OK;
}
#endif

static config_service_rollback_result_t rollback_running(void)
{
    device_profile_config_t recovered_config;
    config_store_record_info_t info = {0};
    size_t payload_size = 0u;
    bool unused_requires_migration = false;
    uint32_t recovered_revision;
    config_service_runtime_apply_fn runtime_apply;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed())
    {
        return CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
    }

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    if (!validate_rollback_target(&recovered_config))
        return CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
#endif
    if (!config_store_recover_fallback_to_last_known_good(NULL))
    {
        /* Nothing usable in LAST_KNOWN_GOOD -- Flash RUNNING is untouched,
         * so there is nothing a reboot would recover into that isn't
         * already true right now. */
        return CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
    }

    /* From here on, Flash RUNNING already holds LAST_KNOWN_GOOD's bytes --
     * any failure below leaves Flash ahead of this service's own RAM state
     * and of whatever runtime_apply last activated. A caller that gets
     * CONFIG_SERVICE_ROLLBACK_FLASH_CHANGED_INCOMPLETE back should force a
     * reboot rather than continue: a fresh boot re-derives both this
     * service's RAM state and the runtime-apply layer's own state
     * (channel_manager's registry, drivers) from Flash RUNNING from
     * scratch, which reconciles the split this function cannot undo
     * in-place (there is no "put the new candidate back" path once its own
     * activation already succeeded and Flash has moved on). */
    memset(g_persisted_payload, 0, sizeof(g_persisted_payload));
    if (!config_store_load_active(g_persisted_payload,
                                  sizeof(g_persisted_payload),
                                  &payload_size,
                                  &info) ||
        info.payload_format != CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY ||
        !config_compat_decode_versioned(info.schema_version,
                                        g_persisted_payload,
                                        payload_size,
                                        &recovered_config,
                                        &unused_requires_migration) ||
        config_validate_service_validate_saved(&recovered_config) !=
            CONFIG_VALIDATE_RESULT_OK)
    {
        return CONFIG_SERVICE_ROLLBACK_FLASH_CHANGED_INCOMPLETE;
    }

    config_service_normalize(&recovered_config);
    recovered_revision = info.generation > 0u ? info.generation : (g_running_revision + 1u);

    taskENTER_CRITICAL();
    runtime_apply = g_runtime_apply_callback;
    taskEXIT_CRITICAL();

    /* Flash RUNNING and g_running_config were already committed to the *new*
     * (now-failed) candidate by the config_service_apply() that triggered the
     * restart this is recovering from -- so runtime_apply's own state
     * (channel_manager's live registry, active drivers) is still on that new
     * candidate too, and must be brought back to the recovered configuration
     * the same way config_service_apply() would activate any other
     * candidate. Skipping this and only touching config_service's own state
     * would rebuild the address space from a mixture: recovered device-level
     * fields plus still-new channel/driver runtime state. */
    if (runtime_apply != NULL && !runtime_apply(&recovered_config, recovered_revision))
    {
        return CONFIG_SERVICE_ROLLBACK_FLASH_CHANGED_INCOMPLETE;
    }

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    config_service_clear_stale_channel_state(&recovered_config, &g_running_config);
#endif
    taskENTER_CRITICAL();
    g_running_config = recovered_config;
    g_staged_config = recovered_config;
    g_running_revision = recovered_revision;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    g_acquisition_revision = g_running_revision;
#endif
    g_staged_revision = g_running_revision;
    taskEXIT_CRITICAL();

    return CONFIG_SERVICE_ROLLBACK_OK;
}

#endif

config_service_rollback_result_t config_service_rollback_running_to_last_known_good(void)
{
    if (!config_service_begin_transaction())
        return CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    const config_service_rollback_result_t result = rollback_graph_profile();
#else
    const config_service_rollback_result_t result = rollback_running();
#endif
    config_service_end_transaction();
    return result;
}

bool config_service_set_timezone_offset_minutes(int16_t value)
{
    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() ||
        !config_service_is_valid_timezone_offset_minutes(value))
    {
        return false;
    }

    taskENTER_CRITICAL();
    g_running_config.timezone_offset_minutes = value;
    g_staged_config.timezone_offset_minutes = value;
    g_running_revision++;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_set_asset_id(const char *value)
{
    device_profile_config_t persisted_config;
    size_t value_length;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() || value == NULL)
    {
        return false;
    }

    value_length = strlen(value);
    if (value_length >= CONFIG_SERVICE_ASSET_ID_MAX_LEN)
    {
        return false;
    }

    taskENTER_CRITICAL();
    persisted_config = g_running_config;
    taskEXIT_CRITICAL();
    memset(persisted_config.asset_id, 0, sizeof(persisted_config.asset_id));
    memcpy(persisted_config.asset_id, value, value_length + 1u);

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_service_definitions(&g_running_config))
    {
        if (!save_existing_graph(&persisted_config))
            return false;
    }
    else
#endif
    {
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        if (config_profile_schema(&persisted_config) != CONFIG_STORE_SCHEMA_VERSION_CURRENT &&
            config_validate_service_validate_saved(&persisted_config) != CONFIG_VALIDATE_RESULT_OK)
            return false;
#endif
        if (!config_store_save_payload(&persisted_config,
                                       config_profile_size(&persisted_config),
                                       CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                       config_profile_schema(&persisted_config),
                                       NULL))
        {
            return false;
        }

    }
    taskENTER_CRITICAL();
    memset(g_running_config.asset_id, 0, sizeof(g_running_config.asset_id));
    memset(g_staged_config.asset_id, 0, sizeof(g_staged_config.asset_id));
    memcpy(g_running_config.asset_id, value, value_length + 1u);
    memcpy(g_staged_config.asset_id, value, value_length + 1u);
    g_running_revision++;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_set_mqtt_pubsub_enabled(bool enabled)
{
    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed())
    {
        return false;
    }

    taskENTER_CRITICAL();
    g_staged_config.enable_mqtt_pubsub = enabled;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_set_location_paths(const char *hierarchical_path,
                                             const char *operational_path)
{
    device_profile_config_t updated_config;
    size_t hierarchical_length;
    size_t operational_length;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() ||
        hierarchical_path == NULL || operational_path == NULL ||
        !config_service_location_path_is_valid(hierarchical_path) ||
        !config_service_location_path_is_valid(operational_path))
    {
        return false;
    }

    hierarchical_length = strlen(hierarchical_path);
    operational_length = strlen(operational_path);
    if (hierarchical_length >= CONFIG_SERVICE_LOCATION_PATH_MAX_LEN ||
        operational_length >= CONFIG_SERVICE_LOCATION_PATH_MAX_LEN)
    {
        return false;
    }

    taskENTER_CRITICAL();
    updated_config = g_staged_config;
    taskEXIT_CRITICAL();

    memset(updated_config.hierarchical_location_path,
           0,
           sizeof(updated_config.hierarchical_location_path));
    memset(updated_config.operational_location_path,
           0,
           sizeof(updated_config.operational_location_path));
    memcpy(updated_config.hierarchical_location_path,
           hierarchical_path,
           hierarchical_length + 1u);
    memcpy(updated_config.operational_location_path,
           operational_path,
           operational_length + 1u);
    memset(updated_config.location, 0, sizeof(updated_config.location));
    strncpy(updated_config.location,
            hierarchical_path,
            sizeof(updated_config.location) - 1u);
    config_service_normalize(&updated_config);

    taskENTER_CRITICAL();
    g_staged_config = updated_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_set_identity(const device_identity_config_t *identity)
{
    device_profile_config_t updated_config;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() || identity == NULL)
    {
        return false;
    }

    taskENTER_CRITICAL();
    updated_config = g_staged_config;
    taskEXIT_CRITICAL();

    memcpy(updated_config.device_name, identity->device_name, sizeof(updated_config.device_name));
    memcpy(updated_config.opcua_hostname, identity->opcua_hostname, sizeof(updated_config.opcua_hostname));
    memcpy(updated_config.product_instance_uri, identity->product_instance_uri, sizeof(updated_config.product_instance_uri));
    memcpy(updated_config.serial_number, identity->serial_number, sizeof(updated_config.serial_number));
    memcpy(updated_config.asset_id, identity->asset_id, sizeof(updated_config.asset_id));
    memcpy(updated_config.hw_revision, identity->hw_revision, sizeof(updated_config.hw_revision));
    memcpy(updated_config.fw_revision, identity->fw_revision, sizeof(updated_config.fw_revision));
    updated_config.manufacture_date_utc = identity->manufacture_date_utc;
    updated_config.calibration_date_utc = identity->calibration_date_utc;
    memcpy(updated_config.location, identity->location, sizeof(updated_config.location));
    memcpy(updated_config.asset_class, identity->asset_class, sizeof(updated_config.asset_class));
    memset(updated_config.hierarchical_location_path,
           0,
           sizeof(updated_config.hierarchical_location_path));
    strncpy(updated_config.hierarchical_location_path,
            identity->location,
            sizeof(updated_config.hierarchical_location_path) - 1u);
    config_service_normalize(&updated_config);

    taskENTER_CRITICAL();
    g_staged_config = updated_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_set_network(const device_network_config_t *network)
{
    device_profile_config_t updated_config;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() ||
        network == NULL || network->opcua_port == 0u)
    {
        return false;
    }

    taskENTER_CRITICAL();
    updated_config = g_staged_config;
    taskEXIT_CRITICAL();

    updated_config.network_mode = network->use_dhcp ? NETWORK_MODE_DHCP : NETWORK_MODE_STATIC;
    memcpy(updated_config.mac, network->mac, sizeof(updated_config.mac));
    memcpy(updated_config.opcua_hostname, network->opcua_hostname, sizeof(updated_config.opcua_hostname));
    updated_config.opcua_port = network->opcua_port;
    memcpy(updated_config.ntp_server, network->ntp_server, sizeof(updated_config.ntp_server));
    memcpy(updated_config.static_ip, network->static_ip, sizeof(updated_config.static_ip));
    memcpy(updated_config.static_netmask, network->static_netmask, sizeof(updated_config.static_netmask));
    memcpy(updated_config.static_gateway, network->static_gateway, sizeof(updated_config.static_gateway));
    memcpy(updated_config.static_dns, network->static_dns, sizeof(updated_config.static_dns));
    config_service_normalize(&updated_config);

    taskENTER_CRITICAL();
    g_staged_config = updated_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_copy_channel(size_t index, config_channel_definition_t *out_channel)
{
    if (out_channel == NULL || index >= PLATFORM_CHANNEL_LIMIT)
    {
        return false;
    }

    taskENTER_CRITICAL();
    *out_channel = g_staged_config.channels[index];
    taskEXIT_CRITICAL();
    return true;
}

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
static bool release_binding(device_profile_config_t *config, const config_channel_definition_t *old)
{
    const unsigned k = old->source_index;
    if (k >= MODBUS_RTU_POINTS)
        return false;
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (old->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_TCP)
    {
        mb_config_t *tcp = &config->modbus_tcp;
        unsigned endpoint = tcp->points[k].endpoint;
        if (endpoint >= MB_PEERS)
            return false;
        tcp->points[k] = (mb_mapping_t){0};
        for (unsigned i = 0; i < MB_POINTS; ++i)
            if (tcp->points[i].function && tcp->points[i].endpoint == endpoint)
                return true;
        tcp->devices[endpoint] = (mb_device_t){0};
        return true;
    }
#endif
    modbus_rtu_config_t *bus = &config->modbus_rtu;
    memset(&bus->points[k], 0, sizeof(bus->points[0]));
    for (unsigned i = 0; i < MODBUS_RTU_POINTS; ++i)
        if (bus->points[i].slave)
            return true;
    memset(bus, 0, sizeof(*bus));
    return true;
}

static bool edit_channel_slot(device_profile_config_t *config, size_t index,
                              const config_channel_definition_t *channel)
{
    const config_channel_definition_t *old = &config->channels[index];
    /* A slot edit cannot create/rebind a mapping. A clear releases it. */
    if (channel->in_use && mapped_driver(channel->driver_id) &&
        (!old->in_use || old->driver_id != channel->driver_id ||
         old->source_index != channel->source_index))
        return false;
    if (old->in_use && mapped_driver(old->driver_id) &&
        (!channel->in_use || channel->driver_id != old->driver_id) && !release_binding(config, old))
        return false;
    const uint32_t old_flags = old->flags;
    config->channels[index] = *channel;
    if (!channel->in_use || !mapped_driver(channel->driver_id))
        return true;
    config_channel_definition_t *edit = &config->channels[index];
    /* The legacy slot editor omits the type and flags when disabled. */
    if (!edit->flags)
    {
        edit->value_type = TELEMETRY_CHANNEL_VALUE_DOUBLE;
        edit->kind = TELEMETRY_CHANNEL_KIND_ANALOG;
        edit->flags = old_flags;
    }
    if (edit->settings.enabled)
        edit->flags |= TELEMETRY_CHANNEL_FLAG_ENABLED;
    else
        edit->flags &= ~TELEMETRY_CHANNEL_FLAG_ENABLED;
    return true;
}
#endif

bool config_service_stage_set_channel(size_t index, const config_channel_definition_t *channel)
{
    device_profile_config_t updated_config;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() ||
        channel == NULL || index >= PLATFORM_CHANNEL_LIMIT)
    {
        return false;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* A single-slot edit cannot supply the immutable definition table. */
    if (channel->driver_id == COMPUTED_DRIVER_ID ||
        g_staged_config.channels[index].driver_id == COMPUTED_DRIVER_ID)
        return false;
#endif
    taskENTER_CRITICAL();
    updated_config = g_staged_config;
    taskEXIT_CRITICAL();

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    if (!edit_channel_slot(&updated_config, index, channel))
        return false;
    /* SetChannelConfig cannot supply the catalog type for a new local
     * slot. Resolve those defaults before validating the mixed profile. */
    const bool resolve_defaults = channel->in_use && !mapped_driver(channel->driver_id) && !channel->flags;
    if (resolve_defaults)
        config_service_normalize_channel(&updated_config.channels[index], index);
    if (config_profile_schema(&updated_config) != CONFIG_STORE_SCHEMA_VERSION_CURRENT &&
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        !computed_profile_uses(&updated_config, COMPUTED_DRIVER_ID) &&
#endif
        config_validate_service_validate_candidate(&updated_config, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
    if (!resolve_defaults)
        config_service_normalize_channel(&updated_config.channels[index], index);
#else
    updated_config.channels[index] = *channel;
    config_service_normalize_channel(&updated_config.channels[index], index);
#endif

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (config_service_definitions(&g_staged_config))
    {
        computed_graph_t graph;
        const computed_profile_t request = {&updated_config, g_derived.table, COMPUTED_WINDOW_BUDGET, false};
        if (config_validate_service_prepare_graph(&request, &graph, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
            return false;
    }
#endif
    taskENTER_CRITICAL();
    g_staged_config = updated_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();
    return true;
}

bool config_service_stage_clear_channel(size_t index)
{
    config_channel_definition_t cleared_channel = {0};
    return config_service_stage_set_channel(index, &cleared_channel);
}

static bool prepare_replacement(const device_profile_config_t *input, device_profile_config_t *normalized)
{
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    /* Do not repair invalid acquisition settings with legacy defaults. */
    if (config_profile_schema(input) != CONFIG_STORE_SCHEMA_VERSION_CURRENT &&
        config_validate_service_validate_candidate(input, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
#endif
    *normalized = *input;
    config_service_normalize(normalized);
    return config_validate_service_validate_candidate(normalized, NULL, 0u) == CONFIG_VALIDATE_RESULT_OK;
}

bool config_service_replace_and_save(const device_profile_config_t *config, bool apply_running)
{
    device_profile_config_t normalized_config;
    device_profile_config_t previous_running;
    config_service_runtime_apply_fn runtime_apply;
    uint32_t candidate_revision = 0u;
    uint32_t previous_revision = 0u;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed() || config == NULL)
    {
        return false;
    }

    if (!config_service_begin_transaction())
    {
        return false;
    }

    if (!prepare_replacement(config, &normalized_config))
    {
        config_service_end_transaction();
        return false;
    }

    taskENTER_CRITICAL();
    previous_running = g_running_config;
    previous_revision = config_service_get_acquisition_revision();
    runtime_apply = g_runtime_apply_callback;
    candidate_revision = g_running_revision + 1u;
    taskEXIT_CRITICAL();

    if (!config_service_ensure_running_persisted(&previous_running))
    {
        config_service_end_transaction();
        return false;
    }

    /* v0.5.0 T4 frozen order: persist staged -> stop/activate/verify ->
     * commit/rollback. This function's old activate-before-persist order
     * must not survive this release. */
    if (!config_store_stage_payload(&normalized_config,
                                    config_profile_size(&normalized_config),
                                    CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                    config_profile_schema(&normalized_config),
                                    NULL))
    {
        config_service_end_transaction();
        return false;
    }

    const bool activate = apply_running && runtime_apply != NULL;
    if (activate && !runtime_apply(&normalized_config, candidate_revision))
    {
        (void)config_store_discard_staged();
        /* Keep a valid but non-running candidate staged for correction/retry. */
        taskENTER_CRITICAL();
        g_staged_config = normalized_config;
        g_staged_revision++;
        taskEXIT_CRITICAL();
        config_service_end_transaction();
        return false;
    }

    if (!config_store_commit_staged(NULL))
    {
        (void)config_store_discard_staged();
        if (activate)
        {
            (void)runtime_apply(&previous_running, previous_revision);
        }
        config_service_end_transaction();
        return false;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    computed_table_t *old_table = config_service_definitions(&g_running_config) ? g_derived.table : NULL;
#endif
    taskENTER_CRITICAL();
    g_staged_config = normalized_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();

    if (apply_running)
    {
        taskENTER_CRITICAL();
        g_running_config = normalized_config;
        g_running_revision = candidate_revision;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
        g_acquisition_revision = g_running_revision;
#endif
        taskEXIT_CRITICAL();

        config_service_run_commit_extensions(&normalized_config, &previous_running);
    }
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (apply_running && old_table)
        psram_free(old_table);
#endif
    config_service_end_transaction();
    return true;
}

uint32_t config_service_get_running_revision(void)
{
    uint32_t revision = 0u;

    taskENTER_CRITICAL();
    revision = g_running_revision;
    taskEXIT_CRITICAL();
    return revision;
}

uint32_t config_service_get_staged_revision(void)
{
    uint32_t revision = 0u;

    taskENTER_CRITICAL();
    revision = g_staged_revision;
    taskEXIT_CRITICAL();
    return revision;
}

bool config_service_save(void)
{
    device_profile_config_t normalized_config;

    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed())
    {
        return false;
    }

    taskENTER_CRITICAL();
    normalized_config = g_staged_config;
    taskEXIT_CRITICAL();

    config_service_normalize(&normalized_config);
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (computed_profile_uses(&normalized_config, COMPUTED_DRIVER_ID))
        return config_service_definitions(&g_staged_config) && save_existing_graph(&normalized_config);
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    if (config_validate_service_validate_candidate(&normalized_config, NULL, 0) != CONFIG_VALIDATE_RESULT_OK)
        return false;
#endif

    taskENTER_CRITICAL();
    g_staged_config = normalized_config;
    g_staged_revision++;
    taskEXIT_CRITICAL();

    return config_store_save_payload(&normalized_config,
                                     config_profile_size(&normalized_config),
                                     CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                     config_profile_schema(&normalized_config),
                                     NULL);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* The signed path owns all reservations through the durable promotion.
 * Never point a committed slot at the caller's short-lived definition table. */
typedef struct
{
    device_profile_config_t *profile; /* Borrow the transaction owner's normalization buffer. */
    computed_table_t *table;
    computed_bank_t *bank;
    uint8_t *wire;
    uint32_t identities[COMPUTED_OUTPUT_LIMIT];
    uint32_t revision;
} graph_replacement_t;

static const config_channel_definition_t *graph_channel(const device_profile_config_t *p, const char *id)
{
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        if (p->channels[i].in_use && !strcmp(p->channels[i].id, id))
            return &p->channels[i];
    return NULL;
}

static bool same_physical_source(const device_profile_config_t *p, const config_channel_definition_t *c,
                                 const config_channel_definition_t *old)
{
    const unsigned k = c->source_index;
    if (k != old->source_index || c->source_flags != old->source_flags ||
        memcmp(&c->settings.scale, &old->settings.scale, sizeof(double)) ||
        memcmp(&c->settings.offset, &old->settings.offset, sizeof(double)))
        return false;
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (c->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_TCP)
    {
        const mb_mapping_t *m = &p->modbus_tcp.points[k];
        return !memcmp(m, &g_running_config.modbus_tcp.points[k], sizeof(*m)) &&
               !memcmp(&p->modbus_tcp.devices[m->endpoint],
                       &g_running_config.modbus_tcp.devices[m->endpoint], sizeof(mb_device_t));
    }
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (c->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_RTU)
        return !memcmp(&p->modbus_rtu, &g_running_config.modbus_rtu, offsetof(modbus_rtu_config_t, points)) &&
               !memcmp(&p->modbus_rtu.points[k], &g_running_config.modbus_rtu.points[k],
                       sizeof(p->modbus_rtu.points[k]));
#endif
    (void)p;
    return true;
}

/* Compare each reachable ID once. A 32-bit match alone cannot certify continuity. */
static bool same_dependencies(const graph_replacement_t *tx, unsigned slot)
{
    uint32_t pending = 1u << slot, seen = 0;
    while (pending)
    {
        const unsigned i = (unsigned)__builtin_ctz(pending);
        seen |= 1u << i;
        pending &= pending - 1;
        const config_channel_definition_t *c = &tx->profile->channels[i];
        const config_channel_definition_t *old = graph_channel(&g_running_config, c->id);
        if (!old || old->driver_id != c->driver_id || old->kind != c->kind ||
            old->value_type != c->value_type || strcmp(old->unit, c->unit) ||
            old->settings.sample_period_ms != c->settings.sample_period_ms)
            return false;
        if (c->driver_id != COMPUTED_DRIVER_ID)
        {
            if (!same_physical_source(tx->profile, c, old))
                return false;
            continue;
        }
        const computed_record_t *r = &tx->table->records[c->source_index];
        if (memcmp(r, &g_derived.table->records[old->source_index], sizeof(*r)))
            return false;
        for (unsigned j = 0; j < r->arity; ++j)
        {
            const config_channel_definition_t *input = graph_channel(tx->profile, r->input[j]);
            if (!input)
                return false;
            pending |= (1u << (input - tx->profile->channels)) & ~seen;
        }
    }
    return true;
}

static bool unambiguous_history(const graph_replacement_t *tx)
{
    if (!config_service_definitions(&g_running_config))
        return true;
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
    {
        const config_channel_definition_t *c = &tx->profile->channels[i];
        if (!c->in_use || c->driver_id != COMPUTED_DRIVER_ID || !tx->identities[c->source_index])
            continue;
        const config_channel_definition_t *old = graph_channel(&g_running_config, c->id);
        if (old && old->driver_id == COMPUTED_DRIVER_ID &&
            g_derived.identities[old->source_index] == tx->identities[c->source_index] &&
            !same_dependencies(tx, i))
            return false;
    }
    return true;
}

static bool reserve_graph(graph_replacement_t *tx, const device_profile_config_t *input,
                          const computed_table_t *table)
{
    tx->revision = g_running_revision + 1;
    tx->wire = psram_calloc(1, COMPUTED_WIRE_BYTES);
    tx->table = psram_calloc(1, sizeof(*table));
    if (!tx->wire || !tx->table ||
        !computed_profile_encode(input, table, tx->wire, COMPUTED_WIRE_BYTES))
        return false;
    *tx->profile = *input;
    *tx->table = *table;
    config_service_normalize(tx->profile);
    const computed_profile_t request = {tx->profile, tx->table, COMPUTED_WINDOW_BUDGET, false};
    return computed_profile_encode(tx->profile, tx->table, tx->wire, COMPUTED_WIRE_BYTES) &&
           computed_profile_fits(tx->profile, tx->table) &&
           prepare_identities(tx->profile, tx->table, tx->identities) &&
           unambiguous_history(tx) && computed_bank_create(&request, tx->revision, &tx->bank) &&
           (!g_runtime_apply_callback || sensor_manager_reserve_transports(tx->profile));
}

static void install_graph(graph_replacement_t *tx, bool rollback)
{
    /* The wire is no longer needed after promotion. Reuse its aligned
     * allocation for the previous profile during synchronous callbacks. */
    _Static_assert(sizeof(device_profile_config_t) <= COMPUTED_WIRE_BYTES, "profile backup");
    device_profile_config_t *previous = (device_profile_config_t *)tx->wire;
    *previous = g_running_config;
    computed_table_t *old = config_service_definitions(&g_running_config) ? g_derived.table : NULL;
    if (old)
    {
        for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        {
            const config_channel_definition_t *c = &previous->channels[i];
            if (!c->in_use || c->driver_id != COMPUTED_DRIVER_ID)
                continue;
            const config_channel_definition_t *next = graph_channel(tx->profile, c->id);
            /* The common commit path handles removal and driver changes. */
            if (next && next->driver_id == COMPUTED_DRIVER_ID &&
                g_derived.identities[c->source_index] != tx->identities[next->source_index])
            {
                (void)history_service_clear_channel(c->id);
                (void)alarm_service_clear_channel(c->id);
            }
        }
    }
    taskENTER_CRITICAL();
    g_running_config = g_staged_config = *tx->profile;
    g_running_revision = g_acquisition_revision = tx->revision;
    ++g_staged_revision;
    g_derived.table = tx->table;
    memcpy(g_derived.identities, tx->identities, sizeof(tx->identities));
    tx->table = NULL;
    taskEXIT_CRITICAL();
    if (old)
        psram_free(old);
    if (rollback)
        config_service_clear_stale_channel_state(&g_running_config, previous);
    else
        config_service_run_commit_extensions(&g_running_config, previous);
}

static bool promote_graph(graph_replacement_t *tx)
{
    if (!config_service_ensure_running_persisted(&g_running_config) ||
        !config_store_stage_payload(tx->wire, COMPUTED_WIRE_BYTES, CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY,
                                    CONFIG_STORE_SCHEMA_VERSION_COMPUTED, NULL))
        return false;
    if (g_runtime_apply_callback)
    {
        if (!sensor_manager_activate_reserved(tx->profile, tx->revision, tx->bank))
        {
            (void)config_store_discard_staged();
            return false;
        }
        tx->bank = NULL;
    }
    if (!config_store_commit_staged(NULL))
    {
        (void)config_store_discard_staged();
        if (g_runtime_apply_callback)
            (void)g_runtime_apply_callback(&g_running_config, g_acquisition_revision);
        return false;
    }
    install_graph(tx, false);
    return true;
}

static void release_replacement(graph_replacement_t *tx)
{
    if (tx->table)
        psram_free(tx->table);
    if (tx->wire)
        psram_free(tx->wire);
    computed_bank_destroy(tx->bank);
}

static bool apply_existing_graph(device_profile_config_t *normalized)
{
    graph_replacement_t tx = {.profile = normalized};
    const bool ok = reserve_graph(&tx, &g_staged_config, g_derived.table) &&
                    channel_manager_graph_idle() && promote_graph(&tx);
    release_replacement(&tx);
    return ok;
}

bool config_service_apply_computed(const device_profile_config_t *profile, const computed_table_t *table,
                                    uint32_t sequence, bool (*advance)(uint32_t))
{
    if (!profile || !table || !sequence || !advance || CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() ||
        ota_boot_window_is_unconfirmed() || !config_service_begin_transaction())
        return false;
    device_profile_config_t normalized;
    graph_replacement_t tx = {.profile = &normalized};
    const bool ok = reserve_graph(&tx, profile, table) && channel_manager_graph_idle() &&
                    advance(sequence) && promote_graph(&tx);
    release_replacement(&tx);
    config_service_end_transaction();
    return ok;
}
#endif

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* The persisted union can contain live table ownership. Decode the target
 * separately and validate before replacing RUNNING, including on downgrade. */
static bool load_graph_target(graph_replacement_t *tx, config_store_record_info_t *info)
{
    size_t size = 0;
    tx->wire = psram_calloc(1, COMPUTED_WIRE_BYTES);
    if (!tx->wire || !config_store_load_last_known_good(tx->wire, COMPUTED_WIRE_BYTES, &size, info) ||
        info->payload_format != CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY)
        return false;
    tx->revision = info->generation ? info->generation : g_running_revision + 1;
    if (info->schema_version != CONFIG_STORE_SCHEMA_VERSION_COMPUTED)
    {
        if (!config_compat_decode_versioned(info->schema_version, tx->wire, size, tx->profile, NULL) ||
            config_validate_service_validate_saved(tx->profile) != CONFIG_VALIDATE_RESULT_OK)
            return false;
        config_service_normalize(tx->profile);
        return config_validate_service_validate_saved(tx->profile) == CONFIG_VALIDATE_RESULT_OK;
    }
    tx->table = psram_calloc(1, sizeof(*tx->table));
    if (!tx->table || !computed_profile_decode(tx->wire, size, tx->profile, tx->table))
        return false;
    config_service_normalize(tx->profile);
    const computed_profile_t request = {tx->profile, tx->table, COMPUTED_WINDOW_BUDGET, true};
    return prepare_identities(tx->profile, tx->table, tx->identities) &&
           unambiguous_history(tx) && computed_bank_create(&request, tx->revision, &tx->bank);
}

static config_service_rollback_result_t rollback_graph_profile(void)
{
    if (CONFIG_SERVICE_BENCHMARK_MUTATIONS_LOCKED() || ota_boot_window_is_unconfirmed())
        return CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
    device_profile_config_t normalized;
    graph_replacement_t tx = {.profile = &normalized};
    config_store_record_info_t info = {0};
    config_service_rollback_result_t result = CONFIG_SERVICE_ROLLBACK_UNAVAILABLE;
    if (load_graph_target(&tx, &info) &&
        (!g_runtime_apply_callback || sensor_manager_reserve_transports(tx.profile)) &&
        config_store_recover_fallback_to_last_known_good(&info))
    {
        result = CONFIG_SERVICE_ROLLBACK_FLASH_CHANGED_INCOMPLETE;
        tx.revision = info.generation ? info.generation : g_running_revision + 1;
        if (tx.bank)
            tx.bank->revision = tx.revision;
        if (!g_runtime_apply_callback || sensor_manager_activate_reserved(tx.profile, tx.revision, tx.bank))
        {
            if (g_runtime_apply_callback)
                tx.bank = NULL;
            install_graph(&tx, true);
            result = CONFIG_SERVICE_ROLLBACK_OK;
        }
    }
    release_replacement(&tx);
    return result;
}
#endif
