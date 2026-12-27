/*
 * Host harness for drivers/src/audit_journal_backend.c and
 * services/src/audit_journal_service.c (v0.6.1 step 5).
 *
 * The Flash fake has NOR semantics: program can only clear bits, erase sets a
 * 4 KiB sector to 0xFF. A power cut is injected at a chosen program/erase
 * operation: that operation is left torn and control returns to the test via
 * longjmp, which then "reboots" (re-initializes and recovers).
 *
 * Usage: audit_journal_test run | audit_journal_test dump OUT.bin
 */
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drivers/audit_journal_backend.h"
#include "services/audit_journal_service.h"

#define CHECK(cond)                                                                    \
    do                                                                                 \
    {                                                                                  \
        if (!(cond))                                                                   \
        {                                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);  \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

typedef enum
{
    TORN_FIRST_HALF = 0, /* program stops half way; erase clears half a sector */
    TORN_ALL_BUT_CRC,    /* program writes everything except the CRC word */
} torn_model_t;

static uint8_t g_flash[AUDIT_JOURNAL_REGION_SIZE];
static long g_ops;
static long g_cut_at = -1;
static torn_model_t g_torn_model;
static jmp_buf g_cut;
static bool g_fail_reads;
static bool g_fail_erase_effect;
static int g_corrupt_programs;
static long g_corrupt_from_program;
static long g_programs;
static long g_erases;

/* ---- stubs for the service ---- */
static uint64_t g_now_us = 1000000u;
static bool g_time_valid;
static bool g_unconfirmed;
uint64_t audit_journal_host_now_us(void) { return g_now_us; }
bool time_service_get_utc_time_us(uint64_t *out)
{
    if (!g_time_valid || out == NULL) return false;
    *out = 1765500000ull * 1000000ull + g_now_us;
    return true;
}
bool ota_boot_window_is_unconfirmed(void) { return g_unconfirmed; }

/* ---- Flash fake ---- */
static bool fake_read(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    (void)context;
    if (g_fail_reads || offset > sizeof(g_flash) || size > sizeof(g_flash) - offset) return false;
    memcpy(destination, g_flash + offset, size);
    return true;
}

static bool cut_now(void)
{
    ++g_ops;
    return g_cut_at >= 0 && g_ops == g_cut_at;
}

static bool fake_program(void *context, uint32_t offset, const uint8_t page[AUDIT_JOURNAL_PAGE_SIZE])
{
    size_t limit = AUDIT_JOURNAL_PAGE_SIZE;
    (void)context;
    CHECK(offset % AUDIT_JOURNAL_PAGE_SIZE == 0u && offset < sizeof(g_flash));
    ++g_programs;
    if (cut_now())
    {
        limit = g_torn_model == TORN_FIRST_HALF ? AUDIT_JOURNAL_PAGE_SIZE / 2u : AUDIT_JOURNAL_OFFSET_CRC32;
        for (size_t i = 0u; i < limit; ++i) g_flash[offset + i] &= page[i];
        longjmp(g_cut, 1);
    }
    for (size_t i = 0u; i < limit; ++i) g_flash[offset + i] &= page[i];
    if (g_corrupt_programs > 0 &&
        (g_corrupt_from_program == 0 || g_programs >= g_corrupt_from_program))
    {
        --g_corrupt_programs;
        g_flash[offset + AUDIT_JOURNAL_OFFSET_EVENT] &= 0x0Fu; /* silent bit failure: event[0] */
        return true;
    }
    return true;
}

static bool fake_erase(void *context, uint32_t offset)
{
    (void)context;
    CHECK(offset % AUDIT_JOURNAL_SECTOR_SIZE == 0u && offset < sizeof(g_flash));
    ++g_erases;
    if (cut_now())
    {
        memset(g_flash + offset, 0xFF, AUDIT_JOURNAL_SECTOR_SIZE / 2u);
        longjmp(g_cut, 1);
    }
    if (g_fail_erase_effect) return false;
    memset(g_flash + offset, 0xFF, AUDIT_JOURNAL_SECTOR_SIZE);
    return true;
}

static const audit_journal_storage_t g_storage = {
    .context = NULL, .read = fake_read, .program_page = fake_program, .erase_sector = fake_erase
};

static void reset_flash(uint8_t fill)
{
    memset(g_flash, fill, sizeof(g_flash));
    g_ops = 0;
    g_cut_at = -1;
    g_fail_reads = false;
    g_fail_erase_effect = false;
    g_corrupt_programs = 0;
    g_corrupt_from_program = 0;
    g_programs = 0;
    g_erases = 0;
}

static audit_journal_record_t make_record(const char *event, uint8_t flags)
{
    audit_journal_record_t record;
    memset(&record, 0, sizeof(record));
    snprintf(record.event, sizeof(record.event), "%s", event);
    snprintf(record.actor, sizeof(record.actor), "admin");
    snprintf(record.subject, sizeof(record.subject), "session");
    record.flags = flags;
    return record;
}

/* Sequences of all VALID pages; returns count. */
static size_t valid_sequences(uint32_t *out, size_t capacity)
{
    size_t count = 0u;
    audit_journal_record_t record;
    for (uint32_t page = 0u; page < AUDIT_JOURNAL_PAGE_COUNT; ++page)
    {
        if (audit_journal_record_decode(g_flash + page * AUDIT_JOURNAL_PAGE_SIZE, &record) == AUDIT_JOURNAL_PAGE_VALID)
        {
            CHECK(count < capacity);
            out[count++] = record.sequence;
        }
    }
    return count;
}

static bool contains(const uint32_t *values, size_t count, uint32_t value)
{
    for (size_t i = 0u; i < count; ++i)
        if (values[i] == value) return true;
    return false;
}

/* ================================================================ codec == */

static void test_codec(void)
{
    uint8_t page[AUDIT_JOURNAL_PAGE_SIZE];
    uint8_t mutated[AUDIT_JOURNAL_PAGE_SIZE];
    audit_journal_record_t record = make_record("login", AUDIT_JOURNAL_FLAG_SUCCESS | AUDIT_JOURNAL_FLAG_TIME_VALID);
    audit_journal_record_t decoded;
    char long_text[300];

    record.sequence = 7u;
    record.boot_sequence = 5u;
    record.uptime_ms = 1234u;
    record.epoch_s = 1765500000u;
    record.dropped_before = 3u;
    memset(long_text, 'x', sizeof(long_text) - 1u);
    long_text[sizeof(long_text) - 1u] = '\0';
    memcpy(record.details, long_text, sizeof(record.details) - 1u);
    record.details[sizeof(record.details) - 1u] = '\0';
    CHECK(audit_journal_record_encode(&record, page));
    CHECK(audit_journal_record_decode(page, &decoded) == AUDIT_JOURNAL_PAGE_VALID);
    CHECK(decoded.sequence == 7u && decoded.boot_sequence == 5u && decoded.uptime_ms == 1234u);
    CHECK(decoded.epoch_s == 1765500000u && decoded.dropped_before == 3u && decoded.flags == record.flags);
    CHECK(strcmp(decoded.event, "login") == 0 && strcmp(decoded.actor, "admin") == 0);
    CHECK(strlen(decoded.details) == AUDIT_JOURNAL_DETAILS_LEN - 1u);

    memset(mutated, 0xFF, sizeof(mutated));
    CHECK(audit_journal_record_decode(mutated, NULL) == AUDIT_JOURNAL_PAGE_ERASED);
    /* Every single-byte change is rejected (CRC or structure). */
    for (size_t offset = 0u; offset < AUDIT_JOURNAL_PAGE_SIZE; ++offset)
    {
        memcpy(mutated, page, sizeof(mutated));
        mutated[offset] ^= 0x01u;
        CHECK(audit_journal_record_decode(mutated, NULL) == AUDIT_JOURNAL_PAGE_INVALID);
    }
    /* Encode rejects what decode would reject. */
    record.sequence = 0u;
    CHECK(!audit_journal_record_encode(&record, page));
    record.sequence = AUDIT_JOURNAL_SEQUENCE_LIMIT + 1u;
    CHECK(!audit_journal_record_encode(&record, page));
    record.sequence = 9u;
    record.flags = 0x80u;
    CHECK(!audit_journal_record_encode(&record, page));
    /* Time not valid: epoch is stored as 0. */
    record.flags = 0u;
    record.epoch_s = 99u;
    CHECK(audit_journal_record_encode(&record, page));
    CHECK(audit_journal_record_decode(page, &decoded) == AUDIT_JOURNAL_PAGE_VALID && decoded.epoch_s == 0u);
    CHECK(audit_journal_backend_result_to_string(AUDIT_JOURNAL_BACKEND_EXHAUSTED)[0] == 'E');
}

/* ============================================================== backend == */

static void test_backend_basics(void)
{
    audit_journal_backend_t backend;
    audit_journal_recovery_info_t info;
    audit_journal_record_t record = make_record("e", 0u);
    uint32_t sequences[AUDIT_JOURNAL_PAGE_COUNT];
    size_t count;

    audit_journal_backend_init(&backend, NULL);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT);
    CHECK(audit_journal_backend_append(NULL, &record) == AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT);

    reset_flash(0xFF);
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_NOT_RECOVERED);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    CHECK(info.valid_pages == 0u && info.erased_pages == AUDIT_JOURNAL_PAGE_COUNT && info.newest_sequence == 0u);
    CHECK(audit_journal_backend_next_sequence(&backend) == 1u);
    CHECK(g_programs == 0 && g_erases == 0); /* recovery never writes */

    /* Fill three laps; retention never drops below the guaranteed minimum. */
    for (uint32_t n = 1u; n <= 3u * AUDIT_JOURNAL_PAGE_COUNT; ++n)
    {
        record = make_record("e", 0u);
        CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
        CHECK(record.sequence == n && record.boot_sequence == n);
        count = valid_sequences(sequences, AUDIT_JOURNAL_PAGE_COUNT);
        CHECK(count >= (n < AUDIT_JOURNAL_MIN_RETAINED_RECORDS ? n : AUDIT_JOURNAL_MIN_RETAINED_RECORDS));
        for (uint32_t back = 0u; back < count; ++back) CHECK(contains(sequences, count, n - back));
    }
    /* Erase wear: one erase per sector entered (fresh sectors are already
     * erased and are not erased again). */
    CHECK(g_erases == (long)(2u * AUDIT_JOURNAL_SECTOR_COUNT));

    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    CHECK(info.newest_sequence == 3u * AUDIT_JOURNAL_PAGE_COUNT && info.invalid_pages == 0u);
    record = make_record("after-reboot", 0u);
    record.boot_sequence = 700u;
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
    CHECK(record.sequence == 3u * AUDIT_JOURNAL_PAGE_COUNT + 1u && record.boot_sequence == 700u);

    /* Read failure during recovery is reported, never guessed. */
    g_fail_reads = true;
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_IO);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_NOT_RECOVERED);
    g_fail_reads = false;
}

