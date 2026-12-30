/**
 * @file
 * @brief Per-channel PSRAM history ring implementation, mirrored to
 *        `drivers/history_flash_backend.h`; see
 *        services/include/services/history_service.h for the public API
 *        contract.
 *
 * Ownership:
 * `g_store` (PSRAM-allocated array of per-channel rings) and, on device,
 * `g_flash_backend` are owned exclusively by this module. Off-device
 * (host tests), `g_store` points at the static `g_host_store` instead of a
 * PSRAM allocation.
 *
 * Concurrency:
 * `g_history_mutex` (a static FreeRTOS mutex, 10 ms timeout -
 * HISTORY_SERVICE_LOCK_TIMEOUT_MS) limits the wait for the lock. Normal
 * writes update a single ring and reads copy one bounded chunk. A first
 * claim can also reconcile pending owners and restore Flash cursors -
 * see history_service_read_channel_samples() for the generation-based
 * consistency check this enables. The Flash append in
 * history_service_record_channel_sample() happens strictly after the PSRAM
 * write and its lock are released, so a slow Flash program/erase can never
 * block other channels' PSRAM reads/writes. See
 * docs/code/state-ownership.md ("История") for the authoritative
 * description of this locking discipline.
 */
#include "services/history_service.h"
#include "services/ota_boot_window.h"

#include <string.h>

#include <FreeRTOS.h>
#include <semphr.h>
#include <task.h>

#include "psram_allocator.h"
#include "services/channel_manager.h"

#if defined(PICO_ON_DEVICE)
#include "drivers/history_flash_backend.h"
#include "services/config_service.h"
#endif

/**
 * @brief One channel's fixed-capacity PSRAM sample ring plus its Flash
 *        persistence status.
 *
 * An empty `channel_id[0] == '\0'` marks an unclaimed slot. `generation` is
 * bumped whenever a write evicts the current oldest sample (i.e. the ring
 * is full and wraps); readers use it to detect a stale continuation point
 * or a mid-scan eviction (see history_service_read_channel_samples()).
 */
_Static_assert(HISTORY_SERVICE_CHANNEL_CAPACITY <= UINT16_MAX, "History ring index width");
_Static_assert(HISTORY_SERVICE_MAX_CHANNELS <= 32, "History ownership mask width");
typedef struct
{
    char channel_id[HISTORY_SERVICE_CHANNEL_ID_MAX_LEN]; /* empty string => unclaimed slot */
    telemetry_channel_value_type_t value_type;
    uint16_t count;
    uint16_t write_index;
#if defined(PICO_ON_DEVICE)
    uint32_t owner_hash; /* ID and source, retained even while the ring is dormant. */
    uint32_t previous_hash; /* durable owner until the replacement writes a page */
#endif
    uint32_t generation; /* bumped whenever a write evicts the current oldest sample */
    uint32_t last_recorded_ms;
    history_service_restore_status_t restore_status;
    history_service_channel_sample_t samples[HISTORY_SERVICE_CHANNEL_CAPACITY];
} history_service_channel_ring_t;

/** @brief Fixed array of HISTORY_SERVICE_MAX_CHANNELS independent channel rings; the service's entire PSRAM-resident state. */
typedef struct
{
    history_service_channel_ring_t channels[HISTORY_SERVICE_MAX_CHANNELS];
    uint32_t binding_seed;
    uint32_t evictions;
#if defined(PICO_ON_DEVICE)
    uint32_t owners; /* one bit per reserved ring, including hash zero */
    uint32_t pending; /* replacement has yet to confirm physical ownership */
    uint8_t slot[HISTORY_SERVICE_MAX_CHANNELS]; /* ring to physical slot permutation */
#endif
} history_service_store_t;

static history_service_store_t *g_store;
#if !defined(PICO_ON_DEVICE)
static history_service_store_t g_host_store;
#endif
/* InitTask hands initial allocation failure to SensorTask. Readers see
 * the completed store only after binding and scanning all channels. */
static _Atomic bool g_initialized = false;
static TickType_t g_last_init_attempt;

/* Bounds every lock hold to O(1) (write/claim/lookup) or to one bounded
 * chunk of a single channel's ring (read). Never held across a whole
 * channel scan, and never across more than one channel. */
static StaticSemaphore_t g_history_mutex_storage;
static SemaphoreHandle_t g_history_mutex;
#define HISTORY_SERVICE_LOCK_TIMEOUT_MS 10u

#if defined(PICO_ON_DEVICE)
static history_flash_backend_t g_flash_backend;
static bool g_flash_ready = false;
#endif

/** @brief Acquires `g_history_mutex` with a 10 ms timeout. @return true if acquired; false on timeout or if the mutex was never created. */
static bool history_service_lock(void)
{
    return g_history_mutex != NULL &&
           xSemaphoreTake(g_history_mutex, pdMS_TO_TICKS(HISTORY_SERVICE_LOCK_TIMEOUT_MS)) == pdTRUE;
}

