/**
 * @file
 * @brief Sensor channel activation/polling; see
 *        services/include/services/sensor_manager.h for the public API
 *        contract.
 *
 * Responsibilities:
 * - Validate a candidate `device_profile_config_t` (bounded strings, driver
 *   compatibility, resource-claim conflicts) before touching any driver.
 * - Drive channel driver `start`/`stop`/`configure`/`self_test` lifecycle
 *   calls through the double-buffered candidate/active bank scheme.
 * - Publish the resulting channel set to `channel_manager`.
 * - Poll channels each "SensorTask" iteration and forward eligible samples
 *   to `history_service`.
 *
 * Absent hardware vs. a bad configuration (`ROADMAP.md:603`, v0.5.1):
 * a driver lifecycle call that returns `TELEMETRY_DRIVER_RESULT_TIMEOUT`
 * means the device never answered -- it is not fitted, not powered, or not
 * reachable -- which is a fact about the board, not a defect in the
 * configuration being applied. Such a channel stays in the activation,
 * is published, is skipped by the verify gate, and reaches
 * `SERVICE_QUALITY_BAD` on its first failed poll. Every other non-OK
 * result still aborts and rolls back the whole transaction. Without this
 * split, one unfitted chip on a 16-channel industrial board would leave
 * the device with no channels at all rather than with one bad channel;
 * see `services/telemetry_driver.h` for the three-way result convention
 * the drivers implement, which this is the consuming half of.
 *
 * Ownership:
 * `g_runtime_storage` (PSRAM-allocated) holds both configuration banks'
 * `channel_config_t` and driver-context arrays; `g_active_bank` selects
 * which bank is currently published/active. `g_initialized`,
 * `g_applied_config_revision`, `g_active_count` are all owned by this
 * module.
 *
 * Concurrency:
 * All state here is touched only from "SensorTask"
 * (sensor_manager_task()) and from synchronous calls into
 * sensor_manager_activate_config() (either from sensor_manager_init() at
 * boot, or as `config_service`'s runtime apply callback during a config
 * transaction, which itself runs on the caller's task without holding
 * `config_service`'s lock - see docs/code/state-ownership.md). As of
 * v0.5.0 T4, sensor_manager_activate_config() itself takes an explicit
 * `g_activate_mutex` (mirroring history_service.c's `g_history_mutex`
 * pattern -- StaticSemaphore_t + SemaphoreHandle_t, bounded-timeout
 * xSemaphoreTake()) for the whole duration of one activation, rather than
 * relying solely on config_service's own `g_transaction_active` flag: that
 * flag only serializes calls reached *through* config_service, not the one
 * direct boot-time call from sensor_manager_init() (which is safe only
 * because it runs in InitTask before other tasks exist) or any future
 * caller outside config_service's transaction flow.
 */
#include "services/sensor_manager.h"
#include "services/supervision_service.h"
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
#include "services/board_diagnostics_service.h"
#endif

#include <string.h>

#include <FreeRTOS.h>
#include <semphr.h>
#include <task.h>

#include "drivers/native_channel_driver.h"
#include "services/channel_config.h"
#include "services/channel_manager.h"
#if RP2_BENCHMARK_PROFILE_ENABLED
#include "services/benchmark_timing.h"
#endif
#include "services/config_service.h"
#include "services/device_channels.h"
#include "services/driver_catalog.h"
#include "services/history_service.h"

#include "psram_allocator.h"
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_runtime.h"
#include "computed_profile.h"

#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
#include "sensor_manager_rtu.h"
#endif

#define SENSOR_MANAGER_DEFAULT_POLL_PERIOD_MS 1000u

/* Generous: bounds only the wait to acquire the lock (contention with a
 * concurrent activation attempt), not the hardware work performed once
 * acquired -- start/configure/self_test/verify against real drivers can
 * legitimately take a while. */
#define SENSOR_MANAGER_ACTIVATE_LOCK_TIMEOUT_MS 5000u

/* v0.5.0 T4 verify gate: bounds each new/changed channel's "at least one
 * valid read" wait to at most SENSOR_MANAGER_VERIFY_MAX_ATTEMPTS_PER_CHANNEL
 * * SENSOR_MANAGER_VERIFY_RETRY_DELAY_MS = 150 ms wall time (the "explicit
 * per-channel timeout" the transaction pipeline's verify step requires)
 * before treating that channel as failed-to-verify. All channels still
 * pending verification are retried together each attempt (one
 * channel_manager_poll_all() pass covers every registered channel at once),
 * so one wedged sensor keeps retrying up to its own budget without making
 * an already-good sibling channel wait any longer than one pass. */
#define SENSOR_MANAGER_VERIFY_MAX_ATTEMPTS_PER_CHANNEL 3u
#define SENSOR_MANAGER_VERIFY_RETRY_DELAY_MS 50u

/** @brief Per-channel driver-private context: bound source descriptor plus a pointer back to its catalog entry. */
typedef struct
{
    native_channel_source_t source;
#if !FIRMWARE_ENABLE_COMPUTED_CHANNELS
    const driver_catalog_entry_t *driver_entry;
#endif
} sensor_manager_channel_context_t;

typedef struct
{
    char id[CONFIG_SERVICE_CHANNEL_ID_MAX_LEN], name[CONFIG_SERVICE_CHANNEL_NAME_MAX_LEN];
    char description[CONFIG_SERVICE_CHANNEL_DESCRIPTION_MAX_LEN], unit[CONFIG_SERVICE_CHANNEL_UNIT_MAX_LEN];
} sensor_manager_channel_text_t;

/**
 * @brief PSRAM-allocated double-buffered storage for both configuration
 *        banks (index 0/1), indexed by `g_active_bank`/candidate bank.
 *
 * The active registry borrows only the active bank's driver contexts. A
 * candidate is built in the other bank, so a failed activation cannot alter
 * active source bindings or metadata.
 */
typedef struct
{
    channel_config_t configs[2u][PLATFORM_CHANNEL_LIMIT];
    sensor_manager_channel_context_t contexts[2u][PLATFORM_CHANNEL_LIMIT];
    /* Each bank owns its metadata text. Activation receives profiles from
     * transaction stacks, and a bank can outlive a failed commit. */
    sensor_manager_channel_text_t text[2u][PLATFORM_CHANNEL_LIMIT];
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* Reuse the space of the write-only per-channel catalog pointers. */
    computed_bank_t *active, *previous;
#endif
} sensor_manager_runtime_storage_t;

static bool g_initialized;
static uint32_t g_applied_config_revision;
static size_t g_active_count;
/* The active registry borrows only the active bank's driver contexts.  A
 * candidate is built in the other bank, so a failed activation cannot alter
 * active source bindings or metadata. */
static sensor_manager_runtime_storage_t *g_runtime_storage;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#define active_graph (g_runtime_storage->active)
#define previous_graph (g_runtime_storage->previous)
#endif
#define g_runtime_channel_configs (g_runtime_storage->configs)
#define g_channel_contexts (g_runtime_storage->contexts)
/* Serializes the whole body of sensor_manager_activate_config() -- see the
 * file-level concurrency note above. */
static StaticSemaphore_t g_activate_mutex_storage;
static SemaphoreHandle_t g_activate_mutex;

static uint8_t g_active_bank;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
static TaskHandle_t g_sensor_task;
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
typedef struct
{
    union {
        mb_schedule_t banks[2];
        /* Admission only, before either bank is constructed. */
        psram_allocator_stats_t admission;
    };
    mb_transport_t bus;
    uint32_t generation;
    bool draining;
} tcp_storage_t;
_Static_assert(sizeof(tcp_storage_t) <= 3072, "TCP activation budget");
static tcp_storage_t *tcp;
static bool tcp_degraded;