static void test_backend_foreign_and_torn(void)
{
    audit_journal_backend_t backend;
    audit_journal_recovery_info_t info;
    audit_journal_record_t record;
    uint32_t sequences[AUDIT_JOURNAL_PAGE_COUNT];

    /* Foreign content everywhere: nothing decodes, first write erases sector 0 only. */
    reset_flash(0x5A);
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    CHECK(info.valid_pages == 0u && info.invalid_pages == AUDIT_JOURNAL_PAGE_COUNT);
    record = make_record("first", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK && record.sequence == 1u);
    CHECK(g_erases == 1);
    CHECK(valid_sequences(sequences, AUDIT_JOURNAL_PAGE_COUNT) == 1u);

    /* Garbage after the newest record in its sector: the head skips to the
     * next sector instead of writing into it. */
    reset_flash(0xFF);
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    for (int n = 0; n < 3; ++n)
    {
        record = make_record("e", 0u);
        CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
    }
    g_flash[5u * AUDIT_JOURNAL_PAGE_SIZE + 10u] = 0x00u; /* page 5: torn */
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    CHECK(info.valid_pages == 3u && info.invalid_pages == 1u && info.newest_sequence == 3u);
    record = make_record("e", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK && record.sequence == 4u);
    CHECK(audit_journal_record_decode(g_flash + AUDIT_JOURNAL_SECTOR_SIZE, NULL) == AUDIT_JOURNAL_PAGE_VALID);
    CHECK(audit_journal_record_decode(g_flash + 3u * AUDIT_JOURNAL_PAGE_SIZE, NULL) == AUDIT_JOURNAL_PAGE_ERASED);

    /* Silent program corruption: read-back catches it, sequence is consumed,
     * the next page is used, and the bad page never decodes. */
    g_corrupt_programs = 1;
    record = make_record("e", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_PROGRAM_FAILED);
    record = make_record("e", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK && record.sequence == 6u);

    /* An erase that does not take effect is IO, and nothing is written. */
    reset_flash(0x00);
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    g_fail_erase_effect = true;
    record = make_record("e", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_IO);
    CHECK(g_programs == 0);

    /* Sequence exhaustion fails closed. */
    reset_flash(0xFF);
    record = make_record("e", 0u);
    record.sequence = AUDIT_JOURNAL_SEQUENCE_LIMIT;
    record.boot_sequence = 1u;
    CHECK(audit_journal_record_encode(&record, g_flash));
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    record = make_record("e", 0u);
    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_EXHAUSTED);
    CHECK(g_programs == 0);
}

