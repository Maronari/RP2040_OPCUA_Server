#include "drivers/history_flash_backend.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "services/maintenance_journal_codec.h"

#include "mock_nor.h"

/* Host test stand-in for the caller-owned restore scratch buffer that a
 * real caller (services/history_service.c) allocates from PSRAM. */
static history_flash_backend_scan_entry_t g_restore_scratch[HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL];

typedef struct
{
    history_flash_backend_record_t records[HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL];
    size_t count;
} replay_capture_t;

static void capture_replay(void *user_context, const history_flash_backend_record_t *record)
{
    replay_capture_t *capture = (replay_capture_t *)user_context;

    assert(capture->count < HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL);
    capture->records[capture->count++] = *record;
}

static history_flash_backend_record_t make_record(telemetry_channel_value_type_t type, uint64_t timestamp,
                                                   uint64_t raw)
{
    history_flash_backend_record_t record;

    memset(&record, 0, sizeof(record));
    record.value_type = type;
    record.quality = SERVICE_QUALITY_GOOD;
    record.source_timestamp_unix_us = timestamp;
    switch (type)
    {
    case TELEMETRY_CHANNEL_VALUE_FLOAT:
        record.value.f32 = (float)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_DOUBLE:
        record.value.f64 = (double)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_INT32:
        record.value.i32 = (int32_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_UINT32:
        record.value.u32 = (uint32_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_INT64:
        record.value.i64 = (int64_t)raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_UINT64:
        record.value.u64 = raw;
        break;
    case TELEMETRY_CHANNEL_VALUE_BOOLEAN:
        record.value.boolean = raw != 0u;
        break;
    default:
        break;
    }
    return record;
}

static void test_empty_restore(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(backend.ready);
    assert(history_flash_backend_bind_channel(&backend, 0u, "channel.a") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 0u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);
    assert(capture.count == 0u);
    assert(backend.channels[0].active_sector == 0u);
    assert(backend.channels[0].next_page_in_sector == 0u);
    assert(backend.channels[0].next_sequence == 0u);
}

static void test_mixed_value_types_round_trip(void)
{
    static const telemetry_channel_value_type_t types[HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE] = {
        TELEMETRY_CHANNEL_VALUE_FLOAT,  TELEMETRY_CHANNEL_VALUE_DOUBLE, TELEMETRY_CHANNEL_VALUE_INT32,
        TELEMETRY_CHANNEL_VALUE_UINT32, TELEMETRY_CHANNEL_VALUE_INT64,  TELEMETRY_CHANNEL_VALUE_UINT64,
        TELEMETRY_CHANNEL_VALUE_BOOLEAN, TELEMETRY_CHANNEL_VALUE_FLOAT,
    };
    history_flash_backend_t backend;
    replay_capture_t capture = {0};

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 3u, "channel.mixed") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 3u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);
    assert(capture.count == 0u);

    /* Exactly one page's worth: nothing flushes to Flash until the 8th
     * append (this is the "batched, not synchronous" write policy). */
    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1u; ++i)
    {
        const history_flash_backend_record_t record = make_record(types[i], 1000u + i, i + 1u);

        assert(history_flash_backend_append(&backend, 3u, &record) == HISTORY_FLASH_BACKEND_OK);
    }
    assert(g_flash[3u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES] == 0xFFu); /* still unwritten */

    {
        const history_flash_backend_record_t last =
            make_record(types[HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1u], 1007u, 8u);
        assert(history_flash_backend_append(&backend, 3u, &last) == HISTORY_FLASH_BACKEND_OK);
    }
    assert(g_flash[3u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES] != 0xFFu); /* page flushed */

    /* Restart: rebind and restore, verify every type/value/timestamp
     * survives in the original order. */
    {
        history_flash_backend_t restarted;
        replay_capture_t restore_capture = {0};

        history_flash_backend_init(&restarted, &g_mock_storage);
        assert(history_flash_backend_bind_channel(&restarted, 3u, "channel.mixed") == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&restarted, 3u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &restore_capture) ==
               HISTORY_FLASH_BACKEND_OK);
        assert(restore_capture.count == HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE);
        for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
        {
            assert(restore_capture.records[i].value_type == types[i]);
            assert(restore_capture.records[i].source_timestamp_unix_us == 1000u + i);
        }
        assert(restore_capture.records[0].value.f32 == 1.0f);
        assert(restore_capture.records[1].value.f64 == 2.0);
        assert(restore_capture.records[2].value.i32 == 3);
        assert(restore_capture.records[3].value.u32 == 4u);
        assert(restore_capture.records[4].value.i64 == 5);
        assert(restore_capture.records[5].value.u64 == 6u);
        assert(restore_capture.records[6].value.boolean == true);
        assert(restore_capture.records[7].value.f32 == 8.0f);
        assert(restarted.channels[3].next_page_in_sector == 1u);
        assert(restarted.channels[3].next_sequence == HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE);
    }
}