/** @brief Releases `g_history_mutex`. @note Must only be called after a successful history_service_lock(). */
static void history_service_unlock(void)
{
    (void)xSemaphoreGive(g_history_mutex);
}

/** @brief Checks that @p channel_id is non-NULL, non-empty, and NUL-terminated within HISTORY_SERVICE_CHANNEL_ID_MAX_LEN. */
static bool history_service_channel_id_is_bounded(const char *channel_id)
{
    size_t length = 0u;

    if (channel_id == NULL)
    {
        return false;
    }
    while (length < HISTORY_SERVICE_CHANNEL_ID_MAX_LEN && channel_id[length] != '\0')
    {
        ++length;
    }
    return length > 0u && length < HISTORY_SERVICE_CHANNEL_ID_MAX_LEN;
}

/** @brief NULL-safe string equality check for channel ids. */
static bool history_service_ids_equal(const char *lhs, const char *rhs)
{
    return lhs != NULL && rhs != NULL && strcmp(lhs, rhs) == 0;
}

/* Reserve a fresh generation range even when the ID moves to a different
 * slot. Descending cursors also include the number of retained samples. */
static void history_release_ring_locked(size_t index)
{
    g_store->binding_seed += g_store->evictions + HISTORY_SERVICE_CHANNEL_CAPACITY + 1u;
    g_store->evictions = 0;
    history_service_channel_ring_t *ring = &g_store->channels[index];
#if defined(PICO_ON_DEVICE)
    const uint32_t owner = ring->owner_hash;
    const uint32_t previous = ring->previous_hash;
#endif
    memset(ring, 0, sizeof(*ring));
    ring->generation = g_store->binding_seed;
#if defined(PICO_ON_DEVICE)
    ring->owner_hash = owner;
    ring->previous_hash = previous;
    if (g_flash_ready)
        (void)history_flash_backend_bind_channel(&g_flash_backend, g_store->slot[index], NULL);
#endif
}

/**
 * @brief Finds the ring slot bound to @p channel_id.
 * @return Slot index, or HISTORY_SERVICE_MAX_CHANNELS if no ring is bound to this id.
 * @note Caller must hold the lock. Bounded to HISTORY_SERVICE_MAX_CHANNELS.
 */
static size_t history_lookup_id_locked(const char *channel_id)
{
    for (size_t index = 0u; index < HISTORY_SERVICE_MAX_CHANNELS; ++index)
    {
        if (g_store->channels[index].channel_id[0] != '\0' &&
            history_service_ids_equal(g_store->channels[index].channel_id, channel_id))
        {
            return index;
        }
    }
    return HISTORY_SERVICE_MAX_CHANNELS;
}

#if defined(PICO_ON_DEVICE)
static uint32_t history_identity(const char *id)
{
    return history_flash_backend_id_hash(id) ^ config_service_history_source(id);
}
#endif

static size_t history_service_find_ring_locked(const char *id)
{
    const size_t index = history_lookup_id_locked(id);
#if defined(PICO_ON_DEVICE)
    /* A post-commit clear may have timed out. Never read or append through
     * an old binding; the next writer restores the current source first. */
    if (index != HISTORY_SERVICE_MAX_CHANNELS &&
        g_store->channels[index].owner_hash != history_identity(id))
    {
        history_release_ring_locked(index);
        return HISTORY_SERVICE_MAX_CHANNELS;
    }
#endif
    return index;
}

#if defined(PICO_ON_DEVICE)
/* At capacity reclaim only dormant slots whose source has left the
 * configured registry. A disabled history flag does not release ownership. */
static size_t history_reclaimable_slot(uint32_t dormant)
{
    for (size_t i = 0; dormant && i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        telemetry_channel_snapshot_t snapshot;
        if (!channel_manager_copy_snapshot_by_index(i, &snapshot))
            continue;
        const uint32_t hash = history_identity(snapshot.channel.metadata.id);
        for (size_t j = 0; j < HISTORY_SERVICE_MAX_CHANNELS; ++j)
            if ((dormant & (1u << j)) && g_store->channels[j].owner_hash == hash)
                dormant &= ~(1u << j);
    }
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
        if (dormant & (1u << i))
            return i;
    return HISTORY_SERVICE_MAX_CHANNELS;
}

/* Look up the source before considering any free slot. Never bind a
 * second live ID to a hash already in use, even on a hash collision. */
static size_t history_available_ring(uint32_t hash)
{
    size_t available = HISTORY_SERVICE_MAX_CHANNELS;
    uint32_t dormant = 0;
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        const history_service_channel_ring_t *ring = &g_store->channels[i];
        if (!(g_store->owners & (1u << i)))
        {
            if (available == HISTORY_SERVICE_MAX_CHANNELS)
                available = i;
        }
        else if (ring->owner_hash == hash)
            return ring->channel_id[0] ? HISTORY_SERVICE_MAX_CHANNELS : i;
        else if (!ring->channel_id[0])
            dormant |= 1u << i;
    }
    return available < HISTORY_SERVICE_MAX_CHANNELS ? available : history_reclaimable_slot(dormant);
}