bool sensor_manager_tcp_degraded(void)
{
    taskENTER_CRITICAL();
    const bool value = tcp_degraded;
    taskEXIT_CRITICAL();
    return value;
}

bool sensor_manager_tcp_snapshot(size_t index, mb_status_t *out)
{
    if (!out || index >= MB_PEERS || !g_activate_mutex || xSemaphoreTake(g_activate_mutex,0) != pdTRUE)
        return false;
    const mb_schedule_t *s = tcp ? &tcp->banks[g_active_bank] : NULL;
    const bool ok = g_initialized && s && s->started && s->members[index] &&
                    !config_service_transaction_active();
    if (ok)
        *out = s->status[index];
    (void)xSemaphoreGive(g_activate_mutex);
    return ok;
}

static bool allocate_tcp(void)
{
    if (tcp)
        return !tcp->draining;
    tcp_storage_t *candidate = psram_calloc(1, sizeof(*candidate));
    if (!candidate)
        return false;
    psram_allocator_stats_t *stats = &candidate->admission;
    if (!psram_allocator_get_stats(stats) || !stats->total_bytes ||
        stats->free_bytes < stats->total_bytes / 16 ||
        stats->largest_free_block_bytes < stats->total_bytes / 32)
    {
        psram_free(candidate);
        return false;
    }
    memset(candidate->banks, 0, sizeof(candidate->banks));
    tcp = candidate;
    return true;
}

static bool prepare_tcp(uint8_t bank, size_t count, const device_profile_config_t *cfg, bool restore)
{
    channel_config_t *channels = g_runtime_channel_configs[bank];
    bool needed = false;
    for (size_t i=0;i<count;++i)
        needed |= channels[i].driver == &modbus_tcp_channel_driver && channels[i].settings.enabled;
    if (!needed)
    {
        if (tcp)
            memset(&tcp->banks[bank],0,sizeof(mb_schedule_t));
        return true;
    }
    if (!allocate_tcp())
        return false;
    mb_schedule_t *s = &tcp->banks[bank];
    if (!restore || !s->count)
        return mb_prepare(s,&cfg->modbus_tcp,channels,count);
    if (memcmp(&s->config,&cfg->modbus_tcp,sizeof(s->config)))
        return false;
    for (size_t i=0;i<count;++i)
        if (channels[i].driver == &modbus_tcp_channel_driver)
            channels[i].driver_context = channels[i].settings.enabled ? s : NULL;
    return true;
}

#endif

#if FIRMWARE_ENABLE_MODBUS_RTU
/* Only active RTU profiles need this storage. */
typedef struct
{
    modbus_rtu_schedule_t banks[2];
    /* Shared only by committed generations. A candidate cannot write this
     * until Flash promotion succeeds and the transaction guard is released. */
    modbus_rtu_diagnostics_t diagnostics;
    uint32_t diagnostic_revision;
    bool preserve_diagnostics;
} sensor_rtu_storage_t;

_Static_assert(sizeof(sensor_rtu_storage_t) <= 3584u, "RTU activation storage");
static sensor_rtu_storage_t *g_rtu;

static bool g_rtu_degraded;

static void set_rtu_degraded(bool degraded)
{
    taskENTER_CRITICAL();
    g_rtu_degraded = degraded;
    taskEXIT_CRITICAL();
}

bool sensor_manager_rtu_degraded(void)
{
    taskENTER_CRITICAL();
    const bool degraded = g_rtu_degraded;
    taskEXIT_CRITICAL();
    return degraded;
}

bool sensor_manager_rtu_snapshot(size_t index, modbus_rtu_status_t *out)
{
    if (!out || !g_activate_mutex || xSemaphoreTake(g_activate_mutex, 0) != pdTRUE)
        return false;
    const modbus_rtu_schedule_t *s = g_rtu ? &g_rtu->banks[g_active_bank] : NULL;
    const bool available = g_initialized && s && (s->opened || s->reopening) && s->diagnostics &&
                           index < s->peer_count && !config_service_transaction_active() &&
                           g_applied_config_revision == config_service_get_acquisition_revision();
    if (available)
        *out = s->diagnostics->status[index];
    (void)xSemaphoreGive(g_activate_mutex);
    return available;
}

static void release_rtu_storage(void)
{
    psram_free(g_rtu);
    g_rtu = NULL;
    set_rtu_degraded(false);
}

static bool ensure_rtu_storage(void)
{
    if (g_rtu)
        return true;
    g_rtu = psram_calloc(1, sizeof(*g_rtu));
    if (!g_rtu)
        return false;
    psram_allocator_stats_t stats;
    if (!psram_allocator_get_stats(&stats) || !stats.total_bytes ||
        stats.free_bytes < stats.total_bytes / 16 || stats.largest_free_block_bytes < stats.total_bytes / 32)
    {
        psram_free(g_rtu);
        g_rtu = NULL;
        return false;
    }
    return true;
}

#endif

/** @brief Acquires `g_activate_mutex` with a bounded timeout. @return true if acquired; false on timeout or if the mutex was never created. */
static bool sensor_manager_lock(void)
{
    return g_activate_mutex != NULL &&
           xSemaphoreTake(g_activate_mutex, pdMS_TO_TICKS(SENSOR_MANAGER_ACTIVATE_LOCK_TIMEOUT_MS)) == pdTRUE;
}

/** @brief Releases `g_activate_mutex`. @note Must only be called after a successful sensor_manager_lock(). */
static void sensor_manager_unlock(void)
{
    (void)xSemaphoreGive(g_activate_mutex);
}

/** @brief Checks that @p text is NUL-terminated within @p capacity bytes, and non-empty if @p required. */
static bool sensor_manager_text_is_bounded(const char *text, size_t capacity, bool required)
{
    return text != NULL && memchr(text, '\0', capacity) != NULL && (!required || text[0] != '\0');
}

static const driver_catalog_entry_t *candidate_driver(const config_channel_definition_t *stored)
{
    const driver_catalog_entry_t *entry;
    if (!sensor_manager_text_is_bounded(stored->id, CONFIG_SERVICE_CHANNEL_ID_MAX_LEN, true) ||
        !sensor_manager_text_is_bounded(stored->name, CONFIG_SERVICE_CHANNEL_NAME_MAX_LEN, true) ||
        !sensor_manager_text_is_bounded(stored->description, CONFIG_SERVICE_CHANNEL_DESCRIPTION_MAX_LEN, false) ||
        !sensor_manager_text_is_bounded(stored->unit, CONFIG_SERVICE_CHANNEL_UNIT_MAX_LEN, false) ||
        (entry = driver_catalog_get_by_id(stored->driver_id)) == NULL ||
        entry->validate_source == NULL || !entry->validate_source(stored->source_index, stored->source_flags) ||
        !driver_catalog_supports_value_type(entry, (telemetry_channel_value_type_t)stored->value_type) ||
        /* v0.4.1 persisted reserved flag bits without rejecting them.
         * Check an explicit v0.4.2 writable declaration here while
         * retaining that opaque-bit compatibility. */
        (((stored->flags & TELEMETRY_CHANNEL_FLAG_WRITABLE) != 0u) &&
         ((stored->flags & ~(TELEMETRY_CHANNEL_FLAG_ENABLED | TELEMETRY_CHANNEL_FLAG_HISTORIZED |
                             TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED | TELEMETRY_CHANNEL_FLAG_WRITABLE)) == 0u) &&
         ((entry->capabilities & TELEMETRY_DRIVER_CAPABILITY_WRITE) == 0u || entry->driver == NULL ||
          entry->driver->write == NULL)))
    {
        return NULL;
    }
    return entry;
}