static void test_sector_wraparound(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};
    const size_t total_records = HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL + 40u; /* force >1 full swap */

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 7u, "channel.ring") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 7u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);

    for (size_t i = 0u; i < total_records; ++i)
    {
        const history_flash_backend_record_t record =
            make_record(TELEMETRY_CHANNEL_VALUE_UINT32, 2000u + i, i);
        assert(history_flash_backend_append(&backend, 7u, &record) == HISTORY_FLASH_BACKEND_OK);
    }

    {
        history_flash_backend_t restarted;
        replay_capture_t restore_capture = {0};

        history_flash_backend_init(&restarted, &g_mock_storage);
        assert(history_flash_backend_bind_channel(&restarted, 7u, "channel.ring") == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&restarted, 7u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &restore_capture) ==
               HISTORY_FLASH_BACKEND_OK);

        /* Retention degrades to whole-sector granularity: at least one full
         * sector (128 records) and never more than the frozen 256-record
         * capacity are retrievable after repeated swaps. */
        assert(restore_capture.count >= HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE);
        assert(restore_capture.count <= HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL);
        for (size_t i = 1u; i < restore_capture.count; ++i)
        {
            assert(restore_capture.records[i].source_timestamp_unix_us >
                   restore_capture.records[i - 1u].source_timestamp_unix_us);
        }
        /* The newest record must always survive a swap. */
        assert(restore_capture.records[restore_capture.count - 1u].source_timestamp_unix_us ==
               2000u + total_records - 1u);
    }
}

static void test_torn_record_is_skipped(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 1u, "channel.torn") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 1u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);

    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
    {
        const history_flash_backend_record_t record = make_record(TELEMETRY_CHANNEL_VALUE_INT32, 3000u + i, i);
        assert(history_flash_backend_append(&backend, 1u, &record) == HISTORY_FLASH_BACKEND_OK);
    }

    /* Simulate power loss mid-write corrupting one record's payload bytes
     * (NOR flash can only clear further bits, so flipping a payload byte
     * toward 0x00 is a physically realizable torn-write outcome). Target the
     * first byte of the raw-value field (record-relative offset 12, see
     * RECORD_OFFSET_RAW_VALUE in drivers/src/history_flash_backend.c): for
     * record index 3 the raw value is 3, so that byte is non-zero and
     * clearing it is guaranteed to change the CRC-covered bytes (unlike a
     * fixed offset that could land on an already-zero byte of a
     * variable-width field and silently no-op). */
    {
        const uint32_t channel_base = 1u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
        g_flash[channel_base + 3u * HISTORY_FLASH_BACKEND_RECORD_SIZE + 12u] = 0x00u;
    }

    {
        history_flash_backend_t restarted;
        replay_capture_t restore_capture = {0};

        history_flash_backend_init(&restarted, &g_mock_storage);
        assert(history_flash_backend_bind_channel(&restarted, 1u, "channel.torn") == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&restarted, 1u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &restore_capture) ==
               HISTORY_FLASH_BACKEND_OK);

        /* 7 of 8 records survive; the torn one is skipped, never exposed. */
        assert(restore_capture.count == HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1u);
        for (size_t i = 0u; i < restore_capture.count; ++i)
        {
            assert(restore_capture.records[i].source_timestamp_unix_us != 3003u);
        }
    }
}

static void test_foreign_channel_hash_mismatch_is_skipped(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 2u, "channel.original") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 2u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);
    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
    {
        const history_flash_backend_record_t record = make_record(TELEMETRY_CHANNEL_VALUE_UINT32, 4000u + i, i);
        assert(history_flash_backend_append(&backend, 2u, &record) == HISTORY_FLASH_BACKEND_OK);
    }

    /* Configuration changed across reboot: slot 2 is now a different
     * channel. Its old physical data must never be exposed as this
     * channel's history. */
    {
        history_flash_backend_t restarted;
        replay_capture_t restore_capture = {0};

        history_flash_backend_init(&restarted, &g_mock_storage);
        assert(history_flash_backend_bind_channel(&restarted, 2u, "channel.replaced") == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&restarted, 2u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &restore_capture) ==
               HISTORY_FLASH_BACKEND_OK);
        assert(restore_capture.count == 0u);
        /* Hidden records still advance the slot cursor across owners. */
        assert(restarted.channels[2].next_sequence == HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE);
    }
}