/* A successful append may only have staged a sample. Resolve a pending
 * handoff from the media when the previous identity returns or the RAM
 * binding was cleared. A read failure must never authorize a second slot. */
static bool history_pending_owner(uint32_t hash, size_t *borrower)
{
    *borrower = HISTORY_SERVICE_MAX_CHANNELS;
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        history_service_channel_ring_t *ring = &g_store->channels[i];
        if (!(g_store->pending & (1u << i)) || (ring->channel_id[0] && ring->previous_hash != hash))
            continue;
        history_flash_owner_t owner;
        const history_flash_backend_result_t result =
            history_flash_backend_slot_info(&g_flash_backend, g_store->slot[i], &owner);
        /* Even the original reservation may have ended before page one. */
        if (result == HISTORY_FLASH_BACKEND_NOT_BOUND)
        {
            g_store->pending &= ~(1u << i);
            if (!ring->channel_id[0])
                g_store->owners &= ~(1u << i);
            continue;
        }
        if (result != HISTORY_FLASH_BACKEND_OK)
            return false;
        if (!ring->channel_id[0] || owner.hash == ring->owner_hash)
        {
            ring->owner_hash = owner.hash;
            g_store->pending &= ~(1u << i);
        }
        else if (owner.hash == hash)
            *borrower = i;
        else
            return false;
    }
    return true;
}

/* Keep the live ring and its read cursors in place. Only the writer's
 * physical slot and its uncommitted page move. Publish after success. */
static bool history_move_pending(size_t borrower, size_t target)
{
    history_flash_backend_scan_entry_t *scratch =
        psram_malloc(HISTORY_SERVICE_CHANNEL_CAPACITY * sizeof(*scratch));
    if (!scratch)
        return false;
    const uint8_t from = g_store->slot[borrower], to = g_store->slot[target];
    const history_flash_backend_result_t result = history_flash_backend_move_pending(
        &g_flash_backend, from, to, scratch, HISTORY_SERVICE_CHANNEL_CAPACITY);
    psram_free(scratch);
    if (result != HISTORY_FLASH_BACKEND_OK)
        return false;
    g_store->slot[borrower] = to;
    g_store->slot[target] = from;
    g_store->channels[borrower].previous_hash = g_store->channels[target].owner_hash;
    if (!(g_store->owners & (1u << target)))
        g_store->pending &= ~(1u << borrower);
    return true;
}

static size_t history_owner_slot(uint32_t hash)
{
    size_t borrower;
    if (!history_pending_owner(hash, &borrower))
        return HISTORY_SERVICE_MAX_CHANNELS;
    const size_t index = history_available_ring(hash);
    if (index == HISTORY_SERVICE_MAX_CHANNELS)
        return index;
    history_service_channel_ring_t *ring = &g_store->channels[index];
    if (borrower < HISTORY_SERVICE_MAX_CHANNELS)
    {
        if (!history_move_pending(borrower, index))
            return HISTORY_SERVICE_MAX_CHANNELS;
    }
    else if (g_flash_ready && (g_store->owners & (1u << index)) && ring->owner_hash != hash)
    {
        ring->previous_hash = ring->owner_hash;
        g_store->pending |= 1u << index;
    }
    return index;
}
#endif

/* Called with the history mutex held. Slot identity is independent of
 * registry order, including after a flag-only edit or a channel move. */
static size_t history_service_claim_ring_locked(const char *channel_id,
                                                 telemetry_channel_value_type_t value_type)
{
#if defined(PICO_ON_DEVICE)
    const uint32_t hash = history_identity(channel_id);
    const size_t index = history_owner_slot(hash);
#else
    size_t index = 0;
    while (index < HISTORY_SERVICE_MAX_CHANNELS && g_store->channels[index].channel_id[0])
        ++index;
#endif
    if (index == HISTORY_SERVICE_MAX_CHANNELS)
        return index;
    history_service_channel_ring_t *ring = &g_store->channels[index];
#if defined(PICO_ON_DEVICE)
    ring->owner_hash = hash;
    g_store->owners |= 1u << index;
#endif
    memcpy(ring->channel_id, channel_id, strlen(channel_id) + 1u);
    ring->value_type = value_type;
    ring->count = 0u;
    ring->write_index = 0u;
    ring->generation = g_store->binding_seed;
    ring->last_recorded_ms = 0u;
    ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_READY;
    return index;
}

/**
 * @brief Appends @p sample to @p ring's write position, advancing (wrapping)
 *        the write index and bumping `count`/`generation` as appropriate.
 *
 * Once `count` reaches HISTORY_SERVICE_CHANNEL_CAPACITY, every further push
 * overwrites the oldest retained sample and bumps `generation` - this is
 * the ring's wraparound point. Rebinding also changes the generation.
 * @note Caller must hold the lock. O(1).
 */
static void history_service_push_locked(history_service_channel_ring_t *ring,
                                        const history_service_channel_sample_t *sample)
{
    ring->samples[ring->write_index] = *sample;
    ring->write_index = (ring->write_index + 1u) % HISTORY_SERVICE_CHANNEL_CAPACITY;
    if (ring->count < HISTORY_SERVICE_CHANNEL_CAPACITY)
    {
        ring->count++;
    }
    else
    {
        ring->generation++;
        g_store->evictions++;
    }
}