/*
 * Power-cut sweep: from a prefilled ring (the head about to wrap), append
 * records and cut power at every program/erase operation, for both torn
 * models. After each cut: recovery succeeds; every record committed before
 * the cut within the retention window is VALID; nothing uncommitted is VALID;
 * the next sequence is above everything present; appending continues.
 */
static void test_power_cut_sweep(void)
{
    enum { PREFILL = 250, APPENDS = 40 };
    static uint8_t snapshot[AUDIT_JOURNAL_REGION_SIZE];
    audit_journal_backend_t backend;
    audit_journal_recovery_info_t info;
    audit_journal_record_t record;
    uint32_t sequences[AUDIT_JOURNAL_PAGE_COUNT];
    long total_ops;
    volatile unsigned cuts = 0u;

    reset_flash(0xFF);
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    for (int n = 0; n < PREFILL; ++n)
    {
        record = make_record("prefill", 0u);
        CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
    }
    memcpy(snapshot, g_flash, sizeof(snapshot));

    /* Count the operations of an uninterrupted run. */
    g_ops = 0;
    audit_journal_backend_init(&backend, &g_storage);
    CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
    for (int n = 0; n < APPENDS; ++n)
    {
        record = make_record("sweep", 0u);
        CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
    }
    total_ops = g_ops;
    CHECK(total_ops > APPENDS); /* the run crosses at least one sector erase */

    for (int model = TORN_FIRST_HALF; model <= TORN_ALL_BUT_CRC; ++model)
    {
        for (long cut = 1; cut <= total_ops; ++cut)
        {
            volatile uint32_t last_committed = PREFILL;
            size_t count;

            memcpy(g_flash, snapshot, sizeof(g_flash));
            g_ops = 0;
            g_cut_at = cut;
            g_torn_model = (torn_model_t)model;
            audit_journal_backend_init(&backend, &g_storage);
            CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
            if (setjmp(g_cut) == 0)
            {
                for (int n = 0; n < APPENDS; ++n)
                {
                    record = make_record("sweep", 0u);
                    CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
                    last_committed = record.sequence;
                }
                CHECK(!"power cut was not reached");
            }
            /* reboot */
            g_cut_at = -1;
            audit_journal_backend_init(&backend, &g_storage);
            CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
            count = valid_sequences(sequences, AUDIT_JOURNAL_PAGE_COUNT);
            for (uint32_t back = 0u; back < AUDIT_JOURNAL_MIN_RETAINED_RECORDS; ++back)
            {
                CHECK(contains(sequences, count, last_committed - back));
            }
            for (size_t i = 0u; i < count; ++i)
            {
                CHECK(sequences[i] <= last_committed); /* the torn record never decodes */
            }
            CHECK(info.newest_sequence == last_committed);
            for (int n = 0; n < 20; ++n)
            {
                record = make_record("after-cut", 0u);
                CHECK(audit_journal_backend_append(&backend, &record) == AUDIT_JOURNAL_BACKEND_OK);
                CHECK(record.sequence == last_committed + 1u + (uint32_t)n);
            }
            audit_journal_backend_init(&backend, &g_storage);
            CHECK(audit_journal_backend_recover(&backend, &info) == AUDIT_JOURNAL_BACKEND_OK);
            CHECK(info.newest_sequence == last_committed + 20u);
            ++cuts;
        }
    }
    printf("  power-cut sweep: %u cut points (%ld operations x 2 torn models)\n", (unsigned)cuts, total_ops);
}