/**
 * @brief Validates and builds a candidate channel bank from @p config
 *        without touching any driver/hardware.
 *
 * Validates each in-use channel's string bounds, driver/source
 * compatibility (`driver_catalog_get_by_id`/`validate_source`), value-type
 * support, the v0.4.2 explicit-writable-flag rule (retaining v0.4.1's
 * opaque reserved-bit compatibility), and duplicate channel IDs. Collects
 * every channel's resource claims and rejects the whole candidate if any
 * two conflict (`driver_catalog_claims_are_compatible()`). This entire pass
 * is pure service validation: no peripheral is touched.
 *
 * @param config Source configuration to validate/prepare from.
 * @param candidate_bank Which of the two runtime-storage banks (0 or 1) to
 *        populate; the other bank (the active one) is left untouched.
 * @param out_count Receives the number of prepared channels on success.
 * @return true if the candidate is fully valid and resource-conflict-free;
 *         false on any validation failure (candidate bank contents are
 *         then not meaningful to the caller).
 */
static bool sensor_manager_prepare_candidate(const device_profile_config_t *config,
                                             uint8_t candidate_bank,
                                             size_t *out_count)
{
    driver_catalog_resource_claim_t claims[PLATFORM_CHANNEL_LIMIT * DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL];
    size_t prepared = 0u;
    size_t claim_count = 0u;

    if (config == NULL || out_count == NULL)
    {
        return false;
    }
    memset(g_runtime_channel_configs[candidate_bank], 0, sizeof(g_runtime_channel_configs[candidate_bank]));
    memset(g_channel_contexts[candidate_bank], 0, sizeof(g_channel_contexts[candidate_bank]));
    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        const config_channel_definition_t *stored = &config->channels[index];
        const driver_catalog_entry_t *entry;
        channel_config_t *runtime;
        driver_catalog_resource_claim_t channel_claims[DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL];
        size_t channel_claim_count = 0u;

        if (stored->in_use == 0u)
        {
            continue;
        }
        entry = candidate_driver(stored);
        if (!entry || prepared >= PLATFORM_CHANNEL_LIMIT)
            return false;
        for (size_t other = 0u; other < prepared; ++other)
        {
            if (strcmp(stored->id, g_runtime_channel_configs[candidate_bank][other].metadata.id) == 0)
            {
                return false;
            }
        }
        if (!driver_catalog_get_resource_claims(stored->driver_id, stored->source_index,
                                                stored->source_flags, channel_claims,
                                                DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL,
                                                &channel_claim_count) ||
            channel_claim_count > DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL ||
            claim_count > (sizeof(claims) / sizeof(claims[0])) - channel_claim_count)
        {
            return false;
        }
        memcpy(&claims[claim_count], channel_claims, channel_claim_count * sizeof(channel_claims[0]));
        claim_count += channel_claim_count;
        g_channel_contexts[candidate_bank][prepared].source.source_index = stored->source_index;
        g_channel_contexts[candidate_bank][prepared].source.source_flags = stored->source_flags;
#if !FIRMWARE_ENABLE_COMPUTED_CHANNELS
        g_channel_contexts[candidate_bank][prepared].driver_entry = entry;
#endif
        runtime = &g_runtime_channel_configs[candidate_bank][prepared];
        sensor_manager_channel_text_t *text = &g_runtime_storage->text[candidate_bank][prepared];
        memcpy(text->id, stored->id, sizeof(text->id));
        memcpy(text->name, stored->name, sizeof(text->name));
        memcpy(text->description, stored->description, sizeof(text->description));
        memcpy(text->unit, stored->unit, sizeof(text->unit));
        runtime->metadata.id = text->id;
        runtime->metadata.name = text->name;
        runtime->metadata.description = text->description;
        runtime->metadata.kind = (telemetry_channel_kind_t)stored->kind;
        runtime->metadata.value_type = (telemetry_channel_value_type_t)stored->value_type;
        runtime->metadata.unit = text->unit;
        runtime->metadata.source = (telemetry_channel_source_descriptor_t){
            .driver_id = stored->driver_id,
            .source_index = stored->source_index,
            .source_flags = stored->source_flags,
            .reserved = 0u,
        };
        runtime->metadata.range.has_minimum = stored->has_minimum != 0u;
        runtime->metadata.range.has_maximum = stored->has_maximum != 0u;
        runtime->metadata.range.minimum = stored->minimum;
        runtime->metadata.range.maximum = stored->maximum;
        runtime->metadata.flags = stored->flags;
        runtime->settings = stored->settings;
        runtime->driver = entry->driver;
        runtime->driver_context = &g_channel_contexts[candidate_bank][prepared].source;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (runtime->driver == &computed_driver)
            runtime->driver_context = NULL; /* Only a staged frame can initiate a read. */
#endif
        ++prepared;
    }
    *out_count = prepared;
    return prepared != 0u && driver_catalog_claims_are_compatible(claims, claim_count);
}

/**
 * @brief Stops (in reverse order) the first @p count channel drivers in
 *        candidate bank @p bank, e.g. to unwind a partially-started candidate.
 *
 * @param bank Candidate bank index (0 or 1).
 * @param count Number of leading channels in that bank to stop, in reverse.
 * @note Calls each channel driver's `stop` vtable entry where present;
 *       touches hardware indirectly through those drivers.
 */
static void sensor_manager_stop_candidates(uint8_t bank, size_t count)
{
    while (count > 0u)
    {
        telemetry_channel_t channel = {0};
        channel_config_t *candidate = &g_runtime_channel_configs[bank][--count];

        channel.metadata = candidate->metadata;
        channel.settings = candidate->settings;
        channel.driver = candidate->driver;
        channel.driver_context = candidate->driver_context;
        if (channel.driver != NULL && channel.driver->stop != NULL)
        {
            (void)channel.driver->stop(&channel);
        }
    }
}

/**
 * @brief Starts, configures, and self-tests each enabled channel driver in
 *        candidate bank @p bank, in order.
 *
 * On the first failing channel, rolls back by calling
 * sensor_manager_stop_candidates() for every channel started so far
 * (including the failing one, since a failed start may already have claimed
 * or reconfigured shared hardware).
 *
 * `TELEMETRY_DRIVER_RESULT_TIMEOUT` is the one non-OK result that is *not*
 * a failure here: per `services/telemetry_driver.h`'s self-test convention
 * it means the device did not answer at all, i.e. absent or unpowered
 * hardware rather than an invalid configuration. That channel's remaining
 * lifecycle steps are skipped, it is flagged in @p hardware_absent, and the
 * activation continues -- see this file's header for why
 * (`ROADMAP.md:603`).
 *
 * @param bank Candidate bank index (0 or 1).
 * @param count Number of channels in that bank to attempt to start.
 * @param hardware_absent Out-array of at least @p count entries, indexed
 *        like the bank; the caller must zero it first. Set to true for each
 *        channel whose device did not answer.
 * @return true if every enabled channel started/configured/self-tested
 *         successfully or was found absent; false on first real failure
 *         (candidate bank is left stopped).
 * @note Touches hardware indirectly through the channel drivers' `start`/
 *       `configure`/`self_test` vtable entries.
 */
static bool sensor_manager_start_candidates(uint8_t bank, size_t count, bool *hardware_absent)
{
    for (size_t index = 0u; index < count; ++index)
    {
        telemetry_channel_t channel = {0};
        channel_config_t *candidate = &g_runtime_channel_configs[bank][index];
        telemetry_driver_result_t result;

        channel.metadata = candidate->metadata;
        channel.settings = candidate->settings;
        channel.driver = candidate->driver;
        channel.driver_context = candidate->driver_context;
        if (!channel.settings.enabled)
        {
            continue;
        }
        if (channel.driver == NULL || channel.driver->start == NULL)
        {
            /* A failed start may already have claimed or reconfigured shared
             * hardware; include that channel in reverse cleanup. */
            sensor_manager_stop_candidates(bank, index + 1u);
            return false;
        }
        result = channel.driver->start(&channel);
        if (result == TELEMETRY_DRIVER_RESULT_OK && channel.driver->configure != NULL)
        {
            result = channel.driver->configure(&channel, NULL);
        }
        if (result == TELEMETRY_DRIVER_RESULT_OK && channel.driver->self_test != NULL)
        {
            result = channel.driver->self_test(&channel);
        }
        if (result == TELEMETRY_DRIVER_RESULT_TIMEOUT)
        {
            hardware_absent[index] = true;
            continue;
        }
        if (result != TELEMETRY_DRIVER_RESULT_OK)
        {
            sensor_manager_stop_candidates(bank, index + 1u);
            return false;
        }
    }
    return true;
}