/** @brief Checks whether a channel snapshot is eligible for historization: `HISTORIZED` flag set, non-STRING value type, and a bounded id. */
static bool history_service_channel_is_historizable(const telemetry_channel_snapshot_t *snapshot)
{
    const telemetry_channel_t *channel = &snapshot->channel;

    return (channel->metadata.flags & TELEMETRY_CHANNEL_FLAG_HISTORIZED) != 0u &&
           channel->metadata.value_type != TELEMETRY_CHANNEL_VALUE_STRING &&
           history_service_channel_id_is_bounded(channel->metadata.id);
}

#if defined(PICO_ON_DEVICE)
/** @brief Closure passed to history_flash_backend_restore()'s callback, identifying which PSRAM ring to restore into. */
typedef struct
{
    history_service_channel_ring_t *ring;
} history_service_restore_context_t;

/**
 * @brief Flash-backend restore callback: pushes one recovered Flash record
 *        into the corresponding PSRAM ring.
 *
 * Invoked by `history_flash_backend_restore()` (from history_service_init(),
 * on-device only) once per recovered record, in the backend's chosen order.
 * Defensively drops a record whose encoded value type does not match the
 * currently configured channel type, even though the record already passed
 * the backend's own CRC/validity check - a type mismatch means the channel
 * was reconfigured to a different type since the record was written.
 * `recorded_at_ms` is set to 0 because the local monotonic clock is not
 * reconstructible across reboot; debounce for restored channels effectively
 * keys off the next live write only.
 *
 * @param user_context A `history_service_restore_context_t*`; ignored (no-op) if NULL or its `ring` is NULL.
 * @param record Decoded Flash record; ignored (no-op) if NULL.
 * @note Calls history_service_push_locked() (normally lock-required)
 *       *without* holding `g_history_mutex`: history_service_init() runs
 *       the whole Flash bind/restore pass outside the mutex (backend I/O
 *       may be slow) and before setting `g_initialized = true`, so no
 *       concurrent reader/writer can observe the ring mid-restore - see
 *       the comment above the `#if defined(PICO_ON_DEVICE)` restore block
 *       in history_service_init().
 */
static void history_service_restore_sample(void *user_context, const history_flash_backend_record_t *record)
{
    history_service_restore_context_t *context = (history_service_restore_context_t *)user_context;
    history_service_channel_sample_t sample = {0};

    if (context == NULL || context->ring == NULL || record == NULL)
    {
        return;
    }
    if (record->value_type != context->ring->value_type)
    {
        /* Defensive: a hash-verified record whose encoded type does not
         * match the currently configured channel type is not trusted. */
        return;
    }
    memcpy(&sample.value, &record->value, sizeof(sample.value));
    sample.value_type = record->value_type;
    sample.quality = record->quality;
    sample.source_timestamp_unix_us = record->source_timestamp_unix_us;
    sample.recorded_at_ms = 0u; /* Not reconstructible across reboot; debounce keys off the next live write only. */
    history_service_push_locked(context->ring, &sample);
}

/* Called exclusively during boot or under the history mutex on a new
 * claim. Both paths must derive the same identity from the running profile. */
static void restore_channel(size_t index, history_flash_backend_scan_entry_t *scratch, bool lazy)
{
    history_service_channel_ring_t *ring = &g_store->channels[index];
    const uint32_t source = ring->owner_hash ^ history_flash_backend_id_hash(ring->channel_id);
    if (history_flash_backend_bind_source(&g_flash_backend, g_store->slot[index], ring->channel_id, source) !=
        HISTORY_FLASH_BACKEND_OK)
    {
        ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_FLASH_BIND_FAILED;
        return;
    }
    /* Boot shares one buffer across all slots. A later claim owns its buffer. */
    if (lazy)
        scratch = psram_malloc(HISTORY_SERVICE_CHANNEL_CAPACITY * sizeof(*scratch));
    if (scratch == NULL)
    {
        ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_SCRATCH_ALLOCATION_FAILED;
        return;
    }
    history_service_restore_context_t context = {.ring = ring};
    if (history_flash_backend_restore(&g_flash_backend, g_store->slot[index], scratch,
                                      HISTORY_SERVICE_CHANNEL_CAPACITY, history_service_restore_sample,
                                      &context) != HISTORY_FLASH_BACKEND_OK)
        ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_FLASH_RESTORE_FAILED;
    if (lazy)
        psram_free(scratch);
}
#endif

#if defined(PICO_ON_DEVICE)
/* Previous builds could write the same source into multiple slots after
 * a registry move. Select one canonical slot by the last valid source UTC.
 * On equal timestamps the lower slot wins. Sequences are slot-local. */
