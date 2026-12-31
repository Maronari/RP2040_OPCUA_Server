#ifndef DRIVERS_HISTORY_FLASH_BACKEND_H
#define DRIVERS_HISTORY_FLASH_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "services/platform_limits.h"
#include "services/service_types.h"
#include "services/telemetry_channel.h"

/**
 * @file
 * @brief v0.4.3 Flash-backed per-channel history ring.
 *
 * This is a CYCLIC BUFFER WITHOUT TRANSACTIONAL GUARANTEES, unlike
 * drivers/maintenance_journal_backend.  There is no commit-page, no
 * multi-generation chain-of-custody classification and no cross-sample
 * recovery state machine.  Two properties are still guaranteed:
 *
 *   1. A torn or unreadable sample (interrupted mid-write) is detected via a
 *      per-record CRC32 plus an explicit valid/invalid marker byte and is
 *      skipped on restore -- it is never exposed as if it were good data.
 *   2. Losing the most recently recorded, not-yet-flushed samples after a
 *      power loss is accepted, expected behavior.
 *
 * Write policy (frozen, see docs/releases/v0.4.3.md T3): BATCHED, not
 * synchronous-per-sample.  Flash program operations must write one complete,
 * page-aligned FLASH_PAGE_SIZE (256 byte) buffer per hardware program call
 * (see drivers/flash_operation_coordinator.h), and re-programming an
 * already-programmed page without an intervening sector erase is not a
 * portably reliable operation on QSPI NOR flash.  A 32-byte packed record
 * (HISTORY_FLASH_BACKEND_RECORD_SIZE) therefore cannot be written on its
 * own; HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE (8) records are accumulated in
 * a small internal-SRAM staging buffer per channel and flushed as a single
 * page program once the buffer is full. Consequences, by design:
 *   - up to HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1 (7) of the most
 *     recent samples per channel may be lost on power loss (accepted, see
 *     above);
 *   - Flash program operations happen 8x less often than sample writes,
 *     bounding worst-case blocking time on the calling task (sensor_manager
 *     task, priority 3, 2 KiB stack) to at most one
 *     flash_operation_program_page() call (<=1000 ms coordinator timeout,
 *     typically single-digit milliseconds) per 8 recorded samples per
 *     channel, plus an occasional sector erase (same bound) once every
 *     HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR (16) pages;
 *   - a failed program may leave a torn page. Retry accepts an identical
 *     page, programs only erased cells and reports I/O failure on a partial
 *     match. Rebinding and restoring skips damaged records and advances
 *     the cursor past the entire occupied page.
 *
 * Per-channel physical layout (matches the frozen 256-samples/channel PSRAM
 * capacity in services/platform_limits.h):
 *   - HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES (8192 = 2 * 4096)
 *     bytes per channel, split into exactly two erase sectors ("A" and
 *     "B").  Only one sector is "active" (being filled) at a time; the
 *     other holds the previous generation's still-valid records or is a
 *     freshly erased spare.  When the active sector becomes completely full
 *     (all HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR pages written), the OTHER
 *     sector is erased (dropping its old generation of up to 128 records at
 *     once -- this is the per-channel eviction event) and becomes the new
 *     active sector.  This two-generation double-buffer is the same
 *     "fill one region while the other stays readable, then swap" shape as
 *     drivers/maintenance_journal_backend, without its multi-generation
 *     chain validation, because no transactional guarantee is required
 *     here.
 *   - Consequence: the number of samples actually retrievable for a channel
 *     oscillates between HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR *
 *     HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE (128, just after a sector
 *     swap) and the full 256 (just before the next swap). This is within
 *     the frozen "one fixed sample-count capacity per channel" retention
 *     policy: it never exceeds 256 and is a direct, documented consequence
 *     of erase-sector granularity.
 *
 * Total budget: HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES *
 * PLATFORM_CHANNEL_LIMIT (16) == HISTORY_FLASH_BACKEND_TOTAL_SIZE_BYTES ==
 * 131072 == 128 KiB, matching the OTA_HISTORY_* region carved out of
 * ota/cmake/ota_layout.cmake.
 *
 * Channel identity binding: each record additionally carries a 4-byte
 * channel_id_hash (the full, unfolded 32-bit FNV-1a hash of the owning
 * channel's stable id -- the same hash primitive already used for this
 * check, simply no longer truncated).  On restore, the caller
 * (services/history_service.c) recomputes the hash for the channel_id it
 * currently intends to bind to this physical slot index and passes it in; a
 * record whose stored hash does not match is treated as foreign data left
 * over from a different configuration and is skipped, never exposed as this
 * channel's history. At boot the service matches configured identities to
 * physical slots before assigning empty ones. Reused slots can still hold
 * records from an earlier occupant, so replay checks each hash. This is a
 * best-effort collision-bounded check, not a cryptographic guarantee -- two
 * distinct channel ids could theoretically hash identically, in which case
 * foreign data would be silently accepted -- but widening from 8 to 32 bits
 * lowers the false-accept rate on an unrelated id from 1/256 to 1/2^32. This
 * field is the sole persisted defense against misattributing restored Flash
 * history to the wrong channel after a config change, so its width directly
 * bounds that risk. The full-fidelity id string itself is owned by the
 * caller's PSRAM ring, not replicated into every 32-byte Flash record, to
 * stay inside the budget above.
 *
 * Record format version: to make the 8-to-32-bit widening safe against
 * misreading old-format data, every record also carries a 1-byte
 * format-version marker (RECORD_FORMAT_VERSION in
 * history_flash_backend.c), occupying the exact physical byte offset the
 * pre-widening layout always wrote as its fixed 0xA5 valid-marker byte.  A
 * record written under the old 8-bit-hash/64-bit-sequence layout therefore
 * always reads back with that byte equal to 0xA5, which can never equal the
 * current RECORD_FORMAT_VERSION; decode treats the mismatch as
 * corrupt/foreign and skips the record, so pre-widening Flash contents are
 * never misread as valid post-widening records.  This mirrors how
 * drivers/maintenance_journal_backend.c versions its own record schema.
 *
 * Sector order: bit 31 of the stored sequence marks records written under
 * one increasing order for the whole slot. With such records present the
 * sector whose last intact record has the higher sequence is newest,
 * whatever was torn or partly erased. The record layout, version and CRC
 * are unchanged. Records of earlier builds lack the bit and sort before
 * marked ones. Until the first new page, their sectors are ordered by an
 * owner that spans both, or else the partial sector is taken as newest.
 */