/**
 * @brief Stops every currently-active channel's driver, via `channel_manager`'s
 *        acquire/release driver-operation lease pattern.
 *
 * Iterates all channel slots, acquiring each one's driver-operation lease
 * (`channel_manager_acquire_driver_operation()`) so the stop call runs
 * outside any channel_manager critical section, then releases the lease.
 *
 * @return true if every occupied slot's `stop` call (where present)
 *         returned `TELEMETRY_DRIVER_RESULT_OK`; false if any failed. Every
 *         occupied slot is still attempted regardless of an earlier
 *         failure -- a failing channel must not prevent releasing the
 *         others.
 * @note Touches hardware indirectly through each channel driver's `stop`
 *       vtable entry.
 */
static bool sensor_manager_stop_active(void)
{
    bool all_stopped = true;

    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        channel_manager_driver_operation_t operation;

        if (!channel_manager_acquire_driver_operation(index, &operation))
        {
            continue;
        }
        if (operation.snapshot.channel.driver != NULL && operation.snapshot.channel.driver->stop != NULL &&
            operation.snapshot.channel.driver->stop(&operation.snapshot.channel) != TELEMETRY_DRIVER_RESULT_OK)
        {
            all_stopped = false;
        }
        channel_manager_release_driver_operation(&operation);
    }
    return all_stopped;
}

/**
 * @brief Reapplies start/configure/self_test to every enabled active
 *        channel, used to restore known-good hardware after a failed
 *        candidate activation.
 *
 * Candidate startup can reconfigure a peripheral before its later
 * lifecycle step fails. Reapplying the entire known-good configuration
 * covers that case; the active registry alone is not sufficient to restore
 * hardware settings. Failures for individual channels are accumulated but
 * do not stop the loop from attempting the remaining channels.
 *
 * A channel whose device does not answer (`TELEMETRY_DRIVER_RESULT_TIMEOUT`)
 * is not a restore failure: absent hardware is that channel's already-
 * accepted state, since sensor_manager_start_candidates() admitted it on
 * exactly those terms. Treating it as a failure here would knock the whole
 * manager uninitialized on the next unrelated rollback.
 *
 * @return true if every enabled active channel's start/configure/self_test
 *         succeeded or found its hardware absent; false if any failed
 *         (caller marks the manager uninitialized in that case).
 * @note Touches hardware indirectly through the channel drivers' `start`/
 *       `configure`/`self_test` vtable entries.
 */
static bool sensor_manager_restart_active(void)
{
    bool all_restored = true;

    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        channel_manager_driver_operation_t operation;

        if (!channel_manager_acquire_driver_operation(index, &operation))
        {
            continue;
        }
        if (operation.snapshot.channel.settings.enabled && operation.snapshot.channel.driver != NULL)
        {
            telemetry_driver_result_t result = TELEMETRY_DRIVER_RESULT_OK;

            if (operation.snapshot.channel.driver->start != NULL)
            {
                result = operation.snapshot.channel.driver->start(&operation.snapshot.channel);
            }
            if (result == TELEMETRY_DRIVER_RESULT_OK &&
                operation.snapshot.channel.driver->configure != NULL)
            {
                result = operation.snapshot.channel.driver->configure(&operation.snapshot.channel, NULL);
            }
            if (result == TELEMETRY_DRIVER_RESULT_OK &&
                operation.snapshot.channel.driver->self_test != NULL)
            {
                result = operation.snapshot.channel.driver->self_test(&operation.snapshot.channel);
            }
            all_restored = all_restored && (result == TELEMETRY_DRIVER_RESULT_OK ||
                                            result == TELEMETRY_DRIVER_RESULT_TIMEOUT);
        }
        channel_manager_release_driver_operation(&operation);
    }
    return all_restored;
}

/**
 * @brief Whether @p candidate_channel (a slot in the not-yet-published
 *        candidate bank) is new or materially changed relative to whatever
 *        the same channel id currently is in the still-active old bank.
 *
 * Compared by channel id rather than array/registry slot index, because
 * sensor_manager_prepare_candidate() compacts out unused slots -- the same
 * logical channel can land at a different slot index between two
 * configurations even when nothing about it changed.
 *
 * @param old_bank Bank index holding the currently-active configuration
 *        (still `g_active_bank`/`g_active_count` at the call site below --
 *        the bank flip has not happened yet).
 * @param old_count Number of occupied slots in @p old_bank.
 * @param candidate_channel Candidate-bank slot to classify.
 * @return true if no old channel shares this id (a new channel), or if one
 *         does but its driver/value-type/source binding differs (a changed
 *         channel); false if an old channel with the same id and identical
 *         binding exists (unchanged -- no re-verification needed).
 */
static bool sensor_manager_channel_is_new_or_changed(uint8_t old_bank, size_t old_count,
                                                     const channel_config_t *candidate_channel)
{
    for (size_t index = 0u; index < old_count; ++index)
    {
        const channel_config_t *old_channel = &g_runtime_channel_configs[old_bank][index];

        if (strcmp(old_channel->metadata.id, candidate_channel->metadata.id) != 0)
        {
            continue;
        }
        return old_channel->metadata.source.driver_id != candidate_channel->metadata.source.driver_id ||
               old_channel->metadata.value_type != candidate_channel->metadata.value_type ||
               old_channel->metadata.source.source_index != candidate_channel->metadata.source.source_index ||
               old_channel->metadata.source.source_flags != candidate_channel->metadata.source.source_flags;
    }
    return true;
}

/**
 * @brief Verify gate: for every new/changed, enabled, *read-capable* channel
 *        already published into `channel_manager` at [0, @p prepared) of
 *        @p candidate_bank, obtain at least one `SERVICE_QUALITY_GOOD` read
 *        within a bounded number of attempts.
 *
 * Runs after channel_manager_register_from_config() has published the
 * candidate but *before* the bank flip below -- driver init success alone
 * (already required by sensor_manager_start_candidates()) is not trusted as
 * sufficient, since e.g. an I2C bus can ACK `start()` with no sensor
 * physically present and only fail on the actual read. Unchanged channels
 * (same id, same driver/value-type/source binding as the still-active old
 * bank) are intentionally not re-verified -- they were already proven live
 * by a prior activation.
 *
 * A channel whose driver has no `read` (a write-only channel, e.g. v0.5.1's
 * `gpio_output`) is excluded from this gate entirely rather than waiting out
 * its full retry budget for a read that will structurally never arrive --
 * confirmed as a real activation failure during v0.5.1 T1 live hardware
 * verification (docs/releases/v0.5.1.md). `sensor_manager_start_candidates()`
 * already ran that channel's `start`/`configure`/`self_test` before this
 * function is reached; for a write-only driver, `self_test` is the
 * equivalent real-hardware confirmation a read would have provided for a
 * readable one.
 *
 * A channel flagged in @p hardware_absent is excluded for the same reason,
 * one step further along: its device never answered during startup, so no
 * read can succeed yet and waiting out the budget would only convert a
 * known-bad channel into a failed transaction (`ROADMAP.md:603`).
 *
 * @param candidate_bank Bank index just published to `channel_manager`.
 * @param prepared Number of occupied slots in @p candidate_bank (and, since
 *        channel_manager_register_from_config() registers 1:1 in order, the
 *        number of leading channel_manager registry slots to check).
 * @param hardware_absent Per-slot flags from
 *        sensor_manager_start_candidates(); those channels are skipped.
 * @return true if every new/changed, read-capable, present, enabled channel
 *         produced a valid read within its budget (or there were none to
 *         check); false if any such channel's budget was exhausted first.
 * @note Touches hardware indirectly via channel_manager_poll_all() (driver
 *       `read`); may sleep between attempts (vTaskDelay()).
 */