/* ============================================================== service == */

static void service_boot(void)
{
    audit_journal_service_reset();
    g_now_us = 1000000u;
}

static uint32_t persisted_count_with(const char *event, uint32_t *out_dropped_sum)
{
    uint32_t matches = 0u;
    uint32_t dropped = 0u;
    audit_journal_record_t record;
    for (uint32_t page = 0u; page < AUDIT_JOURNAL_PAGE_COUNT; ++page)
    {
        if (audit_journal_record_decode(g_flash + page * AUDIT_JOURNAL_PAGE_SIZE, &record) == AUDIT_JOURNAL_PAGE_VALID)
        {
            dropped += record.dropped_before;
            if (event == NULL || strcmp(record.event, event) == 0) ++matches;
        }
    }
    if (out_dropped_sum != NULL) *out_dropped_sum = dropped;
    return matches;
}

static bool find_record(const char *event, audit_journal_record_t *out)
{
    for (uint32_t page = 0u; page < AUDIT_JOURNAL_PAGE_COUNT; ++page)
    {
        if (audit_journal_record_decode(g_flash + page * AUDIT_JOURNAL_PAGE_SIZE, out) == AUDIT_JOURNAL_PAGE_VALID &&
            strcmp(out->event, event) == 0)
            return true;
    }
    return false;
}