static bool history_discover_owners(uint32_t *hashes, uint32_t *owners)
{
    uint64_t latest[HISTORY_SERVICE_MAX_CHANNELS];
    *owners = 0;
    for (unsigned i = 0; g_flash_ready && i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        history_flash_owner_t owner;
        const history_flash_backend_result_t result =
            history_flash_backend_slot_info(&g_flash_backend, (uint8_t)i, &owner);
        if (result == HISTORY_FLASH_BACKEND_NOT_BOUND)
            continue;
        if (result != HISTORY_FLASH_BACKEND_OK)
            return false;
        hashes[i] = owner.hash;
        latest[i] = owner.timestamp_us;
        *owners |= 1u << i;
        for (unsigned j = 0; j < i; ++j)
        {
            if ((*owners & (1u << j)) && hashes[j] == hashes[i])
            {
                const unsigned loser = latest[i] > latest[j] ? j : i;
                *owners &= ~(1u << loser);
                break;
            }
        }
    }
    return true;
}
#endif

/* Release the large snapshot frame before a full store requires another
 * registry pass to reclaim a dormant slot. */
static bool history_configured_channel(size_t index, char *id, telemetry_channel_value_type_t *type)
{
    telemetry_channel_snapshot_t snapshot;
    if (!channel_manager_copy_snapshot_by_index(index, &snapshot) ||
        !history_service_channel_is_historizable(&snapshot))
        return false;
    const telemetry_channel_metadata_t *metadata = &snapshot.channel.metadata;
    memcpy(id, metadata->id, strlen(metadata->id) + 1u);
    *type = metadata->value_type;
    return true;
}

static bool history_bind_configured_locked(void)
{
    char id[HISTORY_SERVICE_CHANNEL_ID_MAX_LEN];
    telemetry_channel_value_type_t type;
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        if (!history_configured_channel(i, id, &type))
            continue;
        if (history_service_claim_ring_locked(id, type) == HISTORY_SERVICE_MAX_CHANNELS)
            return false;
    }
    return true;
}

#if defined(PICO_ON_DEVICE)
static void history_restore_bindings(void)
{
    /* Share one temporary restore buffer. A failed allocation is reported
     * by restore_channel for each bound ring, as on first use. */
    history_flash_backend_scan_entry_t *scratch = g_flash_ready
        ? psram_malloc(HISTORY_SERVICE_CHANNEL_CAPACITY * sizeof(*scratch)) : NULL;
    for (size_t index = 0; index < HISTORY_SERVICE_MAX_CHANNELS; ++index)
    {
        history_service_channel_ring_t *ring = &g_store->channels[index];
        if (!g_flash_ready)
            ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_FLASH_UNAVAILABLE;
        else if (!ring->channel_id[0])
            (void)history_flash_backend_bind_channel(&g_flash_backend, g_store->slot[index], NULL);
        else
            restore_channel(index, scratch, false);
    }
    if (scratch)
        psram_free(scratch);
}
#endif

bool history_service_init(void)
{
    g_last_init_attempt = xTaskGetTickCount();
    if (g_history_mutex == NULL)
    {
        g_history_mutex = xSemaphoreCreateMutexStatic(&g_history_mutex_storage);
        if (g_history_mutex == NULL)
        {
            return false;
        }
    }
    if (g_store == NULL)
    {
#if defined(PICO_ON_DEVICE)
        if (!psram_allocator_is_ready())
        {
            return false;
        }
        g_store = psram_calloc(1u, sizeof(*g_store));
        if (g_store == NULL)
        {
            return false;
        }
#else
        g_store = &g_host_store;
#endif
    }
    g_initialized = false;
#if defined(PICO_ON_DEVICE)
    /* Discovery is read-only and runs outside the mutex. On I/O failure
     * leave recording disabled until the existing poll retry succeeds. */
    history_flash_backend_init_flash(&g_flash_backend);
    g_flash_ready = g_flash_backend.ready;
    uint32_t hashes[HISTORY_SERVICE_MAX_CHANNELS], owners;
    if (!history_discover_owners(hashes, &owners))
        return false;
#endif
    if (!history_service_lock())
    {
        return false;
    }
    memset(g_store, 0, sizeof(*g_store));
#if defined(PICO_ON_DEVICE)
    g_store->owners = owners;
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        g_store->slot[i] = (uint8_t)i;
        if (owners & (1u << i))
            g_store->channels[i].owner_hash = hashes[i];
    }
#endif
    const bool bound = history_bind_configured_locked();
    history_service_unlock();
    if (!bound)
        return false;

#if defined(PICO_ON_DEVICE)
    history_restore_bindings();
#endif

    /* Publish only after restore. A concurrent HistoryRead during recovery
     * sees NOT_INITIALIZED until the entire store is ready. */
    g_initialized = true;
    return true;
}

bool history_service_poll(void)
{
    if (!g_initialized)
    {
        if ((TickType_t)(xTaskGetTickCount() - g_last_init_attempt) < pdMS_TO_TICKS(30000u) ||
            ota_boot_window_is_unconfirmed() || !history_service_init())
            return false;
    }
    if (!history_service_lock())
        return false;
    bool healthy = true;
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
    {
        const history_service_channel_ring_t *ring = &g_store->channels[i];
        if (ring->channel_id[0] && ring->restore_status != HISTORY_SERVICE_RESTORE_STATUS_READY)
        {
            healthy = false;
            break;
        }
    }
    history_service_unlock();
    return healthy;
}