static void test_same_id_changed_source(void)
{
    history_flash_backend_t backend;
    reset_flash();
    /* Boot before cleanup, lazy rebind and a reboot after the new page. */
    const uint32_t sources[] = {11, 11, 22, 22};
    const size_t page = HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE;
    for (unsigned pass = 0; pass < 4; ++pass)
    {
        replay_capture_t replay = {0};
        history_flash_backend_init(&backend, &g_mock_storage);
        assert(history_flash_backend_bind_source(&backend, 2, "point0", sources[pass]) == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&backend, 2, g_restore_scratch,
               HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
        assert(replay.count == (pass % 2 ? page : 0));
        if (pass % 2)
        {
            assert(replay.records[0].source_timestamp_unix_us == 4000 + (pass - 1) * page);
            continue;
        }
        if (pass == 2)
        {
            /* Also exercise an in-place clear and lazy bind on first sample. */
            assert(history_flash_backend_bind_channel(&backend, 2, NULL) == HISTORY_FLASH_BACKEND_OK);
            assert(history_flash_backend_bind_source(&backend, 2, "point0", sources[pass]) == HISTORY_FLASH_BACKEND_OK);
            assert(history_flash_backend_restore(&backend, 2, g_restore_scratch,
                   HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
            assert(!replay.count);
        }
        for (size_t i = 0; i < page; ++i)
        {
            const history_flash_backend_record_t r = make_record(TELEMETRY_CHANNEL_VALUE_DOUBLE,
                                                                 4000 + pass * page + i, i);
            assert(history_flash_backend_append(&backend, 2, &r) == HISTORY_FLASH_BACKEND_OK);
        }
    }
}

static void test_interrupted_swap_recovers_newer_generation(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};
    const uint32_t channel_base = 5u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 5u, "channel.swap") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 5u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);

    /* Fill sector A completely (128 records), then fill sector B completely
     * too (128 more) without letting the driver's own erase-on-swap run
     * ahead of us: append exactly enough records to complete sector B's
     * last page and stop there, leaving sector A un-erased even though the
     * implementation would normally have erased it already. To simulate a
     * genuinely *interrupted* swap (crash between "B just completed" and
     * "A erased"), manually restore A's bytes after the fact. */
    {
        uint8_t sector_a_snapshot[HISTORY_FLASH_BACKEND_SECTOR_SIZE];
        const size_t total_to_fill_both_sectors =
            HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE * 2u;

        for (size_t i = 0u; i < total_to_fill_both_sectors; ++i)
        {
            const history_flash_backend_record_t record = make_record(TELEMETRY_CHANNEL_VALUE_UINT32, 5000u + i, i);

            assert(history_flash_backend_append(&backend, 5u, &record) == HISTORY_FLASH_BACKEND_OK);
            if (i == HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR * HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE - 1u)
            {
                /* Sector A just became full and the driver already erased
                 * sector B ahead of use (that erase is idempotent/harmless
                 * to redo). Snapshot A here, before it eventually gets
                 * reclaimed by a later natural swap. */
                memcpy(sector_a_snapshot, &g_flash[channel_base], sizeof(sector_a_snapshot));
            }
        }

        /* At this point the driver has already advanced past both sectors
         * naturally (steady state). Force the specific "interrupted swap"
         * byte pattern: sector A restored to its old, still-fully-valid
         * generation (as if the erase that should have reclaimed it never
         * completed), while sector B holds the newer generation. */
        memcpy(&g_flash[channel_base], sector_a_snapshot, sizeof(sector_a_snapshot));
    }

    {
        history_flash_backend_t restarted;
        replay_capture_t restore_capture = {0};

        history_flash_backend_init(&restarted, &g_mock_storage);
        assert(history_flash_backend_bind_channel(&restarted, 5u, "channel.swap") == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_restore(&restarted, 5u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &restore_capture) ==
               HISTORY_FLASH_BACKEND_OK);

        /* Only the newer generation (higher sequence numbers) is replayed;
         * the stale, should-have-been-erased sector is dropped and actually
         * erased as part of completing the interrupted swap. */
        assert(restore_capture.count > 0u);
        for (size_t i = 1u; i < restore_capture.count; ++i)
        {
            assert(restore_capture.records[i].source_timestamp_unix_us >
                   restore_capture.records[i - 1u].source_timestamp_unix_us);
        }
        /* The recovered active sector must be freshly erased and ready. */
        assert(restarted.channels[5].next_page_in_sector == 0u);
    }
}

/* Regression coverage for widening channel_id_hash from 8 to 32 bits: a
 * record hand-crafted exactly as the pre-widening backend would have
 * written it must never be decoded as valid under the current layout, even
 * though its CRC32 (computed over the same [0,28) byte range in both
 * layouts) still validates. Only the new RECORD_FORMAT_VERSION byte -- at
 * the exact offset the old layout always wrote as its fixed 0xA5
 * valid-marker byte -- can and does catch this. */
static void test_old_format_record_is_rejected(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture = {0};
    uint8_t old_record[HISTORY_FLASH_BACKEND_RECORD_SIZE];
    uint32_t channel_base;

    reset_flash();
    memset(old_record, 0xFF, sizeof(old_record));
    /* Old layout: RECORD_OFFSET_SEQUENCE = 0, 8 bytes (uint64). */
    for (size_t i = 0u; i < 8u; ++i)
    {
        old_record[0u + i] = (uint8_t)(0x1122334455667788ULL >> (8u * i));
    }
    /* Old layout: RECORD_OFFSET_TIMESTAMP = 8, 8 bytes. */
    for (size_t i = 0u; i < 8u; ++i)
    {
        old_record[8u + i] = (uint8_t)(9000ULL >> (8u * i));
    }
    /* Old layout: RECORD_OFFSET_RAW_VALUE = 16, 8 bytes. */
    for (size_t i = 0u; i < 8u; ++i)
    {
        old_record[16u + i] = (uint8_t)(42ULL >> (8u * i));
    }
    old_record[24] = (uint8_t)TELEMETRY_CHANNEL_VALUE_UINT32; /* old RECORD_OFFSET_VALUE_TYPE */
    old_record[25] = (uint8_t)SERVICE_QUALITY_GOOD;           /* old RECORD_OFFSET_QUALITY */
    /* Old RECORD_OFFSET_HASH (1 byte) deliberately chosen to equal 0xA5:
     * this byte lands on the *new* layout's RECORD_OFFSET_MARKER, so the
     * new marker check spuriously passes too -- proving the format check,
     * not the marker check, is what rejects this record. */
    old_record[26] = 0xA5u;
    old_record[27] = 0xA5u; /* old RECORD_OFFSET_MARKER (RECORD_MARKER_VALID) */
    {
        const uint32_t crc = maintenance_journal_codec_crc32(old_record, 28u);

        for (size_t i = 0u; i < 4u; ++i)
        {
            old_record[28u + i] = (uint8_t)(crc >> (8u * i));
        }
    }

    channel_base = 9u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
    memcpy(&g_flash[channel_base], old_record, sizeof(old_record));

    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 9u, "channel.upgraded") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 9u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture) == HISTORY_FLASH_BACKEND_OK);

    assert(capture.count == 0u);
    assert(backend.channels[9].next_sequence == 0u);
}

/* Regression coverage that channel_id_hash is genuinely a full 32-bit value
 * now, not an 8-bit value zero-extended into a wider field: two distinct
 * channel ids must produce distinct stored hashes, and the upper three
 * bytes of the hash (which an unwidened 8-bit scheme could never populate)
 * must not all be zero. */
