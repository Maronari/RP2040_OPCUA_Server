/**
 * @file
 * @brief Implementation of the v0.4.3 Flash-backed per-channel history ring
 *        (see drivers/include/drivers/history_flash_backend.h for the full
 *        design rationale and physical layout).
 *
 * Responsibilities:
 * - Encode/decode the fixed 32-byte record format (versioned, CRC32'd).
 * - Reconstruct each channel slot's write cursor from Flash contents on
 *   restore, replaying valid records oldest-to-newest and reclaiming one
 *   stale sector left over from an interrupted swap.
 * - Batch 8 records per FLASH_PAGE_SIZE page program, erasing the opposite
 *   sector once the active sector fills (two-generation double-buffer).
 *
 * Ownership: g_restore_page is the only driver-owned static buffer (one
 * page for discovery, restore and program checks); the larger per-channel
 * scan working set is caller-owned (see the header's scan_entry_t doc).
 *
 * Concurrency: none -- see history_flash_backend_t's doc comment in the
 * header for the single-task-caller assumption.
 */
#include "drivers/history_flash_backend.h"

#include <string.h>

#include "services/maintenance_journal_codec.h"

#if defined(PICO_ON_DEVICE)
#include "drivers/flash_operation_coordinator.h"
#include "ota_layout.h"
#endif

/*
 * Record layout (32 bytes total, unchanged since the byte budget is frozen
 * -- see docs/releases/v0.4.3.md T3 and HISTORY_FLASH_BACKEND_RECORD_SIZE's
 * _Static_assert chain in the header). Widening channel_id_hash from 1 byte
 * to 4 bytes (see the header's "Channel identity binding" comment) required
 * finding 3 bytes elsewhere within the fixed 32-byte record: SEQUENCE
 * narrows from 64 to 32 bits. Serial arithmetic orders the retained
 * window of at most 256 records across a counter rollover.
 *
 * The freed bytes also fund an explicit 1-byte RECORD_FORMAT_VERSION field
 * at the exact offset the pre-widening layout always wrote as its fixed
 * 0xA5 RECORD_MARKER_VALID byte (see below): this makes the format bump
 * self-protecting without needing any additional bytes, and follows the
 * same "explicit schema/version field embedded in the record, checked on
 * decode" precedent as MAINTENANCE_JOURNAL_SCHEMA_VERSION /
 * RECORD_OFFSET_SCHEMA in maintenance_journal_backend.c.
 */
enum
{
    RECORD_OFFSET_SEQUENCE = 0u,     /* 4 bytes, uint32 (was 8 bytes/uint64) */
    RECORD_OFFSET_TIMESTAMP = 4u,    /* 8 bytes */
    RECORD_OFFSET_RAW_VALUE = 12u,   /* 8 bytes */
    RECORD_OFFSET_VALUE_TYPE = 20u,  /* 1 byte */
    RECORD_OFFSET_QUALITY = 21u,     /* 1 byte */
    RECORD_OFFSET_HASH = 22u,        /* 4 bytes, uint32 (was 1 byte) */
    RECORD_OFFSET_MARKER = 26u,      /* 1 byte */
    RECORD_OFFSET_FORMAT = 27u,      /* 1 byte -- the old layout's fixed marker offset */
    RECORD_OFFSET_CRC = 28u,         /* 4 bytes */
    RECORD_CRC_COVERED_SIZE = 28u
};

#define RECORD_MARKER_VALID 0xA5u
#define RECORD_MARKER_ERASED 0xFFu

/* Bumped from the implicit pre-widening layout (8-bit channel_id_hash,
 * 64-bit sequence, no format byte) to this 32-bit-hash/32-bit-sequence
 * layout. Deliberately != RECORD_MARKER_VALID (0xA5) and != 0xFF (erased):
 * every record written by the pre-widening backend always has 0xA5 at this
 * exact byte offset (its old RECORD_OFFSET_MARKER), so decode_record()'s
 * format check below is a 100% reliable, deterministic rejection of any
 * old-format record -- not merely a probabilistic one -- because it does
 * not depend on the CRC (which is computed over the same physical byte
 * range in both layouts and therefore still validates for genuine
 * old-format data) or on the widened hash coincidentally mismatching. */
#define RECORD_FORMAT_VERSION 0x02u

/* Records with this sequence bit belong to one order across all owners of
 * a slot. Builds up to v0.6.2 restarted at zero for each new owner and never
 * set it: reaching 2^31 records takes over 8 million erases per sector,
 * far beyond NOR endurance. The remaining 31 bits are a serial number.
 * Older builds read the whole field as a larger, still increasing sequence. */