void history_service_reset(void)
{
    if (g_store == NULL)
    {
        return;
    }
    if (!history_service_lock())
    {
        return;
    }
    for (size_t i = 0; i < HISTORY_SERVICE_MAX_CHANNELS; ++i)
        if (g_store->channels[i].channel_id[0])
            history_release_ring_locked(i);
    g_store->binding_seed = 0;
    g_store->evictions = 0;
    history_service_unlock();
}

history_service_restore_status_t history_service_get_channel_restore_status(const char *channel_id)
{
    size_t ring_index;
    history_service_restore_status_t status = HISTORY_SERVICE_RESTORE_STATUS_CHANNEL_NOT_BOUND;

    if (!g_initialized)
    {
        return HISTORY_SERVICE_RESTORE_STATUS_NOT_INITIALIZED;
    }
    if (!history_service_channel_id_is_bounded(channel_id))
    {
        return HISTORY_SERVICE_RESTORE_STATUS_CHANNEL_NOT_BOUND;
    }
    if (!history_service_lock())
    {
        return HISTORY_SERVICE_RESTORE_STATUS_LOCK_BUSY;
    }
    ring_index = history_service_find_ring_locked(channel_id);
    if (ring_index != HISTORY_SERVICE_MAX_CHANNELS)
    {
        status = g_store->channels[ring_index].restore_status;
    }
    history_service_unlock();
    return status;
}

/* Restore a newly claimed slot before its first live sample. Existing
 * rings have already completed their boot or first-use restore pass. */
static size_t history_service_recording_slot_locked(const char *id, telemetry_channel_value_type_t type)
{
    size_t index = history_service_find_ring_locked(id);
    if (index != HISTORY_SERVICE_MAX_CHANNELS)
        return index;

    index = history_service_claim_ring_locked(id, type);
#if defined(PICO_ON_DEVICE)
    if (index != HISTORY_SERVICE_MAX_CHANNELS)
    {
        if (g_flash_ready)
            restore_channel(index, NULL, true);
        else
            g_store->channels[index].restore_status = HISTORY_SERVICE_RESTORE_STATUS_FLASH_UNAVAILABLE;
    }
#endif
    return index;
}

static bool history_service_record_locked(size_t index, const history_service_channel_sample_t *sample,
                                          uint32_t interval_ms)
{
    if (index == HISTORY_SERVICE_MAX_CHANNELS)
        return false;

    history_service_channel_ring_t *ring = &g_store->channels[index];
    if (ring->value_type != sample->value_type)
        return false;
    if (ring->count != 0u && ring->last_recorded_ms != 0u &&
        (uint32_t)(sample->recorded_at_ms - ring->last_recorded_ms) < interval_ms)
        return false;

    history_service_push_locked(ring, sample);
    ring->last_recorded_ms = sample->recorded_at_ms;
    return true;
}

#if defined(PICO_ON_DEVICE)
static bool history_service_may_append_locked(size_t index)
{
    const history_service_channel_ring_t *ring = &g_store->channels[index];
    return ring->restore_status == HISTORY_SERVICE_RESTORE_STATUS_READY ||
           ring->restore_status == HISTORY_SERVICE_RESTORE_STATUS_FLASH_APPEND_FAILED;
}

/* The sample already belongs to the RAM ring. Keep slow Flash operations
 * outside the mutex and only reacquire it to publish persistence status. */
static void history_service_persist_sample(size_t index, const history_service_channel_sample_t *sample)
{
    if (!g_flash_ready || ota_boot_window_is_unconfirmed())
        return;

    history_flash_backend_record_t record;
    memcpy(&record.value, &sample->value, sizeof(record.value));
    record.value_type = sample->value_type;
    record.quality = sample->quality;
    record.source_timestamp_unix_us = sample->source_timestamp_unix_us;
    const history_flash_backend_result_t result =
        history_flash_backend_append(&g_flash_backend, g_store->slot[index], &record);

    if (!history_service_lock())
        return;
    history_service_channel_ring_t *ring = &g_store->channels[index];
    if (result != HISTORY_FLASH_BACKEND_OK)
        ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_FLASH_APPEND_FAILED;
    else if (ring->restore_status == HISTORY_SERVICE_RESTORE_STATUS_FLASH_APPEND_FAILED)
        /* A later successful append clears only a transient append failure. */
        ring->restore_status = HISTORY_SERVICE_RESTORE_STATUS_READY;
    history_service_unlock();
}
#endif