static size_t verification_set(uint8_t candidate_bank, size_t prepared, const bool *hardware_absent, bool *needs_verify)
{
    size_t pending = 0u;

    for (size_t index = 0u; index < prepared; ++index)
    {
        const channel_config_t *candidate_channel = &g_runtime_channel_configs[candidate_bank][index];

        if (!candidate_channel->settings.enabled)
        {
            continue;
        }
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        /* Local startup already succeeded. Remote silence is a sample fault. */
        if (candidate_channel->driver && candidate_channel->driver->asynchronous)
            continue;
#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (candidate_channel->driver == &computed_driver)
            continue;
#endif
        if (candidate_channel->driver == NULL || candidate_channel->driver->read == NULL)
        {
            /* Write-only channel: no read exists to verify against.
             * start()/configure()/self_test() already ran in
             * sensor_manager_start_candidates() and are this channel's only
             * hardware-facing confirmation. */
            continue;
        }
        if (hardware_absent[index])
        {
            /* Device did not answer during startup: a read cannot succeed
             * yet. The channel is still published and reaches
             * SERVICE_QUALITY_BAD on its first failed poll. */
            continue;
        }
        if (sensor_manager_channel_is_new_or_changed(g_active_bank, g_active_count, candidate_channel))
        {
            needs_verify[index] = true;
            ++pending;
        }
    }
    return pending;
}