#define HISTORY_FLASH_BACKEND_CHANNEL_COUNT PLATFORM_CHANNEL_LIMIT
#define HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL PLATFORM_HISTORY_SAMPLES_PER_CHANNEL
#define HISTORY_FLASH_BACKEND_RECORD_SIZE 32u
#define HISTORY_FLASH_BACKEND_PAGE_SIZE 256u
#define HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE (HISTORY_FLASH_BACKEND_PAGE_SIZE / HISTORY_FLASH_BACKEND_RECORD_SIZE)
#define HISTORY_FLASH_BACKEND_SECTOR_SIZE 4096u
#define HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR (HISTORY_FLASH_BACKEND_SECTOR_SIZE / HISTORY_FLASH_BACKEND_PAGE_SIZE)
#define HISTORY_FLASH_BACKEND_SECTORS_PER_CHANNEL 2u
#define HISTORY_FLASH_BACKEND_PAGES_PER_CHANNEL \
    (HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR * HISTORY_FLASH_BACKEND_SECTORS_PER_CHANNEL)
#define HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES \
    (HISTORY_FLASH_BACKEND_SECTOR_SIZE * HISTORY_FLASH_BACKEND_SECTORS_PER_CHANNEL)
#define HISTORY_FLASH_BACKEND_TOTAL_SIZE_BYTES \
    (HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES * HISTORY_FLASH_BACKEND_CHANNEL_COUNT)

/** @brief Untagged raw sample payload; interpreted per history_flash_backend_record_t::value_type. */
typedef union
{
    float f32;
    double f64;
    int32_t i32;
    uint32_t u32;
    int64_t i64;
    uint64_t u64;
    bool boolean;
} history_flash_backend_value_t;