bool history_service_record_channel_sample(const char *channel_id,
                                            telemetry_channel_value_type_t value_type,
                                            const history_service_value_t *value,
                                            service_quality_t quality,
                                            uint64_t source_timestamp_unix_us,
                                            uint32_t record_interval_ms)
{
    const uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (!g_initialized || !history_service_channel_id_is_bounded(channel_id) || value == NULL ||
        record_interval_ms == 0u || quality != SERVICE_QUALITY_GOOD ||
        value_type == TELEMETRY_CHANNEL_VALUE_STRING ||
        source_timestamp_unix_us == TELEMETRY_CHANNEL_SOURCE_TIMESTAMP_INVALID)
    {
        return false;
    }

    if (!history_service_lock())
    {
        return false;
    }

    const size_t index = history_service_recording_slot_locked(channel_id, value_type);
    const history_service_channel_sample_t sample = {
        .value = *value,
        .value_type = value_type,
        .quality = quality,
        .source_timestamp_unix_us = source_timestamp_unix_us,
        .recorded_at_ms = now_ms,
    };
    const bool recorded = history_service_record_locked(index, &sample, record_interval_ms);
#if defined(PICO_ON_DEVICE)
    const bool may_append = recorded && history_service_may_append_locked(index);
#endif
    history_service_unlock();

#if defined(PICO_ON_DEVICE)
    if (may_append)
        history_service_persist_sample(index, &sample);
#endif
    return recorded;
}

bool history_service_get_channel_generation(const char *channel_id, uint32_t *out_generation)
{
    size_t ring_index;
    bool found = false;

    if (!g_initialized || channel_id == NULL)
    {
        return false;
    }
    if (!history_service_lock())
    {
        return false;
    }
    ring_index = history_service_find_ring_locked(channel_id);
    if (ring_index != HISTORY_SERVICE_MAX_CHANNELS)
    {
        found = true;
        if (out_generation != NULL)
        {
            *out_generation = g_store->channels[ring_index].generation;
        }
    }
    history_service_unlock();
    return found;
}

/**
 * @brief Checks whether a sample's source timestamp (converted to Unix
 *        seconds) falls within [@p start_epoch_s, @p end_epoch_s].
 *
 * Both bounds 0 means unbounded (always matches). A single zero bound means
 * "open" on that side only. If both are nonzero but out of order, the
 * smaller/larger are used as the effective lower/upper bound (order-
 * tolerant), so a caller-swapped range still produces a sane inclusive
 * window rather than always failing to match.
 */
static bool history_service_sample_in_range(uint64_t sample_timestamp_unix_us,
                                            uint32_t start_epoch_s,
                                            uint32_t end_epoch_s)
{
    const uint64_t sample_epoch_s = sample_timestamp_unix_us / 1000000u;
    uint32_t lower_bound = 0u;
    uint32_t upper_bound = 0u;

    if (start_epoch_s == 0u && end_epoch_s == 0u)
    {
        return true;
    }
    if (start_epoch_s == 0u)
    {
        return sample_epoch_s <= end_epoch_s;
    }
    if (end_epoch_s == 0u)
    {
        return sample_epoch_s >= start_epoch_s;
    }
    lower_bound = start_epoch_s < end_epoch_s ? start_epoch_s : end_epoch_s;
    upper_bound = start_epoch_s > end_epoch_s ? start_epoch_s : end_epoch_s;
    return sample_epoch_s >= lower_bound && sample_epoch_s <= upper_bound;
}

typedef struct
{
    size_t index;
    size_t count;
    size_t oldest;
    uint32_t generation;
} history_read_snapshot_t;

typedef struct
{
    history_service_channel_sample_t *samples;
    size_t limit;
    size_t skip;
    size_t collected;
} history_read_page_t;

typedef enum
{
    HISTORY_READ_DONE,
    HISTORY_READ_MORE,
    HISTORY_READ_BUSY
} history_read_result_t;

static size_t history_read_limit(size_t requested, size_t capacity)
{
    const size_t limit = requested == 0u || requested > capacity ? capacity : requested;
    return limit > HISTORY_SERVICE_MAX_RETURN_COUNT ? HISTORY_SERVICE_MAX_RETURN_COUNT : limit;
}

/* A missing channel is an empty result. Only lock contention requires a retry. */
static bool history_read_snapshot(const char *id, history_read_snapshot_t *snapshot)
{
    if (!history_service_lock())
        return false;

    snapshot->index = history_service_find_ring_locked(id);
    /* Invalidate the old cursor even before the first replacement sample. */
    snapshot->generation = g_store->binding_seed;
    if (snapshot->index != HISTORY_SERVICE_MAX_CHANNELS)
    {
        const history_service_channel_ring_t *ring = &g_store->channels[snapshot->index];
        snapshot->count = ring->count;
        snapshot->oldest = ring->count >= HISTORY_SERVICE_CHANNEL_CAPACITY ? ring->write_index : 0u;
        snapshot->generation = ring->generation;
    }
    history_service_unlock();
    return true;
}

/* Caller holds the mutex. An eviction changes the physical mapping, so
 * validate the generation under the same lock as the bounded copy. */