static void test_channel_id_hash_uses_full_32_bits(void)
{
    history_flash_backend_t backend;
    replay_capture_t capture_a = {0};
    replay_capture_t capture_b = {0};
    /* RECORD_OFFSET_HASH in drivers/src/history_flash_backend.c. */
    const uint32_t hash_offset = 22u;

    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 4u, "channel.hash.a") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_bind_channel(&backend, 6u, "channel.hash.b") == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 4u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture_a) == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(&backend, 6u, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &capture_b) == HISTORY_FLASH_BACKEND_OK);

    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
    {
        const history_flash_backend_record_t record_a = make_record(TELEMETRY_CHANNEL_VALUE_UINT32, 6000u + i, i);
        const history_flash_backend_record_t record_b = make_record(TELEMETRY_CHANNEL_VALUE_UINT32, 7000u + i, i);

        assert(history_flash_backend_append(&backend, 4u, &record_a) == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_append(&backend, 6u, &record_b) == HISTORY_FLASH_BACKEND_OK);
    }

    {
        const uint32_t base_a = 4u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
        const uint32_t base_b = 6u * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
        const uint8_t *hash_a = &g_flash[base_a + hash_offset];
        const uint8_t *hash_b = &g_flash[base_b + hash_offset];

        assert(memcmp(hash_a, hash_b, 4u) != 0);
        assert(hash_a[1] != 0u || hash_a[2] != 0u || hash_a[3] != 0u);
        assert(hash_b[1] != 0u || hash_b[2] != 0u || hash_b[3] != 0u);
    }
}

static bool failed_erase(void *context, uint32_t offset)
{
    (void)context;
    (void)offset;
    return false;
}

static void append_records(history_flash_backend_t *backend, const char *id, unsigned count)
{
    assert(history_flash_backend_bind_channel(backend, 0, id) == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(backend, 0, g_restore_scratch, HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL,
                                         NULL, NULL) == HISTORY_FLASH_BACKEND_OK);
    for (unsigned i = 0; i < count; ++i)
    {
        const history_flash_backend_record_t record = {.value.f32 = 1, .value_type = TELEMETRY_CHANNEL_VALUE_FLOAT,
            .quality = SERVICE_QUALITY_GOOD, .source_timestamp_unix_us = 1000u + i};
        assert(history_flash_backend_append(backend, 0, &record) == HISTORY_FLASH_BACKEND_OK);
    }
}

/* Both sectors are full after a failed swap. A third source has no records
 * of its own, but must reclaim the older sector and leave the last committed
 * owner intact until its own first page is written. */