/** @brief One decoded history sample as exchanged with the caller (services/history_service.c). */
typedef struct
{
    history_flash_backend_value_t value;
    telemetry_channel_value_type_t value_type;
    service_quality_t quality;
    uint64_t source_timestamp_unix_us;
} history_flash_backend_record_t;

/** @brief history_flash_backend_restore()'s bounded working set for one channel
 * (up to HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL entries). This is
 * deliberately NOT a static internal-SRAM buffer inside the driver: at
 * ~40 bytes/entry it would cost multiple KiB of scarce internal SRAM
 * permanently for a scan that only ever runs once per channel at startup.
 * The caller (services/history_service.c, which already owns a PSRAM
 * allocator dependency) supplies and owns this scratch memory -- typically
 * one PSRAM-backed array reused sequentially across every channel's
 * restore() call -- keeping this driver itself allocator-agnostic. */
typedef struct
{
    uint32_t sequence;
    uint8_t sector;
    history_flash_backend_record_t record;
} history_flash_backend_scan_entry_t;

/** @brief Storage-callback signature: read @p size bytes at @p offset into @p destination. */
typedef bool (*history_flash_backend_read_fn)(void *context, uint32_t offset,
                                              uint8_t *destination, size_t size);
/** @brief Storage-callback signature: program one full HISTORY_FLASH_BACKEND_PAGE_SIZE page at @p offset. */
typedef bool (*history_flash_backend_program_fn)(void *context, uint32_t offset,
                                                  const uint8_t page[HISTORY_FLASH_BACKEND_PAGE_SIZE]);
/** @brief Storage-callback signature: erase one HISTORY_FLASH_BACKEND_SECTOR_SIZE sector at @p offset. */
typedef bool (*history_flash_backend_erase_fn)(void *context, uint32_t offset);

/**
 * @brief Injected storage backend: RP2350 XIP+flash_operation_coordinator in
 *        production (history_flash_backend_init_flash()), or host-test
 *        fakes/memory buffers via history_flash_backend_init().
 */
typedef struct
{
    void *context;
    history_flash_backend_read_fn read;
    history_flash_backend_program_fn program_page;
    history_flash_backend_erase_fn erase_sector;
} history_flash_backend_storage_t;

/**
 * @brief Per-physical-slot write cursor and staging buffer.
 *
 * Owned by history_flash_backend_t::channels[slot]; reconstructed by
 * history_flash_backend_bind_channel() (scanning Flash) and mutated only by
 * history_flash_backend_append(). Not synchronized -- see history_flash_backend_t.
 */
typedef struct
{
    bool bound;
    uint32_t channel_id_hash;
    uint8_t active_sector; /* 0 or 1 */
    uint8_t next_page_in_sector; /* 0..HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR */
    uint8_t staging_count; /* 0..HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE-1 while accumulating */
    uint32_t next_sequence;
    uint8_t staging_page[HISTORY_FLASH_BACKEND_PAGE_SIZE];
} history_flash_backend_channel_state_t;

/**
 * @brief Top-level backend instance: one per running firmware image.
 *
 * Ownership: allocated and owned by services/history_service.c (typically a
 * single static/global instance initialized once via
 * history_flash_backend_init_flash()).
 *
 * Synchronization: this struct has no internal lock. All of
 * history_flash_backend_bind_channel()/_restore()/_append() are expected to
 * be called from a single task (the caller's history-service context); the
 * driver performs no cross-task serialization of its own.
 */
typedef struct
{
    history_flash_backend_storage_t storage;
    history_flash_backend_channel_state_t channels[HISTORY_FLASH_BACKEND_CHANNEL_COUNT];
    bool ready;
} history_flash_backend_t;

/** @brief Result codes for every history_flash_backend_* mutating/query call. */
typedef enum
{
    HISTORY_FLASH_BACKEND_OK = 0,
    HISTORY_FLASH_BACKEND_INVALID_ARGUMENT, /**< NULL/out-of-range argument, or scratch_capacity too small. */
    HISTORY_FLASH_BACKEND_NOT_BOUND,        /**< Slot was never bound via history_flash_backend_bind_channel(). */
    HISTORY_FLASH_BACKEND_IO                /**< A storage read/program/erase callback returned false. */
} history_flash_backend_result_t;