static bool history_copy_chunk_locked(const history_read_snapshot_t *snapshot, bool descending,
                                      size_t scanned, history_service_channel_sample_t *chunk,
                                      size_t count)
{
    const history_service_channel_ring_t *ring = &g_store->channels[snapshot->index];
    if (ring->generation != snapshot->generation)
        return false;

    for (size_t i = 0u; i < count; ++i)
    {
        const size_t position = scanned + i;
        const size_t offset = descending ? snapshot->count - 1u - position : position;
        chunk[i] = ring->samples[(snapshot->oldest + offset) % HISTORY_SERVICE_CHANNEL_CAPACITY];
    }
    return true;
}

/* A full page needs a continuation only when another match exists. */
static bool history_collect_chunk(history_read_page_t *page, const history_service_channel_sample_t *chunk,
                                  size_t count, uint32_t start_epoch_s, uint32_t end_epoch_s)
{
    for (size_t i = 0u; i < count; ++i)
    {
        if (!history_service_sample_in_range(chunk[i].source_timestamp_unix_us, start_epoch_s, end_epoch_s))
            continue;
        if (page->skip != 0u)
        {
            --page->skip;
            continue;
        }
        if (page->collected == page->limit)
            return true;
        page->samples[page->collected++] = chunk[i];
    }
    return false;
}

static history_read_result_t history_scan_page(const history_read_snapshot_t *snapshot,
                                                history_read_page_t *page, const char *channel_id,
                                                uint32_t start_epoch_s, uint32_t end_epoch_s, bool descending)
{
#if defined(HISTORY_SERVICE_TEST_HOOKS)
    /* Both writer interleavings must run outside the history mutex. */
    extern void history_service_test_before_scan(const char *channel_id);
    extern void history_service_test_after_chunk(const char *channel_id, size_t chunk_start_scanned);
    history_service_test_before_scan(channel_id);
#else
    (void)channel_id;
#endif

    size_t scanned = 0u;
    while (scanned < snapshot->count)
    {
        history_service_channel_sample_t chunk[HISTORY_SERVICE_READ_CHUNK_SAMPLES];
        const size_t remaining = snapshot->count - scanned;
        const size_t count = remaining < HISTORY_SERVICE_READ_CHUNK_SAMPLES ?
                             remaining : HISTORY_SERVICE_READ_CHUNK_SAMPLES;
        if (!history_service_lock())
            return scanned == 0u ? HISTORY_READ_BUSY : HISTORY_READ_MORE;

        const bool valid = history_copy_chunk_locked(snapshot, descending, scanned, chunk, count);
        history_service_unlock();
        /* Preserve an already copied prefix and its original generation.
         * With no matches yet, a changed mapping requires a fresh scan. */
        if (!valid)
            return page->collected == 0u ? HISTORY_READ_BUSY : HISTORY_READ_MORE;

#if defined(HISTORY_SERVICE_TEST_HOOKS)
        history_service_test_after_chunk(channel_id, scanned);
#endif
        if (history_collect_chunk(page, chunk, count, start_epoch_s, end_epoch_s))
            return HISTORY_READ_MORE;
        scanned += count;
    }
    return HISTORY_READ_DONE;
}

size_t history_service_read_channel_samples(const char *channel_id,
                                            uint32_t start_epoch_s,
                                            uint32_t end_epoch_s,
                                            bool descending,
                                            size_t max_samples,
                                            size_t skip_matches,
                                            history_service_channel_sample_t *out_samples,
                                            size_t out_capacity,
                                            uint32_t *out_generation,
                                            bool *out_more,
                                            bool *out_busy)
{
    history_read_snapshot_t snapshot = {0};
    history_read_page_t page = {
        .samples = out_samples,
        .limit = history_read_limit(max_samples, out_capacity),
        .skip = skip_matches,
    };
    history_read_result_t result = HISTORY_READ_DONE;

    if (g_initialized && channel_id != NULL && out_samples != NULL && out_capacity != 0u)
    {
        if (!history_read_snapshot(channel_id, &snapshot))
            result = HISTORY_READ_BUSY;
        else if (snapshot.index != HISTORY_SERVICE_MAX_CHANNELS)
            result = history_scan_page(&snapshot, &page, channel_id, start_epoch_s, end_epoch_s, descending);
    }

    if (out_generation != NULL)
        /* A new head changes the descending skip offset even before eviction.
         * The in-call snapshot still uses the original fixed count. */
        *out_generation = snapshot.generation + (descending ? (uint32_t)snapshot.count : 0u);
    if (out_more != NULL)
        *out_more = result == HISTORY_READ_MORE;
    if (out_busy != NULL)
        *out_busy = result == HISTORY_READ_BUSY;
    return page.collected;
}

bool history_service_clear_channel(const char *channel_id)
{
    size_t ring_index;
    bool found = false;

    if (ota_boot_window_is_unconfirmed() || !g_initialized ||
        !history_service_channel_id_is_bounded(channel_id))
    {
        return false;
    }
    if (!history_service_lock())
    {
        return false;
    }

    ring_index = history_lookup_id_locked(channel_id);
    if (ring_index != HISTORY_SERVICE_MAX_CHANNELS)
    {
        history_release_ring_locked(ring_index);
        found = true;
    }

    history_service_unlock();
    return found;
}