static void test_foreign_swap_keeps_last_owner(void)
{
    for (unsigned newest = 0; newest < 2; ++newest)
    {
        history_flash_backend_t backend;
        uint32_t owner;
        reset_flash();
        history_flash_backend_init(&backend, &g_mock_storage);
        append_records(&backend, "old", newest ? 128 : 256);
        append_records(&backend, "new", 120);
        backend.storage.erase_sector = failed_erase;
        for (unsigned i = 0; i < 8; ++i)
        {
            const history_flash_backend_record_t record = {.value.f32 = 2,
                .value_type = TELEMETRY_CHANNEL_VALUE_FLOAT, .quality = SERVICE_QUALITY_GOOD,
                .source_timestamp_unix_us = 1};
            assert(history_flash_backend_append(&backend, 0, &record) == HISTORY_FLASH_BACKEND_OK);
        }
        backend.storage.erase_sector = mock_erase;
        assert(g_flash[0] != 0xff && g_flash[HISTORY_FLASH_BACKEND_SECTOR_SIZE] != 0xff);
        assert(history_flash_backend_slot_owner(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
        assert(owner == history_flash_backend_id_hash("new"));
        append_records(&backend, "third", 1);
        assert(g_flash[(newest ^ 1u) * HISTORY_FLASH_BACKEND_SECTOR_SIZE] == 0xff);
        assert(history_flash_backend_slot_owner(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
        assert(owner == history_flash_backend_id_hash("new"));
        append_records(&backend, "third", 8);
        assert(history_flash_backend_slot_owner(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
        assert(owner == history_flash_backend_id_hash("third"));
    }
}

static unsigned read_count, fail_read_at;

static bool interrupted_read(void *context, uint32_t offset, uint8_t *out, size_t size)
{
    return ++read_count != fail_read_at && mock_read(context, offset, out, size);
}

static void fill_interrupted(history_flash_backend_t *backend, unsigned initial)
{
    reset_flash();
    history_flash_backend_init(backend, &g_mock_storage);
    append_records(backend, "old", initial);
    backend->storage.erase_sector = failed_erase;
    append_records(backend, "new", 128);
    backend->storage.erase_sector = mock_erase;
}

static void assert_latest(history_flash_backend_t *backend, uint32_t sequence)
{
    history_flash_owner_t owner;
    assert(history_flash_backend_slot_info(backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
    assert(owner.hash == history_flash_backend_id_hash("new"));
    assert(owner.sequence == sequence);
}

/* Discovery and recovery must agree for any requested binding. */
static void check_interrupted_binding(unsigned initial, const char *binding)
{
    history_flash_backend_t backend;
    fill_interrupted(&backend, initial);
    const unsigned newest = initial == 128 ? 1 : 0;
    const uint32_t base = newest * HISTORY_FLASH_BACKEND_SECTOR_SIZE;
    uint8_t committed[HISTORY_FLASH_BACKEND_SECTOR_SIZE];
    memcpy(committed, g_flash + base, sizeof(committed));
    assert_latest(&backend, initial + 127);
    assert(history_flash_backend_bind_channel(&backend, 0, binding) == HISTORY_FLASH_BACKEND_OK);
    replay_capture_t replay = {0};
    assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
        HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
    assert(memcmp(committed, g_flash + base, sizeof(committed)) == 0);
    assert(replay.count == (strcmp(binding, "new") == 0 ? 128u : 0u));
    assert(backend.channels[0].active_sector == (newest ^ 1u));
    assert(backend.channels[0].next_sequence == initial + 128);
    assert_latest(&backend, initial + 127);
}

static void test_restore_faults(void)
{
    history_flash_backend_t backend;
    fill_interrupted(&backend, 128);
    uint8_t saved[HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES];
    memcpy(saved, g_flash, sizeof(saved));
    replay_capture_t replay = {0};
    backend.storage.read = interrupted_read;
    const unsigned pages = HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR * 2;
    for (fail_read_at = 1; fail_read_at <= pages; ++fail_read_at)
    {
        read_count = 0;
        assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
            HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_IO);
        assert(replay.count == 0 && memcmp(g_flash, saved, sizeof(saved)) == 0);
    }
    backend.storage.read = mock_read;
    backend.storage.erase_sector = failed_erase;
    assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
        HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_IO);
    assert(replay.count == 0 && memcmp(g_flash, saved, sizeof(saved)) == 0);
    backend.storage.erase_sector = mock_erase;
    assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
        HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
    assert(replay.count == 128);
}

static void test_partial_erase(void)
{
    history_flash_backend_t backend;
    for (unsigned initial = 128; initial <= 256; initial += 128)
    {
        const unsigned pages = HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR;
        for (unsigned trial = 0; trial < 2 * (pages - 1); ++trial)
        {
            fill_interrupted(&backend, initial);
            const unsigned stale = initial == 128 ? 0 : 1;
            const unsigned cut = 1 + trial / 2;
            const unsigned offset = trial % 2 ? pages - cut : 0;
            uint8_t *sector = g_flash + stale * HISTORY_FLASH_BACKEND_SECTOR_SIZE;
            memset(sector + offset * HISTORY_FLASH_BACKEND_PAGE_SIZE, 0xff, cut * HISTORY_FLASH_BACKEND_PAGE_SIZE);
            assert_latest(&backend, initial + 127);
            append_records(&backend, "new", 8);
            assert_latest(&backend, initial + 135);
            for (size_t i = HISTORY_FLASH_BACKEND_PAGE_SIZE; i < HISTORY_FLASH_BACKEND_SECTOR_SIZE; ++i)
                assert(sector[i] == 0xff);
        }
    }
}

static unsigned program_bytes, programs;

static bool torn_program(void *context, uint32_t offset, const uint8_t *page)
{
    (void)context;
    ++programs;
    assert(offset == HISTORY_FLASH_BACKEND_PAGE_SIZE);
    memcpy(g_flash + offset, page, program_bytes);
    return false;
}

/* Include both extremes: no bits programmed and success followed by a
 * lost acknowledgement. A retry must not program non-erased cells. */
static void test_program_cuts(void)
{
    for (program_bytes = 0; program_bytes <= HISTORY_FLASH_BACKEND_PAGE_SIZE; ++program_bytes)
    {
        history_flash_backend_t backend;
        reset_flash();
        history_flash_backend_init(&backend, &g_mock_storage);
        append_records(&backend, "old", 8);
        programs = 0;
        backend.storage.program_page = torn_program;
        append_records(&backend, "new", 8);
        const history_flash_backend_record_t r = make_record(TELEMETRY_CHANNEL_VALUE_FLOAT, 2000, 5);
        const history_flash_backend_result_t result = history_flash_backend_append(&backend, 0, &r);
        assert(result == (program_bytes == HISTORY_FLASH_BACKEND_PAGE_SIZE ?
                          HISTORY_FLASH_BACKEND_OK : HISTORY_FLASH_BACKEND_IO));
        assert(programs == (program_bytes == 0 ? 2u : 1u));
        history_flash_backend_init(&backend, &g_mock_storage);
        history_flash_owner_t owner;
        assert(history_flash_backend_slot_info(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
        assert(history_flash_backend_bind_channel(&backend, 0, "new") == HISTORY_FLASH_BACKEND_OK);
        replay_capture_t replay = {0};
        assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
            HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
        assert(owner.hash == history_flash_backend_id_hash(replay.count ? "new" : "old"));
        assert(replay.count >= program_bytes / HISTORY_FLASH_BACKEND_RECORD_SIZE);
        assert(replay.count <= (program_bytes + HISTORY_FLASH_BACKEND_RECORD_SIZE - 1) /
                               HISTORY_FLASH_BACKEND_RECORD_SIZE);
        for (unsigned i = 0; i < replay.count; ++i)
            assert(replay.records[i].source_timestamp_unix_us == 1000u + i);
        assert(backend.channels[0].next_page_in_sector == (program_bytes ? 2 : 1));
    }
}

static void test_sequence_rollover(void)
{
    history_flash_backend_t backend;
    reset_flash();
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_bind_channel(&backend, 0, "new") == HISTORY_FLASH_BACKEND_OK);
    backend.channels[0].next_sequence = UINT32_MAX - 127;
    for (unsigned i = 0; i < 256; ++i)
    {
        if (i == 255)
            backend.storage.erase_sector = failed_erase;
        const history_flash_backend_record_t r = make_record(TELEMETRY_CHANNEL_VALUE_FLOAT, i, i);
        assert(history_flash_backend_append(&backend, 0, &r) == HISTORY_FLASH_BACKEND_OK);
        if (i == 135)
        {
            replay_capture_t replay = {0};
            assert(history_flash_backend_restore(&backend, 0, g_restore_scratch,
                HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay) == HISTORY_FLASH_BACKEND_OK);
            assert(replay.count == 136);
            for (unsigned j = 0; j < replay.count; ++j)
                assert(replay.records[j].source_timestamp_unix_us == j);
        }
    }
    assert_latest(&backend, 127);
    backend.storage.erase_sector = mock_erase;
    append_records(&backend, "new", 8);
    assert_latest(&backend, 135);
}

/* A torn page followed by an interrupted erase. Positions and sequences
 * then differ, so only the records' own order can identify the newest
 * sector. The next generation must also survive. */
static unsigned torn_bytes, torn_pages;
static unsigned erase_from, erase_to;

static bool tear_page(void *context, uint32_t offset, const uint8_t *page)
{
    (void)context;
    memcpy(g_flash + offset, page, torn_bytes);
    return false;
}

static bool cut_erase(void *context, uint32_t offset)
{
    (void)context;
    memset(g_flash + offset + erase_from, 0xff, erase_to - erase_from);
    return false;
}

static size_t reboot(history_flash_backend_t *backend, const char *id, replay_capture_t *replay)
{
    history_flash_backend_init(backend, &g_mock_storage);
    memset(replay, 0, sizeof(*replay));
    assert(history_flash_backend_bind_channel(backend, 0, id) == HISTORY_FLASH_BACKEND_OK);
    assert(history_flash_backend_restore(backend, 0, g_restore_scratch,
        HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, replay) == HISTORY_FLASH_BACKEND_OK);
    return replay->count;
}

static void append_series(history_flash_backend_t *backend, unsigned count, uint64_t *clock)
{
    for (unsigned i = 0; i < count; ++i)
    {
        const history_flash_backend_record_t r = make_record(TELEMETRY_CHANNEL_VALUE_FLOAT, ++*clock, 1);
        assert(history_flash_backend_append(backend, 0, &r) == HISTORY_FLASH_BACKEND_OK);
    }
}

static void check_torn_then_cut(unsigned initial)
{
    history_flash_backend_t backend;
    replay_capture_t replay;
    uint64_t clock = 0;
    reset_flash();
    reboot(&backend, "point", &replay);
    append_series(&backend, initial + 8, &clock);
    for (unsigned i = 0; i < torn_pages; ++i)
    {
        backend.storage.program_page = tear_page;
        append_series(&backend, 8, &clock);
        reboot(&backend, "point", &replay);
    }
    const unsigned kept = 8 + torn_pages * (torn_bytes / HISTORY_FLASH_BACKEND_RECORD_SIZE);
    backend.storage.erase_sector = cut_erase;
    append_series(&backend, 120 - 8 * torn_pages, &clock);

    history_flash_owner_t owner;
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_slot_info(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
    assert(owner.timestamp_us == clock);
    const unsigned expected = kept + 120 - 8 * torn_pages;
    assert(reboot(&backend, "point", &replay) == expected);
    append_series(&backend, 64, &clock);
    assert(reboot(&backend, "point", &replay) == expected + 64);
    assert(replay.records[0].source_timestamp_unix_us == initial + 1);
    assert(replay.records[expected + 63].source_timestamp_unix_us == clock);
    for (unsigned i = 1; i < replay.count; ++i)
        assert(replay.records[i].source_timestamp_unix_us > replay.records[i - 1].source_timestamp_unix_us);
}

static void test_torn_then_cut(void)
{
    const unsigned cuts[][2] = {{0, 0}, {0, 2048}, {2048, 4096}, {1, 4096}, {0, 4095}, {1000, 3000}, {0, 4096}};
    for (unsigned initial = 128; initial <= 256; initial += 128)
        for (torn_pages = 1; torn_pages <= 14; torn_pages += torn_pages < 3 ? 1 : 11)
            for (torn_bytes = 1; torn_bytes <= HISTORY_FLASH_BACKEND_PAGE_SIZE; torn_bytes += 15)
                for (unsigned i = 0; i < sizeof(cuts) / sizeof(cuts[0]); ++i)
                {
                    erase_from = cuts[i][0];
                    erase_to = cuts[i][1];
                    check_torn_then_cut(initial);
                }
}

/* Media of older builds. Each owner numbered its records from zero. */
static void put_legacy(unsigned position, const char *id, uint32_t sequence, uint64_t time)
{
    uint8_t *p = g_flash + position * HISTORY_FLASH_BACKEND_RECORD_SIZE;
    memset(p, 0, HISTORY_FLASH_BACKEND_RECORD_SIZE);
    nor_put_u32(p, sequence);
    nor_put_u32(p + NOR_TIMESTAMP, (uint32_t)time);
    p[20] = TELEMETRY_CHANNEL_VALUE_FLOAT;
    p[21] = SERVICE_QUALITY_GOOD;
    nor_put_u32(p + NOR_HASH, history_flash_backend_id_hash(id));
    p[NOR_MARKER] = 0xA5;
    p[NOR_FORMAT] = 2;
    nor_put_u32(p + NOR_CRC, maintenance_journal_codec_crc32(p, NOR_CRC));
}

typedef struct
{
    unsigned position, count, sequence;
    const char *id;
} legacy_run_t;

/* Runs are listed oldest first. The sector of the last one is newest. */
static void check_legacy(const legacy_run_t *runs, unsigned count, bool mirrored)
{
    history_flash_backend_t backend;
    history_flash_owner_t owner;
    replay_capture_t replay;
    uint64_t clock = 0;
    reset_flash();
    for (unsigned i = 0; i < count; ++i)
        for (unsigned j = 0; j < runs[i].count; ++j)
            put_legacy((runs[i].position + j) ^ (mirrored ? 128u : 0u), runs[i].id, runs[i].sequence + j, ++clock);
    history_flash_backend_init(&backend, &g_mock_storage);
    assert(history_flash_backend_slot_info(&backend, 0, &owner) == HISTORY_FLASH_BACKEND_OK);
    assert(owner.timestamp_us == clock);
    const char *id = runs[count - 1].id;
    assert(owner.hash == history_flash_backend_id_hash(id));
    assert(reboot(&backend, id, &replay) >= runs[count - 1].count);
    assert(replay.records[replay.count - 1].source_timestamp_unix_us == clock);
    /* Upgraded writes order the slot even if its next erase is cut. */
    erase_from = 2048;
    erase_to = 4096;
    backend.storage.erase_sector = cut_erase;
    unsigned appended = 0;
    do
    {
        append_series(&backend, 8, &clock);
        appended += 8;
    } while (backend.channels[0].next_page_in_sector < HISTORY_FLASH_BACKEND_PAGES_PER_SECTOR);
    assert(reboot(&backend, id, &replay) >= appended);
    assert(replay.records[replay.count - 1].source_timestamp_unix_us == clock);
    assert(replay.records[replay.count - appended].source_timestamp_unix_us == clock - appended + 1);
}

static void test_legacy_media(void)
{
    for (unsigned mirrored = 0; mirrored < 2; ++mirrored)
        for (unsigned n = 8; n < 128; n += 8)
        {
            const legacy_run_t plain[] = {{0, 128, 0, "a"}, {128, n, 128, "a"}};
            const legacy_run_t boundary[] = {{0, 128, 1024, "a"}, {128, n, 0, "b"}};
            const legacy_run_t inside[] = {{0, 128, 1024, "a"}, {128, n, 1152, "a"}, {128 + n, 8, 0, "b"}};
            const legacy_run_t after[] = {{128, 128 - n, 1024, "a"}, {256 - n, n, 0, "b"}, {0, 8, n, "b"}};
            /* The erase left a prefix or suffix, with one torn page after. */
            const legacy_run_t prefix[] = {{0, n, 128, "a"}, {128, 8, 256, "a"}, {144, 112, 264, "a"}};
            const legacy_run_t suffix[] = {{128 - n, n, 256 - n, "a"}, {128, 8, 256, "a"}, {144, 112, 264, "a"}};
            check_legacy(plain, 2, mirrored);
            check_legacy(boundary, 2, mirrored);
            check_legacy(inside, 3, mirrored);
            check_legacy(after, 3, mirrored);
            check_legacy(prefix, 3, mirrored);
            check_legacy(suffix, 3, mirrored);
        }
}

/* Randomized faults against a reference that knows which bytes were
 * programmed and when. It never looks at the driver's sequences. */
static struct
{
    uint8_t bytes[HISTORY_FLASH_BACKEND_RECORD_SIZE];
    uint64_t time;
} g_log[HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL];
static uint32_t g_random;
static unsigned g_fault_rate;

static uint32_t next_random(uint32_t limit)
{
    g_random ^= g_random << 13;
    g_random ^= g_random >> 17;
    g_random ^= g_random << 5;
    return g_random % limit;
}

static bool log_intact(unsigned i)
{
    return g_log[i].time &&
           memcmp(g_flash + i * HISTORY_FLASH_BACKEND_RECORD_SIZE, g_log[i].bytes, sizeof(g_log[i].bytes)) == 0;
}

static int newest_intact(void)
{
    int newest = -1;
    for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL; ++i)
        if (log_intact(i) && (newest < 0 || g_log[i].time > g_log[newest].time))
            newest = (int)i;
    return newest;
}

/* Fault kinds: nothing changed, contiguous cut, scattered cells, and a
 * completed operation with a lost acknowledgement. */
static bool faulty_program(void *context, uint32_t offset, const uint8_t *page)
{
    for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_PAGE_SIZE; ++i)
        assert(g_flash[offset + i] == 0xff);
    for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_RECORDS_PER_PAGE; ++i)
    {
        const uint8_t *record = page + i * HISTORY_FLASH_BACKEND_RECORD_SIZE;
        const unsigned position = offset / HISTORY_FLASH_BACKEND_RECORD_SIZE + i;
        memcpy(g_log[position].bytes, record, sizeof(g_log[position].bytes));
        g_log[position].time = nor_u64(record + NOR_TIMESTAMP);
    }
    if (next_random(100) >= g_fault_rate)
        return mock_program(context, offset, page);
    const unsigned kind = next_random(4);
    if (kind == 1)
        memcpy(g_flash + offset, page, next_random(HISTORY_FLASH_BACKEND_PAGE_SIZE + 1));
    for (unsigned i = 0; kind == 2 && i < HISTORY_FLASH_BACKEND_PAGE_SIZE; ++i)
        g_flash[offset + i] &= page[i] | (next_random(8) ? 0 : (uint8_t)next_random(256));
    if (kind == 3)
        (void)mock_program(context, offset, page);
    return false;
}

static bool faulty_erase(void *context, uint32_t offset)
{
    const int newest = newest_intact();
    assert(newest < 0 || (unsigned)newest / 128 != offset / HISTORY_FLASH_BACKEND_SECTOR_SIZE);
    if (next_random(100) >= g_fault_rate)
        return mock_erase(context, offset);
    const unsigned kind = next_random(4);
    const unsigned from = next_random(2) ? 0 : next_random(HISTORY_FLASH_BACKEND_SECTOR_SIZE);
    const unsigned rest = HISTORY_FLASH_BACKEND_SECTOR_SIZE - from;
    const unsigned size = next_random(2) ? rest : next_random(rest + 1);
    if (kind == 1)
        memset(g_flash + offset + from, 0xff, size);
    for (unsigned i = 0; kind == 2 && i < HISTORY_FLASH_BACKEND_SECTOR_SIZE; ++i)
        g_flash[offset + i] |= next_random(16) ? 0 : (uint8_t)next_random(256);
    if (kind == 3)
        (void)mock_erase(context, offset);
    return false;
}

static const history_flash_backend_storage_t g_faulty_storage = {
    .read = mock_read, .program_page = faulty_program, .erase_sector = faulty_erase};

/* Discovery agrees with the reference before and after any attempt. */
static void check_newest(history_flash_backend_t *backend)
{
    history_flash_owner_t owner;
    const int newest = newest_intact();
    const history_flash_backend_result_t result = history_flash_backend_slot_info(backend, 0, &owner);
    assert(result == (newest < 0 ? HISTORY_FLASH_BACKEND_NOT_BOUND : HISTORY_FLASH_BACKEND_OK));
    if (newest >= 0)
        assert(owner.timestamp_us == g_log[newest].time && owner.hash == nor_u32(g_log[newest].bytes + NOR_HASH));
}

static void check_replay(const replay_capture_t *replay, uint32_t hash)
{
    const int newest = newest_intact();
    unsigned expected = 0;
    uint64_t previous = 0;
    /* The dropped sector is already erased, so every survivor replays. */
    for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL; ++i)
        expected += log_intact(i) && nor_u32(g_log[i].bytes + NOR_HASH) == hash;
    assert(replay->count == expected);
    for (unsigned i = 0; i < replay->count; ++i)
    {
        assert(replay->records[i].source_timestamp_unix_us > previous);
        previous = replay->records[i].source_timestamp_unix_us;
    }
    if (newest >= 0 && nor_u32(g_log[newest].bytes + NOR_HASH) == hash)
        assert(previous == g_log[newest].time);
}

static void faulty_reboot(history_flash_backend_t *backend, const char *id)
{
    replay_capture_t replay;
    history_flash_backend_result_t result;
    do
    {
        const int newest = newest_intact();
        history_flash_backend_init(backend, &g_faulty_storage);
        check_newest(backend);
        memset(&replay, 0, sizeof(replay));
        assert(history_flash_backend_bind_channel(backend, 0, id) == HISTORY_FLASH_BACKEND_OK);
        result = history_flash_backend_restore(backend, 0, g_restore_scratch,
            HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL, capture_replay, &replay);
        assert(result == HISTORY_FLASH_BACKEND_OK || (result == HISTORY_FLASH_BACKEND_IO && !replay.count));
        assert(newest_intact() == newest);
        check_newest(backend);
    } while (result != HISTORY_FLASH_BACKEND_OK);
    check_replay(&replay, history_flash_backend_id_hash(id));
}

static void run_fault_sequence(uint32_t seed)
{
    static const char *const ids[] = {"a", "b", "c"};
    history_flash_backend_t backend;
    replay_capture_t replay;
    uint64_t clock = 0;
    reset_flash();
    memset(g_log, 0, sizeof(g_log));
    g_random = seed * 2654435761u | 1u;
    const char *id = ids[0];
    for (unsigned boot = 0; boot < 40; ++boot)
    {
        g_fault_rate = next_random(5) * 20;
        if (next_random(4) == 0)
            id = ids[next_random(3)];
        faulty_reboot(&backend, id);
        for (unsigned n = next_random(300); n > 0; --n)
        {
            const history_flash_backend_record_t r = make_record(TELEMETRY_CHANNEL_VALUE_FLOAT, ++clock, 1);
            (void)history_flash_backend_append(&backend, 0, &r);
        }
        check_newest(&backend);
    }
    /* With faults gone, a reboot always restores a usable cursor. */
    g_fault_rate = 0;
    faulty_reboot(&backend, id);
    append_series(&backend, 64, &clock);
    assert(reboot(&backend, id, &replay) >= 64);
    for (unsigned i = 0; i < 64; ++i)
        assert(replay.records[replay.count - 1 - i].source_timestamp_unix_us == clock - i);
}

static void test_random_faults(void)
{
    for (uint32_t seed = 1; seed <= 400; ++seed)
        run_fault_sequence(seed);
}

int main(void)
{
    test_empty_restore();
    test_mixed_value_types_round_trip();
    test_sector_wraparound();
    test_torn_record_is_skipped();
    test_foreign_channel_hash_mismatch_is_skipped();
    test_same_id_changed_source();
    test_interrupted_swap_recovers_newer_generation();
    test_old_format_record_is_rejected();
    test_channel_id_hash_uses_full_32_bits();
    test_foreign_swap_keeps_last_owner();
    for (unsigned initial = 128; initial <= 256; initial += 128)
    {
        check_interrupted_binding(initial, "old");
        check_interrupted_binding(initial, "new");
        check_interrupted_binding(initial, "third");
    }
    test_restore_faults();
    test_partial_erase();
    test_program_cuts();
    test_sequence_rollover();
    test_torn_then_cut();
    test_legacy_media();
    test_random_faults();
    printf("history flash backend host suite: PASS\n");
    return 0;
}