static void test_service_boot_and_queue(void)
{
    audit_journal_stats_t stats;
    audit_journal_record_t record;
    uint32_t dropped = 0u;

    reset_flash(0xFF);
    service_boot();
    /* Events before the writer exists are queued; overflow drops the newest. */
    for (int n = 0; n < (int)AUDIT_JOURNAL_QUEUE_CAPACITY + 3; ++n)
    {
        char details[16];
        snprintf(details, sizeof(details), "n=%d", n);
        audit_journal_service_submit("early", "system", "x", true, details);
    }
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_STARTING && stats.queued == AUDIT_JOURNAL_QUEUE_CAPACITY);
    CHECK(stats.dropped_overflow == 3u && stats.dropped_pending == 3u);
    audit_journal_service_process(); /* not attached: nothing happens */
    CHECK(g_programs == 0);

    /* Unconfirmed OTA boot: recovery is a read, but nothing is written (D7). */
    audit_journal_service_attach(&g_storage);
    g_unconfirmed = true;
    audit_journal_service_process();
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_DEFERRED && g_programs == 0 && g_erases == 0);
    CHECK(stats.queued == AUDIT_JOURNAL_QUEUE_CAPACITY);
    audit_journal_service_submit("while-unconfirmed", "system", "x", true, NULL);
    audit_journal_service_get_stats(&stats);
    CHECK(stats.dropped_overflow == 4u);

    g_unconfirmed = false;
    g_time_valid = true;
    audit_journal_service_process();
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_ACTIVE && stats.queued == 0u && stats.dropped_pending == 0u);
    CHECK(stats.persisted == 1u + AUDIT_JOURNAL_QUEUE_CAPACITY);
    CHECK(find_record("boot", &record));
    CHECK(record.sequence == 1u && record.boot_sequence == 1u && record.dropped_before == 4u);
    CHECK((record.flags & AUDIT_JOURNAL_FLAG_TIME_VALID) != 0u && record.epoch_s != 0u);
    CHECK(persisted_count_with("early", &dropped) == AUDIT_JOURNAL_QUEUE_CAPACITY && dropped == 4u);
    CHECK(find_record("early", &record) && record.boot_sequence == 1u);
    /* The first eight survived in order: n=0..7 (the newest were dropped). */
    CHECK(strcmp(record.details, "n=0") == 0);
    CHECK(persisted_count_with("journal-reset", NULL) == 0u);

    /* Second boot: a new boot record, sequences continue, journal kept (D10). */
    service_boot();
    g_time_valid = false;
    audit_journal_service_attach(&g_storage);
    audit_journal_service_submit("factory-reset", "admin", "device", true, "factory reset scheduled");
    audit_journal_service_process();
    audit_journal_service_get_stats(&stats);
    CHECK(stats.boot_sequence == 2u + AUDIT_JOURNAL_QUEUE_CAPACITY);
    CHECK(persisted_count_with("boot", NULL) == 2u && persisted_count_with("early", NULL) == AUDIT_JOURNAL_QUEUE_CAPACITY);
    CHECK(find_record("factory-reset", &record) && record.boot_sequence == stats.boot_sequence);
    CHECK((record.flags & AUDIT_JOURNAL_FLAG_TIME_VALID) == 0u && record.epoch_s == 0u);
}