/**
 * @brief Zero-initialize @p backend and install @p storage.
 *
 * Sets `backend->ready` true only if all three storage callbacks
 * (read/program_page/erase_sector) are non-NULL; every other call fails
 * fast against a not-ready backend.
 *
 * @param backend Instance to initialize; must not be NULL (no-op if it is).
 * @param storage Callback set to copy in; may be NULL, in which case
 *        `ready` is left false (host builds without Flash pass NULL here).
 */
void history_flash_backend_init(history_flash_backend_t *backend,
                                const history_flash_backend_storage_t *storage);

/** Existing on-media ID hash, before applying the source discriminator. */
uint32_t history_flash_backend_id_hash(const char *channel_id);

/** Last intact record of the current owner. The sequence is the slot's
 * 31-bit counter. It continues across owners and is not comparable
 * between slots. */
typedef struct
{
    uint64_t timestamp_us;
    uint32_t hash;
    uint32_t sequence;
} history_flash_owner_t;

history_flash_backend_result_t history_flash_backend_slot_info(
    history_flash_backend_t *backend, uint8_t slot, history_flash_owner_t *owner);

/** Read the last valid owner hash without erasing or changing the cursor.
 * Returns NOT_BOUND for an empty slot or one with no intact records.
 * Serialized with restore, which shares the same page buffer. */
history_flash_backend_result_t history_flash_backend_slot_owner(
    history_flash_backend_t *backend, uint8_t slot, uint32_t *hash);

/**
 * @brief Bind physical channel slot to a logical channel_id and reset its
 *        write cursor for a subsequent history_flash_backend_restore() scan.
 *
 * Must be called exactly once per slot before history_flash_backend_restore()
 * or history_flash_backend_append() use it. Safe/idempotent to call with a
 * NULL or empty @p channel_id: the slot becomes bound to "no channel", and
 * restore/append for it become no-ops.
 *
 * @param slot Physical slot index, 0..HISTORY_FLASH_BACKEND_CHANNEL_COUNT-1.
 * @param channel_id Stable channel id string whose FNV-1a hash is stored
 *        and later checked against every record read back from this slot.
 * @return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT if @p backend is NULL or
 *         @p slot is out of range; HISTORY_FLASH_BACKEND_OK otherwise.
 */
history_flash_backend_result_t history_flash_backend_bind_channel(history_flash_backend_t *backend,
                                                                   uint8_t slot,
                                                                   const char *channel_id);

/* Keep the existing record format and legacy hashes for source zero.
 * The caller supplies the same source discriminator on every restore. */
static inline history_flash_backend_result_t history_flash_backend_bind_source(
    history_flash_backend_t *backend, uint8_t slot, const char *id, uint32_t source)
{
    history_flash_backend_result_t result = history_flash_backend_bind_channel(backend, slot, id);
    if (result == HISTORY_FLASH_BACKEND_OK && backend->channels[slot].bound)
        backend->channels[slot].channel_id_hash ^= source;
    return result;
}

/**
 * @brief Callback invoked once per valid record replayed by
 *        history_flash_backend_restore(), oldest to newest.
 *
 * @param user_context Caller-supplied opaque pointer, passed through unchanged.
 * @param record The decoded sample; valid only for the duration of the call.
 */
typedef void (*history_flash_backend_restore_cb)(void *user_context,
                                                  const history_flash_backend_record_t *record);