#define RECORD_SEQUENCE_ORDERED (UINT32_C(1) << 31)

/**
 * @brief Result of classifying one 32-byte on-Flash record slot during
 *        restore/write-cursor reconstruction.
 *
 * `RECORD_STATE_BLANK` means every byte reads as the Flash-erased value
 * (0xFF) -- an untouched or successfully-erased slot. `RECORD_STATE_VALID`
 * means the record's format byte and CRC32 both check out.
 * `RECORD_STATE_CORRUPT` means the slot was written (not blank) but failed
 * validation -- e.g. a torn write left by a reset mid-program -- and is
 * treated as the end of the valid record run during restore.
 */
typedef enum
{
    RECORD_STATE_BLANK = 0,
    RECORD_STATE_VALID,
    RECORD_STATE_CORRUPT
} record_state_t;

/* Only the one-page-at-a-time read scratch stays static internal SRAM (256
 * bytes, negligible); the much larger per-channel scan working set
 * (history_flash_backend_scan_entry_t[], ~40 bytes x up to 256 entries) is
 * supplied by the caller -- see history_flash_backend_restore()'s doc
 * comment in the header for why. */
static uint8_t g_restore_page[HISTORY_FLASH_BACKEND_PAGE_SIZE];

static void write_u32(uint8_t *p, uint32_t v)
{
    for (size_t i = 0u; i < 4u; ++i)
    {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

static uint32_t read_u32(const uint8_t *p)
{
    uint32_t v = 0u;
    for (size_t i = 0u; i < 4u; ++i)
    {
        v |= (uint32_t)p[i] << (8u * i);
    }
    return v;
}

static void write_u64(uint8_t *p, uint64_t v)
{
    for (size_t i = 0u; i < 8u; ++i)
    {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

static uint64_t read_u64(const uint8_t *p)
{
    uint64_t v = 0u;
    for (size_t i = 0u; i < 8u; ++i)
    {
        v |= (uint64_t)p[i] << (8u * i);
    }
    return v;
}

/* Full 32-bit FNV-1a hash of channel_id, unfolded (previous revisions of
 * this backend XOR-folded this down to 8 bits for channel_id_hash; the
 * fold is gone, not the hash primitive -- see the header's "Channel
 * identity binding" comment for why the false-accept rate this bounds
 * matters). */
/** @brief Full 32-bit FNV-1a hash of @p channel_id (0 for NULL); see the header's "Channel identity binding" doc. */
uint32_t history_flash_backend_id_hash(const char *channel_id)
{
    uint32_t hash = 2166136261u;
    const char *p = channel_id;

    if (p == NULL)
    {
        return 0u;
    }
    while (*p != '\0')
    {
        hash ^= (uint8_t)(*p);
        hash *= 16777619u;
        ++p;
    }
    return hash;
}

/** @brief Reinterpret @p value's active union member as a bit-pattern uint64_t per @p type. */
static uint64_t pack_raw_value(const history_flash_backend_value_t *value,
                               telemetry_channel_value_type_t type)
{
    switch (type)
    {
    case TELEMETRY_CHANNEL_VALUE_FLOAT:
    {
        uint32_t bits = 0u;
        memcpy(&bits, &value->f32, sizeof(bits));
        return (uint64_t)bits;
    }
    case TELEMETRY_CHANNEL_VALUE_DOUBLE:
    {
        uint64_t bits = 0u;
        memcpy(&bits, &value->f64, sizeof(bits));
        return bits;
    }
    case TELEMETRY_CHANNEL_VALUE_INT32:
        return (uint64_t)(uint32_t)value->i32;
    case TELEMETRY_CHANNEL_VALUE_UINT32:
        return (uint64_t)value->u32;
    case TELEMETRY_CHANNEL_VALUE_INT64:
        return (uint64_t)value->i64;
    case TELEMETRY_CHANNEL_VALUE_UINT64:
        return value->u64;
    case TELEMETRY_CHANNEL_VALUE_BOOLEAN:
        return value->boolean ? 1u : 0u;
    default:
        return 0u;
    }
}

/** @brief Inverse of pack_raw_value(): decode @p raw's bit pattern into @p out_value per @p type. */
static void unpack_raw_value(uint64_t raw, telemetry_channel_value_type_t type,
                             history_flash_backend_value_t *out_value)
{
    memset(out_value, 0, sizeof(*out_value));
    switch (type)
    {
    case TELEMETRY_CHANNEL_VALUE_FLOAT:
    {
        uint32_t bits = (uint32_t)raw;
        memcpy(&out_value->f32, &bits, sizeof(out_value->f32));
        break;
    }
    case TELEMETRY_CHANNEL_VALUE_DOUBLE:
        memcpy(&out_value->f64, &raw, sizeof(out_value->f64));
        break;
    case TELEMETRY_CHANNEL_VALUE_INT32:
        out_value->i32 = (int32_t)(uint32_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_UINT32:
        out_value->u32 = (uint32_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_INT64:
        out_value->i64 = (int64_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_UINT64:
        out_value->u64 = raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_BOOLEAN:
        out_value->boolean = raw != 0u;
        break;
    default:
        break;
    }
}

/**
 * @brief Serialize one sample into the fixed 32-byte on-Flash record format.
 *
 * Fills unused bytes with 0xFF (erased-Flash pattern) before writing
 * fields, writes RECORD_MARKER_VALID and RECORD_FORMAT_VERSION, and appends
 * a CRC32 over the first RECORD_CRC_COVERED_SIZE bytes.
 *
 * @param sequence Slot counter; stored with RECORD_SEQUENCE_ORDERED set.
 * @param out Exactly HISTORY_FLASH_BACKEND_RECORD_SIZE bytes, fully overwritten.
 */
static void encode_record(const history_flash_backend_record_t *record, uint32_t sequence,
                          uint32_t channel_id_hash, uint8_t out[HISTORY_FLASH_BACKEND_RECORD_SIZE])
{
    memset(out, 0xFF, HISTORY_FLASH_BACKEND_RECORD_SIZE);
    write_u32(&out[RECORD_OFFSET_SEQUENCE], sequence | RECORD_SEQUENCE_ORDERED);
    write_u64(&out[RECORD_OFFSET_TIMESTAMP], record->source_timestamp_unix_us);
    write_u64(&out[RECORD_OFFSET_RAW_VALUE], pack_raw_value(&record->value, record->value_type));
    out[RECORD_OFFSET_VALUE_TYPE] = (uint8_t)record->value_type;
    out[RECORD_OFFSET_QUALITY] = (uint8_t)record->quality;
    write_u32(&out[RECORD_OFFSET_HASH], channel_id_hash);
    out[RECORD_OFFSET_MARKER] = RECORD_MARKER_VALID;
    out[RECORD_OFFSET_FORMAT] = RECORD_FORMAT_VERSION;
    write_u32(&out[RECORD_OFFSET_CRC], maintenance_journal_codec_crc32(out, RECORD_CRC_COVERED_SIZE));
}

/**
 * @brief Decode and validate one on-Flash record: erased/blank check, marker,
 *        CRC32, format-version, and channel-identity-hash checks, in order.
 *
 * Any failed check (including a foreign channel_id_hash or a pre-widening
 * old-format record) yields RECORD_STATE_CORRUPT, never a partially-decoded
 * @p out_record -- the caller must never expose a corrupt/foreign record.
 *
 * @param expected_hash channel_id_hash the physical slot is currently bound to.
 * @param out_sequence Optional; the stored field including RECORD_SEQUENCE_ORDERED,
 *        set only when the record is RECORD_STATE_VALID.
 * @param out_record Optional; set only when the record is RECORD_STATE_VALID.
 * @return RECORD_STATE_BLANK if fully erased (0xFF); RECORD_STATE_CORRUPT if
 *         any validation fails; RECORD_STATE_VALID otherwise.
 */
static record_state_t decode_record(const uint8_t in[HISTORY_FLASH_BACKEND_RECORD_SIZE],
                                    uint32_t expected_hash, uint32_t *out_sequence,
                                    history_flash_backend_record_t *out_record)
{
    if (in[RECORD_OFFSET_MARKER] == RECORD_MARKER_ERASED)
    {
        for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORD_SIZE; ++i)
        {
            if (in[i] != RECORD_MARKER_ERASED)
            {
                return RECORD_STATE_CORRUPT;
            }
        }
        return RECORD_STATE_BLANK;
    }
    if (in[RECORD_OFFSET_MARKER] != RECORD_MARKER_VALID)
    {
        return RECORD_STATE_CORRUPT;
    }
    if (read_u32(&in[RECORD_OFFSET_CRC]) != maintenance_journal_codec_crc32(in, RECORD_CRC_COVERED_SIZE))
    {
        return RECORD_STATE_CORRUPT;
    }
    if (in[RECORD_OFFSET_FORMAT] != RECORD_FORMAT_VERSION)
    {
        /* Either a genuinely unknown future format, or -- the case this
         * exists to guarantee -- a record written by the pre-widening
         * backend, whose CRC is byte-range-identical and would otherwise
         * still validate under the new field layout. Never decode it under
         * the current schema. */
        return RECORD_STATE_CORRUPT;
    }
    if (read_u32(&in[RECORD_OFFSET_HASH]) != expected_hash)
    {
        /* CRC-consistent and current-format but belongs to a different
         * channel identity than currently bound to this physical slot (e.g.
         * configuration changed across reboot). Never expose it as this
         * channel's history. */
        return RECORD_STATE_CORRUPT;
    }
    if (out_sequence != NULL)
    {
        *out_sequence = read_u32(&in[RECORD_OFFSET_SEQUENCE]);
    }
    if (out_record != NULL)
    {
        out_record->source_timestamp_unix_us = read_u64(&in[RECORD_OFFSET_TIMESTAMP]);
        out_record->value_type = (telemetry_channel_value_type_t)in[RECORD_OFFSET_VALUE_TYPE];
        out_record->quality = (service_quality_t)in[RECORD_OFFSET_QUALITY];
        unpack_raw_value(read_u64(&in[RECORD_OFFSET_RAW_VALUE]), out_record->value_type, &out_record->value);
    }
    return RECORD_STATE_VALID;
}

/** @brief True if every byte of @p page is 0xFF (erased Flash, no records ever written). */
static bool page_is_blank(const uint8_t page[HISTORY_FLASH_BACKEND_PAGE_SIZE])
{
    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_PAGE_SIZE; ++i)
    {
        if (page[i] != RECORD_MARKER_ERASED)
        {
            return false;
        }
    }
    return true;
}

void history_flash_backend_init(history_flash_backend_t *backend,
                                const history_flash_backend_storage_t *storage)
{
    if (backend == NULL)
    {
        return;
    }
    memset(backend, 0, sizeof(*backend));
    if (storage != NULL)
    {
        backend->storage = *storage;
    }
    backend->ready = backend->storage.read != NULL && backend->storage.program_page != NULL &&
                     backend->storage.erase_sector != NULL;
}

history_flash_backend_result_t history_flash_backend_bind_channel(history_flash_backend_t *backend,
                                                                   uint8_t slot,
                                                                   const char *channel_id)
{
    history_flash_backend_channel_state_t *state;

    if (backend == NULL || slot >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT)
    {
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;
    }
    state = &backend->channels[slot];
    memset(state, 0, sizeof(*state));
    memset(state->staging_page, 0xFF, sizeof(state->staging_page));

    if (channel_id == NULL || channel_id[0] == '\0')
    {
        state->bound = false;
        return HISTORY_FLASH_BACKEND_OK;
    }

    state->bound = true;
    state->channel_id_hash = history_flash_backend_id_hash(channel_id);
    state->active_sector = 0u;
    state->next_page_in_sector = 0u;
    state->staging_count = 0u;
    state->next_sequence = 0u;
    return HISTORY_FLASH_BACKEND_OK;
}

/** @brief Read one full page via the backend's injected storage callback. */
static bool read_page(history_flash_backend_t *backend, uint32_t offset,
                      uint8_t out[HISTORY_FLASH_BACKEND_PAGE_SIZE])
{
    return backend->storage.read(backend->storage.context, offset, out, HISTORY_FLASH_BACKEND_PAGE_SIZE);
}

/* Outermost intact records by physical position. Sequences here keep
 * RECORD_SEQUENCE_ORDERED. The first record serves only older media. */
typedef struct
{
    history_flash_owner_t last;
    uint32_t first_hash;
    uint32_t first_sequence;
    uint8_t first_position;
    uint8_t last_position;
    uint8_t pages;
    bool valid;
} sector_scan_t;

typedef struct
{
    sector_scan_t sectors[HISTORY_FLASH_BACKEND_SECTORS_PER_CHANNEL];
    uint32_t last_sequence;
    bool has_sequence;
    uint8_t newest;
} slot_scan_t;

typedef struct
{
    history_flash_backend_scan_entry_t *entries;
    size_t count;
    uint32_t hash;
} replay_t;

/* Every ordered record is newer than every unordered one. A slot retains
 * at most 256 records, well below half of the 31-bit serial range. */
static bool sequence_after(uint32_t a, uint32_t b)
{
    if (((a ^ b) & RECORD_SEQUENCE_ORDERED) != 0u)
        return (a & RECORD_SEQUENCE_ORDERED) != 0u;
    return a != b && ((a - b) & ~RECORD_SEQUENCE_ORDERED) < (UINT32_C(1) << 30);
}

/* The last physical record determines ownership. Only replay is filtered
 * by the requested identity. Validate the CRC once for both decisions. */
static void scan_record(slot_scan_t *scan, uint8_t sector, unsigned position, replay_t *replay)
{
    const unsigned index = position % HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE;
    const uint8_t *record = g_restore_page + index * HISTORY_FLASH_BACKEND_RECORD_SIZE;
    const uint32_t hash = read_u32(record + RECORD_OFFSET_HASH);
    uint32_t sequence;
    const bool collect = replay && replay->entries && replay->hash == hash;
    history_flash_backend_record_t *sample = collect ? &replay->entries[replay->count].record : NULL;
    if (decode_record(record, hash, &sequence, sample) != RECORD_STATE_VALID)
        return;

    sector_scan_t *part = &scan->sectors[sector];
    if (!part->valid || position < part->first_position)
    {
        part->first_position = (uint8_t)position;
        part->first_hash = hash;
        part->first_sequence = sequence;
    }
    if (!part->valid || position > part->last_position)
    {
        part->last_position = (uint8_t)position;
        part->last.hash = hash;
        part->last.sequence = sequence;
        part->last.timestamp_us = read_u64(record + RECORD_OFFSET_TIMESTAMP);
    }
    part->valid = true;
    if (!scan->has_sequence || sequence_after(sequence, scan->last_sequence))
    {
        scan->has_sequence = true;
        scan->last_sequence = sequence;
    }
    if (collect)
    {
        replay->entries[replay->count].sector = sector;
        replay->entries[replay->count++].sequence = sequence;
    }
}

static bool scan_sector(history_flash_backend_t *backend, uint32_t base, uint8_t sector,
                        slot_scan_t *scan, replay_t *replay)
{
    /* Discovery needs only the last intact record, so start at the end.
     * A sector without ordered records also needs its first one.
     * Restore scans every page. An erased prefix can hide occupied pages
     * after an interrupted erase and must never become the write cursor. */
    sector_scan_t *part = &scan->sectors[sector];
    for (unsigned n = 0; n < HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR; ++n)
    {
        const unsigned page = replay ? n : HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR - 1u - n;
        if (!read_page(backend, base + page * HISTORY_FLASH_BACKEND_PAGE_SIZE, g_restore_page))
            return false;
        if (page_is_blank(g_restore_page))
            continue;
        if (part->pages <= page)
            part->pages = (uint8_t)(page + 1u);
        for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
        {
            const unsigned index = replay ? i : HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1u - i;
            scan_record(scan, sector, page * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE + index, replay);
            if (!replay && part->valid && (part->last.sequence & RECORD_SEQUENCE_ORDERED) != 0u)
                return true;
        }
    }
    return true;
}

/* Older builds kept sequences increasing only per owner, so numbers of
 * different owners are not comparable. */
static bool legacy_follows(const sector_scan_t *older, const sector_scan_t *newer)
{
    return newer->first_hash == older->last.hash &&
           sequence_after(newer->first_sequence, older->last.sequence);
}

/* Neither sector has an ordered record at its end: no write since the
 * upgrade. An owner that continues across the sector boundary orders them.
 * Otherwise the owner changed there, and a partial sector is the one being
 * filled. Two full sectors with a change at the boundary stay ambiguous. */
static uint8_t newest_legacy_sector(const sector_scan_t *a, const sector_scan_t *b)
{
    const bool b_newer = legacy_follows(a, b);
    if (b_newer != legacy_follows(b, a))
        return b_newer ? 1u : 0u;
    const bool full_a = a->pages == HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR;
    const bool full_b = b->pages == HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR;
    if (full_a != full_b)
        return full_a ? 1u : 0u;
    return sequence_after(a->last.sequence, b->last.sequence) ? 0u : 1u;
}

/* Discovery, restore and relocation must retain exactly the same
 * generation regardless of who requested the slot. The writer's invariant
 * decides: each ordered record exceeds every intact record already in the
 * slot. Physical positions carry no order, since torn pages consume space
 * without consuming sequences and an interrupted erase can leave any part
 * of the old generation. */
static uint8_t newest_sector(const sector_scan_t *a, const sector_scan_t *b)
{
    if (a->valid != b->valid)
        return a->valid ? 0u : 1u;
    if (!a->valid)
        return a->pages >= b->pages ? 0u : 1u;
    if (((a->last.sequence | b->last.sequence) & RECORD_SEQUENCE_ORDERED) == 0u)
        return newest_legacy_sector(a, b);
    return sequence_after(a->last.sequence, b->last.sequence) ? 0u : 1u;
}

static bool scan_slot(history_flash_backend_t *backend, uint8_t slot, slot_scan_t *scan, replay_t *replay)
{
    const uint32_t base = slot * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
    for (uint8_t i = 0; i < HISTORY_FLASH_BACKEND_SECTORS_PER_CHANNEL; ++i)
        if (!scan_sector(backend, base + i * HISTORY_FLASH_BACKEND_SECTOR_SIZE, i, scan, replay))
            return false;
    scan->newest = newest_sector(&scan->sectors[0], &scan->sectors[1]);
    return true;
}

history_flash_backend_result_t history_flash_backend_slot_info(
    history_flash_backend_t *backend, uint8_t slot, history_flash_owner_t *owner)
{
    if (!backend || !backend->ready || !owner || slot >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT)
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;
    slot_scan_t scan = {0};
    if (!scan_slot(backend, slot, &scan, NULL))
        return HISTORY_FLASH_BACKEND_IO;
    if (!scan.has_sequence)
        return HISTORY_FLASH_BACKEND_NOT_BOUND;
    *owner = scan.sectors[scan.newest].last;
    owner->sequence &= ~RECORD_SEQUENCE_ORDERED;
    return HISTORY_FLASH_BACKEND_OK;
}

history_flash_backend_result_t history_flash_backend_slot_owner(
    history_flash_backend_t *backend, uint8_t slot, uint32_t *hash)
{
    if (!hash)
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;
    history_flash_owner_t owner;
    const history_flash_backend_result_t result = history_flash_backend_slot_info(backend, slot, &owner);
    if (result == HISTORY_FLASH_BACKEND_OK)
        *hash = owner.hash;
    return result;
}

static void replay_entries(replay_t *replay, int dropped, history_flash_backend_restore_cb callback,
                           void *context)
{
    /* Bounded insertion sort, including across serial rollover. */
    history_flash_backend_scan_entry_t *entries = replay->entries;
    for (size_t i = 1u; i < replay->count; ++i)
    {
        const history_flash_backend_scan_entry_t item = entries[i];
        size_t j = i;
        while (j > 0u && sequence_after(entries[j - 1u].sequence, item.sequence))
        {
            entries[j] = entries[j - 1u];
            --j;
        }
        entries[j] = item;
    }
    for (size_t i = 0; i < replay->count; ++i)
        if (entries[i].sector != dropped)
            callback(context, &entries[i].record);
}

history_flash_backend_result_t history_flash_backend_restore(history_flash_backend_t *backend,
                                                              uint8_t slot,
                                                              history_flash_backend_scan_entry_t *scratch,
                                                              size_t scratch_capacity,
                                                              history_flash_backend_restore_cb callback,
                                                              void *user_context)
{
    if (!backend || !backend->ready || slot >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT ||
        !scratch || scratch_capacity < HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL)
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;
    history_flash_backend_channel_state_t *state = &backend->channels[slot];
    if (!state->bound)
        return HISTORY_FLASH_BACKEND_NOT_BOUND;

    slot_scan_t scan = {0};
    replay_t replay = {.entries = callback ? scratch : NULL, .hash = state->channel_id_hash};
    if (!scan_slot(backend, slot, &scan, &replay))
        return HISTORY_FLASH_BACKEND_IO;

    uint8_t active = scan.newest;
    if (scan.sectors[active].pages == HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR)
        active ^= 1u;
    int dropped = -1;
    if (active != scan.newest && scan.sectors[active].pages != 0u)
    {
        /* Do not publish a cursor or any samples until erase succeeds. */
        const uint32_t offset = slot * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES +
                                active * HISTORY_FLASH_BACKEND_SECTOR_SIZE;
        if (!backend->storage.erase_sector(backend->storage.context, offset))
            return HISTORY_FLASH_BACKEND_IO;
        dropped = active;
        scan.sectors[active].pages = 0;
    }
    state->active_sector = active;
    state->next_page_in_sector = scan.sectors[active].pages;
    state->next_sequence = scan.has_sequence ? (scan.last_sequence + 1u) & ~RECORD_SEQUENCE_ORDERED : 0u;
    state->staging_count = 0u;
    memset(state->staging_page, 0xFF, sizeof(state->staging_page));
    if (callback)
        replay_entries(&replay, dropped, callback, user_context);
    return HISTORY_FLASH_BACKEND_OK;
}

history_flash_backend_result_t history_flash_backend_move_pending(
    history_flash_backend_t *backend, uint8_t from, uint8_t to,
    history_flash_backend_scan_entry_t *scratch, size_t capacity)
{
    if (!backend || from >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT ||
        to >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT || !backend->channels[from].bound ||
        backend->channels[to].bound)
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;

    const history_flash_backend_channel_state_t *src = &backend->channels[from];
    history_flash_backend_channel_state_t *dst = &backend->channels[to];
    dst->bound = true;
    dst->channel_id_hash = src->channel_id_hash;
    history_flash_backend_result_t result =
        history_flash_backend_restore(backend, to, scratch, capacity, NULL, NULL);
    /* Even a full page awaiting program retry must stay in RAM. Rebase
     * sequences on the destination cursor without triggering a flush. */
    for (unsigned i = 0; result == HISTORY_FLASH_BACKEND_OK && i < src->staging_count; ++i)
    {
        const unsigned offset = i * HISTORY_FLASH_BACKEND_RECORD_SIZE;
        history_flash_backend_record_t record = {0};
        if (decode_record(src->staging_page + offset, src->channel_id_hash, NULL, &record) != RECORD_STATE_VALID)
        {
            result = HISTORY_FLASH_BACKEND_IO;
            break;
        }
        encode_record(&record, dst->next_sequence++, dst->channel_id_hash, dst->staging_page + offset);
        ++dst->staging_count;
    }
    (void)history_flash_backend_bind_channel(backend, result == HISTORY_FLASH_BACKEND_OK ? from : to, NULL);
    return result;
}

/**
 * @brief Erases the inactive sector and flips the active one onto it.
 * @return false if the erase itself fails; @p state is left untouched
 *         (still pointing at the old, full active sector) so the caller can
 *         retry later without losing track of which sector needs erasing.
 */
static bool swap_to_erased_sector(history_flash_backend_t *backend, uint32_t channel_base,
                                  history_flash_backend_channel_state_t *state)
{
    const uint8_t next_active = (uint8_t)(1u - state->active_sector);
    const uint32_t next_sector_base = channel_base + (uint32_t)next_active * HISTORY_FLASH_BACKEND_SECTOR_SIZE;

    if (!backend->storage.erase_sector(backend->storage.context, next_sector_base))
    {
        return false;
    }
    state->active_sector = next_active;
    state->next_page_in_sector = 0u;
    return true;
}

/**
 * @brief Program the staging page to Flash once full, swapping sectors if
 *        the active sector is now completely written.
 *
 * No-op (returns OK) if the staging buffer is not yet full. If a previous
 * sector-swap erase failed, next_page_in_sector is left at the
 * out-of-range sentinel; this function now retries that erase on every
 * subsequent call (rather than refusing unconditionally) before attempting
 * to program the still-pending staged page -- a single transient erase
 * failure (Flash busy, a coordinator timeout, momentary contention with
 * another subsystem) must not permanently wedge this channel's history the
 * way it previously could (MEM-02: fixed 2026-09-09). Writes to this slot
 * are refused only while the erase keeps failing; the already-programmed
 * sector remains readable meanwhile, and no staged sample is lost while
 * retrying (history_flash_backend_append() does not touch staging_page
 * until this function returns OK).
 *
 * @note Hardware side effect: up to one Flash erase call (the pending
 *       retry, if any) plus one Flash program call, plus (only on a fresh
 *       sector boundary) one more Flash erase call, per invocation.
 */
static history_flash_backend_result_t flush_staging_if_full(history_flash_backend_t *backend, uint8_t slot)
{
    history_flash_backend_channel_state_t *state = &backend->channels[slot];
    uint32_t channel_base;
    uint32_t sector_base;
    uint32_t page_offset;

    if (state->staging_count < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE)
    {
        return HISTORY_FLASH_BACKEND_OK;
    }

    channel_base = (uint32_t)slot * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;

    if (state->next_page_in_sector >= HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR)
    {
        if (!swap_to_erased_sector(backend, channel_base, state))
        {
            return HISTORY_FLASH_BACKEND_IO;
        }
    }

    sector_base = channel_base + (uint32_t)state->active_sector * HISTORY_FLASH_BACKEND_SECTOR_SIZE;
    page_offset = sector_base + (uint32_t)state->next_page_in_sector * HISTORY_FLASH_BACKEND_PAGE_SIZE;

    /* A failed program may have changed NOR before reporting failure.
     * Recognize an already completed page and never program torn data
     * a second time. Recovery skips the damaged page on the next scan. */
    if (!read_page(backend, page_offset, g_restore_page))
        return HISTORY_FLASH_BACKEND_IO;
    if (page_is_blank(g_restore_page))
    {
        if (!backend->storage.program_page(backend->storage.context, page_offset, state->staging_page))
            return HISTORY_FLASH_BACKEND_IO;
    }
    else if (memcmp(g_restore_page, state->staging_page, HISTORY_FLASH_BACKEND_PAGE_SIZE) != 0)
        return HISTORY_FLASH_BACKEND_IO;

    memset(state->staging_page, 0xFF, sizeof(state->staging_page));
    state->staging_count = 0u;
    state->next_page_in_sector++;

    if (state->next_page_in_sector >= HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR)
    {
        /* Proactively erase the now-stale sector so the *next* fill doesn't
         * have to wait on it; swap_to_erased_sector() leaves state
         * untouched on failure, so a later call retries this exactly like
         * the stuck-sentinel case above. */
        (void)swap_to_erased_sector(backend, channel_base, state);
    }

    return HISTORY_FLASH_BACKEND_OK;
}

history_flash_backend_result_t history_flash_backend_append(history_flash_backend_t *backend,
                                                             uint8_t slot,
                                                             const history_flash_backend_record_t *record)
{
    history_flash_backend_channel_state_t *state;
    size_t offset_in_page;
    uint8_t encoded[HISTORY_FLASH_BACKEND_RECORD_SIZE];

    if (backend == NULL || !backend->ready || slot >= HISTORY_FLASH_BACKEND_CHANNEL_COUNT || record == NULL)
    {
        return HISTORY_FLASH_BACKEND_INVALID_ARGUMENT;
    }
    state = &backend->channels[slot];
    if (!state->bound)
    {
        return HISTORY_FLASH_BACKEND_NOT_BOUND;
    }

    if (flush_staging_if_full(backend, slot) != HISTORY_FLASH_BACKEND_OK)
    {
        /* Accepted data loss: this newest sample is not persisted to Flash
         * because a previous page is still stuck; the PSRAM ring (owned by
         * services/history_service.c) already retains it in RAM. */
        return HISTORY_FLASH_BACKEND_IO;
    }

    offset_in_page = (size_t)state->staging_count * HISTORY_FLASH_BACKEND_RECORD_SIZE;
    encode_record(record, state->next_sequence, state->channel_id_hash, encoded);
    memcpy(&state->staging_page[offset_in_page], encoded, HISTORY_FLASH_BACKEND_RECORD_SIZE);
    state->next_sequence++;
    state->staging_count++;

    (void)flush_staging_if_full(backend, slot);
    return HISTORY_FLASH_BACKEND_OK;
}

#if defined(PICO_ON_DEVICE)
/** @brief Storage read callback: bounds-checked direct XIP read at OTA_LAYOUT_HISTORY_ORIGIN + offset. */
static bool history_flash_read(void *unused, uint32_t offset, uint8_t *dst, size_t n)
{
    (void)unused;
    if (offset > OTA_LAYOUT_HISTORY_SIZE_BYTES || n > OTA_LAYOUT_HISTORY_SIZE_BYTES - offset)
    {
        return false;
    }
    memcpy(dst, (const void *)(uintptr_t)(OTA_LAYOUT_HISTORY_ORIGIN + offset), n);
    return true;
}

/** @brief Storage program callback: bounds-checked, routed through the shared flash_operation_coordinator. */
static bool history_flash_program(void *unused, uint32_t offset, const uint8_t page[HISTORY_FLASH_BACKEND_PAGE_SIZE])
{
    (void)unused;
    if (offset > OTA_LAYOUT_HISTORY_SIZE_BYTES - HISTORY_FLASH_BACKEND_PAGE_SIZE)
    {
        return false;
    }
    return flash_operation_program_page(OTA_LAYOUT_HISTORY_OFFSET_BYTES + offset, page) == FLASH_OPERATION_OK;
}

/** @brief Storage erase callback: bounds-checked, routed through the shared flash_operation_coordinator. */
static bool history_flash_erase(void *unused, uint32_t offset)
{
    (void)unused;
    if (offset > OTA_LAYOUT_HISTORY_SIZE_BYTES - HISTORY_FLASH_BACKEND_SECTOR_SIZE)
    {
        return false;
    }
    return flash_operation_erase_sector(OTA_LAYOUT_HISTORY_OFFSET_BYTES + offset) == FLASH_OPERATION_OK;
}

void history_flash_backend_init_flash(history_flash_backend_t *backend)
{
    const history_flash_backend_storage_t storage = {
        .context = NULL,
        .read = history_flash_read,
        .program_page = history_flash_program,
        .erase_sector = history_flash_erase,
    };
    history_flash_backend_init(backend, &storage);
}
#else
void history_flash_backend_init_flash(history_flash_backend_t *backend)
{
    history_flash_backend_init(backend, NULL);
}
#endif