static void test_service_rate_and_reserve(void)
{
    audit_journal_stats_t stats;
    audit_journal_record_t record;
    uint32_t failures;

    reset_flash(0xFF);
    service_boot();
    audit_journal_service_attach(&g_storage);
    audit_journal_service_process(); /* boot record (exempt from the bucket) */

    /* A login flood: failures stop when only the reserve is left. */
    for (int n = 0; n < 100; ++n)
    {
        audit_journal_service_submit("login", AUDIT_JOURNAL_REDACTED_ACTOR, "session", false, "invalid-credentials");
        audit_journal_service_process();
    }
    failures = persisted_count_with("login", NULL);
    CHECK(failures == AUDIT_JOURNAL_RATE_BURST - AUDIT_JOURNAL_RATE_RESERVE);
    CHECK(find_record("login", &record) && (record.flags & AUDIT_JOURNAL_FLAG_ACTOR_REDACTED) != 0u);
    CHECK(strcmp(record.actor, "<unknown-user>") == 0 && (record.flags & AUDIT_JOURNAL_FLAG_SUCCESS) == 0u);
    audit_journal_service_get_stats(&stats);
    CHECK(stats.dropped_rate == 100u - failures && stats.dropped_pending == 100u - failures);

    /* The reserve still admits a real change, and carries the drop count. */
    audit_journal_service_submit("password-change", "admin", "admin", true, "password updated");
    audit_journal_service_process();
    CHECK(find_record("password-change", &record) && record.dropped_before == 100u - failures);
    for (uint32_t n = 1u; n < AUDIT_JOURNAL_RATE_RESERVE + 4u; ++n)
    {
        audit_journal_service_submit("user-add", "admin", "u", true, NULL);
        audit_journal_service_process();
    }
    CHECK(persisted_count_with("user-add", NULL) == AUDIT_JOURNAL_RATE_RESERVE - 1u);

    /* Refill: one token per AUDIT_JOURNAL_TOKEN_MS; failures need reserve+1. */
    g_now_us += (uint64_t)AUDIT_JOURNAL_TOKEN_MS * 1000u * (AUDIT_JOURNAL_RATE_RESERVE + 1u);
    audit_journal_service_submit("login", "admin", "session", false, "invalid-credentials");
    audit_journal_service_process();
    CHECK(persisted_count_with("login", NULL) == failures + 1u);
    g_now_us += 1000000000ull * 1000u; /* long idle: capped at the burst */
    for (int n = 0; n < 50; ++n)
    {
        audit_journal_service_submit("user-add", "admin", "u", true, NULL);
        audit_journal_service_process();
    }
    CHECK(persisted_count_with("user-add", NULL) == AUDIT_JOURNAL_RATE_RESERVE - 1u + AUDIT_JOURNAL_RATE_BURST);
}