/**
 * @brief Replay every record recognized as valid and belonging to @p slot's
 *        bound channel_id, oldest to newest, into @p callback.
 *
 * Matches CRC32, valid marker, format version, and channel_id_hash for
 * every physical record across both of the slot's sectors; anything that
 * fails any check is treated as torn/foreign and silently skipped, never
 * exposed to @p callback. Reconstructs the slot's active-sector write
 * cursor as a side effect and may erase one stale sector left over from an
 * interrupted sector swap. The physical generation is selected by the same
 * rule as slot_info, independently of the bound hash. A failed scan or
 * erase publishes neither a cursor nor callbacks. Bounded to at most
 * HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL callback invocations.
 *
 * @param slot Physical slot index; must already be bound via
 *        history_flash_backend_bind_channel().
 * @param scratch Caller-owned bounded scratch array (see
 *        history_flash_backend_scan_entry_t's doc comment for why it is not
 *        driver-owned SRAM); reused sequentially across every slot's
 *        restore() call is fine.
 * @param scratch_capacity Must be >= HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL
 *        or HISTORY_FLASH_BACKEND_INVALID_ARGUMENT is returned.
 * @param callback Invoked once per valid record found, oldest to newest;
 *        may be NULL to just reconstruct the write cursor without replay.
 * @param user_context Passed through unchanged to @p callback.
 * @return HISTORY_FLASH_BACKEND_NOT_BOUND if @p slot was never bound;
 *         HISTORY_FLASH_BACKEND_IO if a storage read/erase call fails;
 *         HISTORY_FLASH_BACKEND_OK otherwise.
 * @pre Must be called after history_flash_backend_bind_channel() for the
 *      same slot and before any history_flash_backend_append() call for it,
 *      and before the OPC UA HistoryRead surface is exposed.
 */
history_flash_backend_result_t history_flash_backend_restore(history_flash_backend_t *backend,
                                                              uint8_t slot,
                                                              history_flash_backend_scan_entry_t *scratch,
                                                              size_t scratch_capacity,
                                                              history_flash_backend_restore_cb callback,
                                                              void *user_context);

/** Move an uncommitted page to an idle physical slot. The caller verifies
 * ownership and supplies the same scratch capacity as restore. On failure
 * the original cursor and all pending records remain available for retry. */
history_flash_backend_result_t history_flash_backend_move_pending(
    history_flash_backend_t *backend, uint8_t from, uint8_t to,
    history_flash_backend_scan_entry_t *scratch, size_t capacity);

/**
 * @brief Append one sample to @p slot's staging buffer, flushing to Flash
 *        when the buffer fills.
 *
 * Accumulates into an internal-SRAM staging page; only every
 * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE-th call actually triggers a Flash
 * program (and, once per sector, an erase of the other sector). Never
 * blocks on more than one Flash program call and one Flash erase call per
 * invocation. On HISTORY_FLASH_BACKEND_IO from a stuck flush, the newest
 * sample is accepted data loss for the Flash ring only -- the caller's
 * PSRAM ring already retains it.
 *
 * @param slot Physical slot index; must already be bound.
 * @param record Sample to append; copied synchronously, not retained by pointer.
 * @return HISTORY_FLASH_BACKEND_NOT_BOUND if @p slot was never bound;
 *         HISTORY_FLASH_BACKEND_IO if a previous full page is still stuck.
 *         HISTORY_FLASH_BACKEND_OK means accepted into staging, including
 *         when its first flush fails and awaits retry on the next append.
 */
history_flash_backend_result_t history_flash_backend_append(history_flash_backend_t *backend,
                                                             uint8_t slot,
                                                             const history_flash_backend_record_t *record);

/**
 * @brief RP2350 application binding of history_flash_backend_init().
 *
 * Reads are direct XIP reads at OTA_LAYOUT_HISTORY_ORIGIN + offset;
 * program/erase are routed through the shared flash_operation_coordinator
 * at OTA_LAYOUT_HISTORY_OFFSET_BYTES + offset, exactly like
 * drivers/maintenance_journal_backend.c. On non-device (host test) builds,
 * this instead calls history_flash_backend_init(backend, NULL), leaving the
 * backend not-ready.
 *
 * @param backend Instance to initialize; must not be NULL.
 */
void history_flash_backend_init_flash(history_flash_backend_t *backend);

_Static_assert(HISTORY_FLASH_BACKEND_RECORD_SIZE * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE ==
                   HISTORY_FLASH_BACKEND_PAGE_SIZE,
               "history record size must evenly divide the Flash program page size");
_Static_assert(HISTORY_FLASH_BACKEND_PAGES_PER_CHANNEL * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE ==
                   HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL,
               "per-channel Flash page/record geometry must match the frozen per-channel sample capacity");
_Static_assert(HISTORY_FLASH_BACKEND_TOTAL_SIZE_BYTES == 131072u,
               "Flash history budget changed from the frozen 128 KiB (see docs/releases/v0.4.3.md)");

#endif