static bool sensor_manager_verify_candidate_channels(uint8_t candidate_bank, size_t prepared,
                                                     const bool *hardware_absent)
{
    bool needs_verify[PLATFORM_CHANNEL_LIMIT] = {0};
    size_t pending = verification_set(candidate_bank, prepared, hardware_absent, needs_verify);
    if (pending == 0u)
    {
        return true;
    }

    for (uint32_t attempt = 0u; attempt < SENSOR_MANAGER_VERIFY_MAX_ATTEMPTS_PER_CHANNEL && pending > 0u; ++attempt)
    {
        (void)channel_manager_poll_all((uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
        for (size_t index = 0u; index < prepared; ++index)
        {
#if !FIRMWARE_ENABLE_COMPUTED_CHANNELS
            telemetry_channel_snapshot_t snapshot;
#endif
            if (!needs_verify[index])
            {
                continue;
            }
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
            if (channel_manager_activation_sample(index))
#else
            if (channel_manager_copy_snapshot_by_index(index, &snapshot) &&
                snapshot.channel.runtime.quality == SERVICE_QUALITY_GOOD &&
                snapshot.channel.runtime.source_timestamp_unix_us != TELEMETRY_CHANNEL_SOURCE_TIMESTAMP_INVALID)
#endif
            {
                needs_verify[index] = false;
                --pending;
            }
        }
        if (pending > 0u && (attempt + 1u) < SENSOR_MANAGER_VERIFY_MAX_ATTEMPTS_PER_CHANNEL)
        {
            vTaskDelay(pdMS_TO_TICKS(SENSOR_MANAGER_VERIFY_RETRY_DELAY_MS));
        }
    }
    return pending == 0u;
}

#if FIRMWARE_ENABLE_MODBUS_RTU
static bool prepare_rtu_bank(uint8_t bank, size_t count, const modbus_rtu_config_t *mapping,
                             bool restoring)
{
    channel_config_t *channels = g_runtime_channel_configs[bank];
    modbus_rtu_schedule_t *saved = g_rtu ? &g_rtu->banks[bank] : NULL;
    if (mapping && (!restoring || !saved || !saved->count))
        return ensure_rtu_storage() && modbus_rtu_prepare(&g_rtu->banks[bank], mapping, channels, count);

    /* A stopped bank retains its deadlines and peer backoff. Reattach the
     * committed channels without resetting the schedule or reviving old I/O. */
    if (mapping && memcmp(mapping, &saved->config, sizeof(*mapping)))
        return false;
    if (!mapping && saved)
        memset(saved, 0, sizeof(*saved));
    for (size_t i = 0; i < count; ++i)
    {
        if (channels[i].driver != &modbus_rtu_channel_driver)
            continue;
        if (!mapping)
            return false;
        channels[i].driver_context = channels[i].settings.enabled ? saved : NULL;
    }
    return true;
}

#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
static bool transfer_async_samples(bool restore)
{
    telemetry_channel_runtime_t *saved = config_service_rollback_samples();
    for (size_t i = 0; i < g_active_count; ++i)
    {
#if !FIRMWARE_ENABLE_COMPUTED_CHANNELS
        const channel_config_t *c = &g_runtime_channel_configs[g_active_bank][i];
        if (!c->driver || !c->driver->asynchronous || !c->settings.enabled)
            continue;
#endif
        const unsigned k = i;
        channel_manager_driver_operation_t op;
        if (!channel_manager_acquire_driver_operation(i, &op))
            return false;
        if (restore)
            op.snapshot.channel.runtime = saved[k];
        else
            saved[k] = op.snapshot.channel.runtime;
        const bool ok = !restore || channel_manager_publish_driver_operation(&op);
        channel_manager_release_driver_operation(&op);
        if (!ok)
            return false;
    }
    return true;
}

/* Failed Flash commit followed by a failed runtime rollback. The candidate
 * cannot continue as if it were the committed bank. SensorTask retries the
 * committed profile. */
static void drop_uncommitted_bank(void)
{
    (void)sensor_manager_stop_active();
    g_initialized = false;
    /* Also retry when only the saved samples could not be restored. */
    g_applied_config_revision = config_service_get_acquisition_revision() - 1u;
    if (channel_manager_reset())
        g_active_count = 0;
}

#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
static void finish_rtu_activation(bool result, bool restoring, uint32_t candidate_revision)
{
    if (!result && restoring)
        drop_uncommitted_bank();
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (g_rtu)
    {
        modbus_rtu_stop(&g_rtu->banks[g_active_bank ^ 1u]);
        if (!g_initialized)
        {
            modbus_rtu_stop(&g_rtu->banks[g_active_bank]);
            /* A failed restore can leave the old registry pointing into
             * this bank. Keep it alive until all leases are released. */
            if (g_rtu->banks[g_active_bank].count && channel_manager_reset())
            {
                g_active_count = 0;
                g_rtu->banks[g_active_bank].count = 0;
            }
        }
        if (!g_rtu->banks[g_active_bank].count)
        {
            /* A transaction removing the bus can still roll back. */
            if (!g_initialized || !config_service_transaction_active() || !result)
                release_rtu_storage();
        }
        else if (result)
            g_rtu->preserve_diagnostics = restoring && g_rtu->diagnostic_revision == candidate_revision;
    }
#else
    (void)candidate_revision;
#endif
}
#endif

/* Candidate startup can reconfigure a peripheral before its later lifecycle
 * step fails.  Reapply the entire known-good configuration in that case; the
 * active registry alone is not sufficient to restore hardware settings. */
static bool start_bank(uint8_t candidate_bank, size_t prepared, bool *hardware_absent)
{
    /* Shared/exclusive claims may use the same peripheral as the old runtime.
     * Quiesce it before candidate lifecycle work, then restore it on every
     * failure path.  The registry itself remains published until replacement
     * is ready, so readers retain a coherent known-good snapshot. */
    if (!sensor_manager_stop_active())
    {
        /* A driver that would not cleanly release its resource must not be
         * followed by starting a new candidate against possibly still-claimed
         * hardware -- abort before touching anything else. Some channels may
         * have physically stopped already; best-effort restart everything
         * so the published (still-old) registry and hardware stay coherent. */
        if (!sensor_manager_restart_active())
        {
            g_initialized = false;
        }
        return false;
    }
    if (!sensor_manager_start_candidates(candidate_bank, prepared, hardware_absent))
    {
        if (!sensor_manager_restart_active())
        {
            g_initialized = false;
        }
        return false;
    }

    if (!channel_manager_reset())
    {
        sensor_manager_stop_candidates(candidate_bank, prepared);
        if (!sensor_manager_restart_active())
        {
            g_initialized = false;
        }
        return false;
    }
    return true;
}

static void restore_registry(uint8_t candidate_bank, size_t prepared, bool restoring)
{
    (void)restoring;
    sensor_manager_stop_candidates(candidate_bank, prepared);
    const bool registry_restored = channel_manager_reset() &&
        channel_manager_register_from_config(g_runtime_channel_configs[g_active_bank], g_active_count) ==
            g_active_count;
    if (!registry_restored || !sensor_manager_restart_active())
    {
        g_initialized = false;
    }
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* Only a forward transaction saved this bank's samples. During
     * Flash rollback the scratch belongs to the opposite bank. */
    else if (!restoring && config_service_transaction_active() && !transfer_async_samples(true))
    {
        g_initialized = false;
    }
#endif
}

static bool sensor_manager_activate_config_impl(const device_profile_config_t *config,
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
                                                 const modbus_rtu_config_t *mapping,
#endif
                                                 bool restoring, uint32_t candidate_revision)
{
    const uint8_t candidate_bank = (uint8_t)(g_active_bank ^ 1u);
    size_t prepared = 0u;
    /* Per-slot "this channel's device never answered" flags, produced by
     * sensor_manager_start_candidates() and consumed by the verify gate. */
    bool hardware_absent[PLATFORM_CHANNEL_LIMIT] = {0};

    /* This entire pass is pure service validation: no peripheral is touched. */
    if (!sensor_manager_prepare_candidate(config, candidate_bank, &prepared))
    {
        return false;
    }
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (!prepare_rtu_bank(candidate_bank, prepared, mapping, restoring))
        return false;
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
#if !FIRMWARE_ENABLE_MODBUS_RTU
    (void)mapping;
#endif
    if (!prepare_tcp(candidate_bank,prepared,config,restoring))
        return false;
#endif
    if (!start_bank(candidate_bank,prepared,hardware_absent))
        return false;
    /* Verify only a fully registered candidate. Both failure paths have
     * already discarded the active registry, including its runtime values. */
    if (channel_manager_register_from_config(g_runtime_channel_configs[candidate_bank], prepared) != prepared ||
        !sensor_manager_verify_candidate_channels(candidate_bank, prepared, hardware_absent))
    {
        restore_registry(candidate_bank, prepared, restoring);
        return false;
    }
    g_active_bank = candidate_bank;
    g_active_count = prepared;
    g_initialized = true;
    g_applied_config_revision = candidate_revision;
    return true;
}

#if FIRMWARE_ENABLE_MODBUS_TCP
static void finish_tcp_activation(bool result)
{
    if (result && tcp)
    {
        ++tcp->generation;
        mb_schedule_t *s = &tcp->banks[g_active_bank];
        memset(s->pending,0,sizeof(s->pending));
        for (unsigned i=0;i<MB_PEERS;++i)
            s->status[i].phase = MB_DOWN;
    }
}
#endif

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
static bool activate_graph_bank(const device_profile_config_t *config, uint32_t candidate_revision,
                                computed_bank_t *candidate)
{
#if FIRMWARE_ENABLE_MODBUS_RTU
    const modbus_rtu_config_t *mapping = config && config->modbus_rtu.baud ? &config->modbus_rtu : NULL;
#endif
#else
bool sensor_manager_activate_config(const device_profile_config_t *config,
                                    uint32_t candidate_revision)
{
#if FIRMWARE_ENABLE_MODBUS_RTU
    return sensor_manager_activate_mapped_config(config, candidate_revision,
        config && config->modbus_rtu.baud ? &config->modbus_rtu : NULL);
}

bool sensor_manager_activate_mapped_config(const device_profile_config_t *config,
                                           uint32_t candidate_revision, const modbus_rtu_config_t *mapping)
{
#endif
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP && !FIRMWARE_ENABLE_MODBUS_RTU
    const modbus_rtu_config_t *mapping = NULL;
#endif
    bool result;

    if (!sensor_manager_lock())
    {
        return false;
    }
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    const bool restoring = config_service_transaction_active() &&
                           candidate_revision == config_service_get_acquisition_revision() &&
                           candidate_revision != g_applied_config_revision;
    result = (restoring || !config_service_transaction_active() || transfer_async_samples(false)) &&
             sensor_manager_activate_config_impl(config, mapping, restoring, candidate_revision);
    if (result && restoring)
        result = transfer_async_samples(true);
    finish_rtu_activation(result, restoring, candidate_revision);
#if FIRMWARE_ENABLE_MODBUS_TCP
    finish_tcp_activation(result);
#endif
#elif FIRMWARE_ENABLE_COMPUTED_CHANNELS
    const bool restoring = config_service_transaction_active() &&
                           candidate_revision == config_service_get_acquisition_revision() &&
                           candidate_revision != g_applied_config_revision;
    result = (restoring || !config_service_transaction_active() || transfer_async_samples(false)) &&
             sensor_manager_activate_config_impl(config, restoring, candidate_revision);
    if (result && restoring)
        result = transfer_async_samples(true);
    if (!result && restoring)
        drop_uncommitted_bank();
#else
    result = sensor_manager_activate_config_impl(config, false, candidate_revision);
#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (result)
    {
        computed_bank_t *old = active_graph;
        active_graph = candidate;
        channel_manager_bind_computed(active_graph);
        if (config_service_transaction_active() && !restoring)
            previous_graph = old;
        else
            computed_bank_destroy(old);
    }
    else
        channel_manager_bind_computed(active_graph);
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (g_sensor_task && result)
        xTaskNotifyGiveIndexed(g_sensor_task, 1);
#endif
    sensor_manager_unlock();
    return result;
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
void sensor_manager_finish_graph(void)
{
    if (!g_runtime_storage)
        return;
    computed_bank_destroy(previous_graph);
    previous_graph = NULL;
}

/* Allocate before the signed sequence is spent. No hardware is touched.
 * SensorTask frees storage that no committed bank ends up using. */
bool sensor_manager_reserve_transports(const device_profile_config_t *profile)
{
    (void)profile;
    bool ready = true;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    if (!sensor_manager_lock())
        return false;
#if FIRMWARE_ENABLE_MODBUS_RTU
    ready = !profile->modbus_rtu.baud || ensure_rtu_storage();
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    bool needed = false;
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        needed |= profile->channels[i].in_use && profile->channels[i].settings.enabled &&
                  profile->channels[i].driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_TCP;
    ready = ready && (!needed || allocate_tcp());
#endif
    sensor_manager_unlock();
#endif
    return ready;
}

bool sensor_manager_activate_reserved(const device_profile_config_t *profile, uint32_t revision,
                                       computed_bank_t *bank)
{
    return activate_graph_bank(profile, revision, bank);
}

bool sensor_manager_activate_graph(const computed_profile_t *request, uint32_t revision)
{
    computed_bank_t *bank = NULL;
    if (!computed_bank_create(request, revision, &bank))
        return false;
    if (activate_graph_bank(request->profile, revision, bank))
        return true;
    computed_bank_destroy(bank);
    return false;
}

bool sensor_manager_activate_config(const device_profile_config_t *config, uint32_t revision)
{
    if (!config)
        return false;
    if (g_runtime_storage && config_service_transaction_active() && previous_graph &&
        previous_graph->revision == revision)
    {
        if (!activate_graph_bank(config, revision, previous_graph))
            return false;
        previous_graph = NULL;
        return true;
    }
    if (computed_profile_uses(config, COMPUTED_DRIVER_ID))
    {
        const computed_table_t *table = config_service_definitions(config);
        if (!table)
            return false;
        const computed_profile_t request = {config, table, COMPUTED_WINDOW_BUDGET, true};
        return sensor_manager_activate_graph(&request, revision);
    }
    return activate_graph_bank(config, revision, NULL);
}
#endif

/** @brief Activates the currently-running config-service configuration/revision via sensor_manager_activate_config(). */
static bool sensor_manager_activate_running_config(void)
{
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    /* A transaction frees the definition table only after it has held this
     * mutex, so compile from the table while owning it. */
    if (!sensor_manager_lock())
        return false;
    const device_profile_config_t *config = config_service_get();
    const uint32_t revision = config_service_get_acquisition_revision();
    computed_bank_t *bank = NULL;
    bool ready = !config_service_transaction_active();
    if (ready && computed_profile_uses(config, COMPUTED_DRIVER_ID))
    {
        const computed_profile_t request = {config, config_service_definitions(config),
                                             COMPUTED_WINDOW_BUDGET, true};
        ready = computed_bank_create(&request, revision, &bank);
    }
    sensor_manager_unlock();
    if (ready && activate_graph_bank(config, revision, bank))
        return true;
    computed_bank_destroy(bank);
    return false;
#else
    return sensor_manager_activate_config(config_service_get(),
                                          config_service_get_acquisition_revision());
#endif
}

/**
 * @brief Computes the "SensorTask" poll interval as the minimum
 *        `sample_period_ms` across enabled channels (0 excluded), or the
 *        1000 ms default if none set a period.
 */
static uint32_t sensor_manager_resolve_poll_period_ms(void)
{
    uint32_t period = SENSOR_MANAGER_DEFAULT_POLL_PERIOD_MS;

    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        telemetry_channel_snapshot_t snapshot;

        if (!channel_manager_copy_snapshot_by_index(index, &snapshot) || !snapshot.channel.settings.enabled)
        {
            continue;
        }
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (snapshot.channel.driver == &computed_driver)
            continue;
#endif
        if (snapshot.channel.settings.sample_period_ms != 0u &&
            snapshot.channel.settings.sample_period_ms < period)
        {
            period = snapshot.channel.settings.sample_period_ms;
        }
    }
    return period;
}

/**
 * @brief Forwards each eligible channel's current runtime value to
 *        `history_service_record_channel_sample()`.
 *
 * A channel is eligible only if `TELEMETRY_CHANNEL_FLAG_HISTORIZED` is set,
 * its value type is not `TELEMETRY_CHANNEL_VALUE_STRING` (v0.4.3: string
 * channels are never historized regardless of the flag, matching
 * `history_service`'s own rejection of string writes), quality is GOOD, and
 * the source timestamp is valid. Called once per "SensorTask" iteration
 * after polling.
 */
static void record_sample(size_t index, const telemetry_channel_t *channel)
{
    (void)index;
    history_service_value_t value;
    if ((channel->metadata.flags & TELEMETRY_CHANNEL_FLAG_HISTORIZED) == 0u ||
        channel->metadata.value_type == TELEMETRY_CHANNEL_VALUE_STRING ||
        channel->runtime.quality != SERVICE_QUALITY_GOOD ||
        channel->runtime.source_timestamp_unix_us == TELEMETRY_CHANNEL_SOURCE_TIMESTAMP_INVALID)
        return;
    memcpy(&value, &channel->runtime.value, sizeof(value));
    (void)history_service_record_channel_sample(channel->metadata.id, channel->metadata.value_type, &value,
                                                channel->runtime.quality,
                                                channel->runtime.source_timestamp_unix_us,
                                                channel->settings.history_interval_ms);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
static void computed_pass(uint32_t now, channel_manager_sample_observer_t observer)
{
    if (!active_graph)
        return;
    const uint64_t start_us = computed_now_us();
    if (!channel_manager_capture_computed(active_graph, now))
        return;
    if (computed_now_us() - start_us > 75)
        active_graph->overrun = true;
    else
        computed_evaluate_frame(active_graph, now);
    if (!channel_manager_commit_computed(active_graph, now, observer))
        return;
    for (unsigned i = 0; i < active_graph->graph.count; ++i)
    {
        const unsigned k = active_graph->graph.routes[i].destination;
        if (active_graph->changes[i].publish &&
            channel_manager_copy_snapshot_by_index(k, &active_graph->observer))
            record_sample(k, &active_graph->observer.channel);
    }
}
#endif

static void sensor_manager_record_channel_history(void)
{
    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        telemetry_channel_snapshot_t snapshot;
        const telemetry_channel_t *channel;

        if (!channel_manager_copy_snapshot_by_index(index, &snapshot))
        {
            continue;
        }
        channel = &snapshot.channel;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (channel->driver == &computed_driver)
            continue;
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
        if (channel->driver && channel->driver->asynchronous)
            continue;
#endif
        record_sample(index, channel);
    }
}

#if FIRMWARE_ENABLE_MODBUS_TCP
static bool service_tcp(uint32_t now)
{
    if (!tcp)
        return false;
    mb_schedule_t *s = &tcp->banks[g_active_bank];
    if (!g_initialized || !s->count)
    {
        tcp->draining = true;
        if (mb_transport_stop(&tcp->bus) == MB_STOPPED)
        {
            psram_free(tcp);
            tcp = NULL;
        }
    }
    else if (mb_pump(s,&tcp->bus,tcp->generation,now))
        (void)channel_manager_poll_async(s,now,record_sample);
    const bool degraded = tcp && g_initialized && s->count && mb_finish(s);
    taskENTER_CRITICAL();
    tcp_degraded = degraded;
    taskEXIT_CRITICAL();
    return tcp != NULL;
}
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
static bool service_rtu(uint32_t now)
{
    if (g_rtu && !g_rtu->banks[g_active_bank].count && !config_service_transaction_active())
        release_rtu_storage();
    bool fast = g_rtu && g_initialized && g_rtu->banks[g_active_bank].count != 0;
    if (fast)
    {
        modbus_rtu_schedule_t *s = &g_rtu->banks[g_active_bank];

        if (!s->diagnostics)
        {
            modbus_rtu_diagnostics_t *d = &g_rtu->diagnostics;
            if (!g_rtu->preserve_diagnostics)
            {
                memset(d, 0, sizeof(*d));
                g_rtu->diagnostic_revision = g_applied_config_revision;
                d->first_ms = d->previous_ms = now;
                for (unsigned i = 0; i < s->peer_count; ++i)
                    d->status[i].slave = s->peers[i].slave;
            }
            s->diagnostics = d;
        }
        if (modbus_rtu_pump(s, now))
        {
            (void)channel_manager_poll_async(s, now, record_sample);
            /* A busy slot misses this sample. Never re-date it on
             * a later tick or block the next slave behind its lease. */
            s->ready = 0;
        }
        set_rtu_degraded(modbus_rtu_finish_tick(s, now));
    }
    return fast;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* Keep the absolute local pass deadline. An activation notification wakes
 * the task without granting extra acquisition/history supervision credit. */
static void wait_with_async_drivers(TickType_t *last, TickType_t period)
{
    const TickType_t deadline = *last + period;
    for (;;)
    {
        bool fast = true;
        TickType_t wait = period;
        if (xSemaphoreTake(g_activate_mutex, 0) == pdTRUE)
        {
            if (!config_service_transaction_active() &&
                (!g_initialized || g_applied_config_revision == config_service_get_acquisition_revision()))
            {
                const uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
                fast = false;
#if FIRMWARE_ENABLE_MODBUS_RTU
                fast = service_rtu(now);
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
                fast |= service_tcp(now);
#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
                if (active_graph && (int32_t)(deadline - xTaskGetTickCount()) > 0)
                {
                    if (!computed_wait_ms(active_graph, now) || active_graph->losses)
                        computed_pass(now, NULL);
                    uint32_t ms = computed_wait_ms(active_graph, now);
                    wait = pdMS_TO_TICKS(ms ? ms : 5u);
                    if (!wait)
                        wait = 1;
                }
#endif
            }
            sensor_manager_unlock();
        }
        const TickType_t left = deadline - xTaskGetTickCount();
        if (!left || left > period)
            break;
        const TickType_t step = pdMS_TO_TICKS(5u);
        if (fast && step < wait)
            wait = step;
        (void)ulTaskNotifyTakeIndexed(1, pdTRUE, wait < left ? wait : left);
    }
    *last = deadline;
}
#endif

bool sensor_manager_init(void)
{
    g_initialized = false;
    g_applied_config_revision = 0u;
    g_active_count = 0u;
    g_active_bank = 0u;
    if (!channel_manager_is_ready() || !psram_allocator_is_ready())
    {
        return false;
    }
    if (g_runtime_storage == NULL)
    {
        g_runtime_storage = psram_calloc(1u, sizeof(*g_runtime_storage));
        if (g_runtime_storage == NULL)
        {
            return false;
        }
    }
    if (g_activate_mutex == NULL)
    {
        g_activate_mutex = xSemaphoreCreateMutexStatic(&g_activate_mutex_storage);
        if (g_activate_mutex == NULL)
        {
            return false;
        }
    }
    config_service_set_runtime_apply_callback(sensor_manager_activate_config);
#if RP2_BENCHMARK_PROFILE_ENABLED
    /* The timing store is benchmark-only and reports its own unavailable
     * state.  Sampling must remain available if evidence storage cannot be
     * allocated. */
    (void)benchmark_timing_init();
#endif
    return sensor_manager_activate_running_config();
}

#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
static void poll_board_if_due(TickType_t *last_board)
{
    /* No waiting behind channel activation. Missed samples age out. */
    const TickType_t now = xTaskGetTickCount();
    if ((TickType_t)(now - *last_board) >= configTICK_RATE_HZ &&
        g_activate_mutex && xSemaphoreTake(g_activate_mutex, 0) == pdTRUE)
    {
        board_diagnostics_sample();
        *last_board = now;
        sensor_manager_unlock();
    }
}
#endif

void sensor_manager_task(void *argument)
{
    TickType_t last_wake_time = xTaskGetTickCount();
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
    g_sensor_task = xTaskGetCurrentTaskHandle();
#endif

    (void)argument;
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
    TickType_t last_board = last_wake_time - configTICK_RATE_HZ;
    board_diagnostics_service_init();
#endif
    while (true)
    {
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
        poll_board_if_due(&last_board);
#endif
        if (config_service_get_acquisition_revision() != g_applied_config_revision
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
            && !config_service_transaction_active()
#endif
        )
        {
            (void)sensor_manager_activate_running_config();
        }
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (config_service_transaction_active() || xSemaphoreTake(g_activate_mutex, 0) != pdTRUE)
        {
            wait_with_async_drivers(&last_wake_time, pdMS_TO_TICKS(SENSOR_MANAGER_DEFAULT_POLL_PERIOD_MS));
            continue;
        }
#endif
        if (g_initialized)
        {
#if RP2_BENCHMARK_PROFILE_ENABLED
            /* Control ingress happens before warmup/capture.  The observer
             * is supplied only by this steady-state SensorTask path, so
             * activation's verify polls never contaminate benchmark data. */
            benchmark_timing_sensor_task_process_control();
            const channel_manager_sample_observer_t observer = benchmark_timing_sensor_poll_begin();
            (void)channel_manager_poll_all_observed(
                (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS), observer);
#else
            (void)channel_manager_poll_all((uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
#endif
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#if !RP2_BENCHMARK_PROFILE_ENABLED
            const channel_manager_sample_observer_t observer = NULL;
#endif
            computed_pass(xTaskGetTickCount() * portTICK_PERIOD_MS, observer);
#endif
#if RP2_BENCHMARK_PROFILE_ENABLED
            benchmark_timing_sensor_poll_end();
#endif
#ifdef FIRMWARE_INDUSTRIAL_SUPERVISION
            const board_health_t board = board_diagnostics_health();
            (void)supervision_report(SUPERVISION_ACQUISITION, board.faults || board.unavailable);
#else
            (void)supervision_report(SUPERVISION_ACQUISITION, false);
#endif
            sensor_manager_record_channel_history();
            (void)supervision_report(SUPERVISION_HISTORY, !history_service_poll());
#if RP2_BENCHMARK_PROFILE_ENABLED
            (void)benchmark_timing_dump_if_ready();
#endif
        }
        else
        {
            /* The activation check completed with no usable channel bank. */
            (void)supervision_report(SUPERVISION_ACQUISITION, true);
            (void)supervision_report(SUPERVISION_HISTORY, true);
        }
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        sensor_manager_unlock();
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
        wait_with_async_drivers(&last_wake_time, pdMS_TO_TICKS(sensor_manager_resolve_poll_period_ms()));
#else
        vTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(sensor_manager_resolve_poll_period_ms()));
#endif
    }
}

void sensor_manager_get_snapshot(sensor_manager_snapshot_t *out_snapshot)
{
    telemetry_channel_snapshot_t channel_snapshot;
    const telemetry_channel_t *channel;

    if (out_snapshot == NULL)
    {
        return;
    }
    memset(out_snapshot, 0, sizeof(*out_snapshot));
    out_snapshot->quality = SERVICE_QUALITY_BAD;
    out_snapshot->source_timestamp_unix_us = TELEMETRY_CHANNEL_SOURCE_TIMESTAMP_INVALID;
    if (!g_initialized)
    {
        return;
    }
    /* v0.4.0 temperature compatibility only: this is a projection from the
     * channel registry, not a second runtime sample or a selected primary. */
    if (!channel_manager_copy_snapshot_by_id(DEVICE_CHANNEL_ID_TEMPERATURE_1, &channel_snapshot))
    {
        return;
    }
    channel = &channel_snapshot.channel;
    out_snapshot->enabled = channel->settings.enabled;
    out_snapshot->quality = channel->runtime.quality;
    out_snapshot->source_timestamp_unix_us = channel->runtime.source_timestamp_unix_us;
    if (channel->runtime.source_timestamp_unix_us != TELEMETRY_CHANNEL_SOURCE_TIMESTAMP_INVALID)
    {
        out_snapshot->source_timestamp_epoch_s =
            (uint32_t)(channel->runtime.source_timestamp_unix_us / 1000000u);
    }
    out_snapshot->sample_count = channel->runtime.sample_count;
    out_snapshot->error_count = channel->runtime.error_count;
    out_snapshot->last_update_ms = channel->runtime.last_update_ms;
    if (channel->metadata.value_type == TELEMETRY_CHANNEL_VALUE_FLOAT)
    {
        out_snapshot->temperature_c = channel->runtime.value.f32;
    }
    else if (channel->metadata.value_type == TELEMETRY_CHANNEL_VALUE_DOUBLE)
    {
        out_snapshot->temperature_c = (float)channel->runtime.value.f64;
    }
}