static void test_service_failures(void)
{
    audit_journal_stats_t stats;
    audit_journal_record_t record;
    char long_details[200];

    /* Recovery IO error: the journal is disabled and every event is counted. */
    reset_flash(0xFF);
    service_boot();
    audit_journal_service_submit("a", NULL, NULL, true, NULL);
    audit_journal_service_attach(&g_storage);
    g_fail_reads = true;
    audit_journal_service_process();
    g_fail_reads = false;
    audit_journal_service_submit("b", NULL, NULL, true, NULL);
    audit_journal_service_process();
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_FAILED && stats.queued == 0u && stats.dropped_pending == 2u);
    CHECK(stats.last_backend_result == AUDIT_JOURNAL_BACKEND_IO && g_programs == 0);

    /* A silently failed program is retried on the next page. */
    reset_flash(0xFF);
    service_boot();
    audit_journal_service_attach(&g_storage);
    audit_journal_service_process();
    g_corrupt_programs = 1;
    memset(long_details, 'd', sizeof(long_details) - 1u);
    long_details[sizeof(long_details) - 1u] = '\0';
    audit_journal_service_submit("retried", NULL, NULL, true, long_details);
    audit_journal_service_process();
    CHECK(find_record("retried", &record) && record.sequence == 3u && record.dropped_before == 0u);
    CHECK(strcmp(record.actor, "system") == 0 && strcmp(record.subject, "-") == 0);
    CHECK(strlen(record.details) == AUDIT_JOURNAL_DETAILS_LEN - 1u);

    /* Persistent program failure: dropped and counted, then carried forward. */
    g_corrupt_programs = 1 + (int)AUDIT_JOURNAL_WRITE_RETRIES;
    audit_journal_service_submit("lost", NULL, NULL, true, NULL);
    audit_journal_service_process();
    CHECK(!find_record("lost", &record));
    audit_journal_service_get_stats(&stats);
    CHECK(stats.dropped_write == 1u && stats.dropped_pending == 1u && stats.state == AUDIT_JOURNAL_STATE_ACTIVE);
    audit_journal_service_submit("next", NULL, NULL, true, NULL);
    audit_journal_service_process();
    CHECK(find_record("next", &record) && record.dropped_before == 1u);

    /* Foreign region: boot, then a journal-reset record naming the pages. */
    reset_flash(0x00);
    service_boot();
    audit_journal_service_attach(&g_storage);
    audit_journal_service_process();
    CHECK(find_record("boot", &record) && record.sequence == 1u);
    CHECK(find_record("journal-reset", &record) && record.sequence == 2u && record.boot_sequence == 1u);
    CHECK(strstr(record.details, "pages=256") != NULL);

    /* A recovery marker failure is retried without writing a second boot
     * record. The failed attempts consume their page sequences as designed. */
    reset_flash(0x00);
    service_boot();
    audit_journal_service_attach(&g_storage);
    g_corrupt_from_program = 2;
    g_corrupt_programs = 1 + (int)AUDIT_JOURNAL_WRITE_RETRIES;
    audit_journal_service_process();
    CHECK(persisted_count_with("boot", NULL) == 1u);
    CHECK(persisted_count_with("journal-reset", NULL) == 0u);
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_ACTIVE);
    g_corrupt_from_program = 0;
    audit_journal_service_process();
    CHECK(persisted_count_with("boot", NULL) == 1u);
    CHECK(find_record("journal-reset", &record) && record.boot_sequence == 1u);

    /* Exhausted sequence: fail closed, nothing written. */
    reset_flash(0xFF);
    record = make_record("old", 0u);
    record.sequence = AUDIT_JOURNAL_SEQUENCE_LIMIT;
    record.boot_sequence = 1u;
    CHECK(audit_journal_record_encode(&record, g_flash));
    service_boot();
    audit_journal_service_attach(&g_storage);
    audit_journal_service_submit("x", NULL, NULL, true, NULL);
    audit_journal_service_process();
    audit_journal_service_get_stats(&stats);
    CHECK(stats.state == AUDIT_JOURNAL_STATE_FAILED && stats.last_backend_result == AUDIT_JOURNAL_BACKEND_EXHAUSTED);
    CHECK(g_programs == 0 && stats.queued == 0u && stats.dropped_pending == 1u);
}

/* A scripted region for the Python decoder cross-check. */
static void write_dump(const char *path)
{
    audit_journal_record_t record;
    FILE *out;

    reset_flash(0xFF);
    service_boot();
    g_time_valid = true;
    audit_journal_service_attach(&g_storage);
    audit_journal_service_process();
    for (int n = 0; n < 300; ++n)
    {
        g_now_us += (uint64_t)AUDIT_JOURNAL_TOKEN_MS * 1000u;
        if (n % 7 == 0)
            audit_journal_service_submit("login", AUDIT_JOURNAL_REDACTED_ACTOR, "session", false, "invalid-credentials");
        else
            audit_journal_service_submit("config-save", "admin", "device-configuration", true, "configuration saved");
        audit_journal_service_process();
    }
    for (int n = 0; n < 40; ++n) /* a flood without refill: drops */
    {
        audit_journal_service_submit("maintenance-call", "operator", "Device.Maintenance.Reboot", false, "rejected=0x801f0000");
        audit_journal_service_process();
    }
    g_now_us += (uint64_t)AUDIT_JOURNAL_TOKEN_MS * 1000u * 4u;
    audit_journal_service_submit("password-change", "admin", "admin", true, "password updated");
    audit_journal_service_process();
    g_flash[17u * AUDIT_JOURNAL_PAGE_SIZE + 33u] ^= 0x40u; /* one torn page */

    for (uint32_t page = 0u; page < AUDIT_JOURNAL_PAGE_COUNT; ++page)
    {
        if (audit_journal_record_decode(g_flash + page * AUDIT_JOURNAL_PAGE_SIZE, &record) == AUDIT_JOURNAL_PAGE_VALID)
        {
            printf("R %lu %lu %u %lu %s|%s|%s|%s\n", (unsigned long)record.sequence,
                   (unsigned long)record.boot_sequence, (unsigned)record.flags, (unsigned long)record.dropped_before,
                   record.event, record.actor, record.subject, record.details);
        }
    }
    out = fopen(path, "wb");
    CHECK(out != NULL);
    CHECK(fwrite(g_flash, 1u, sizeof(g_flash), out) == sizeof(g_flash));
    fclose(out);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "dump") == 0)
    {
        write_dump(argv[2]);
        return 0;
    }
    if (argc != 2 || strcmp(argv[1], "run") != 0)
    {
        return 2;
    }
    test_codec();
    test_backend_basics();
    test_backend_foreign_and_torn();
    test_power_cut_sweep();
    test_service_boot_and_queue();
    test_service_rate_and_reserve();
    test_service_failures();
    printf("audit journal C harness: PASS\n");
    return 0;
}
