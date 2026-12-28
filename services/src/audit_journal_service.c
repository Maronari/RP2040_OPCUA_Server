/**
 * @file
 * @brief Implementation of the persistent security audit journal service
 *        declared in `services/audit_journal_service.h`.
 *
 * Ownership: the queue and drop counters are shared between producers (any
 * task) and the writer, guarded by a critical section that only copies
 * bounded fields. The backend, the rate bucket and the boot state belong to
 * the writer task alone.
 */
#include "services/audit_journal_service.h"

#include <stdio.h>
#include <string.h>

#include "services/ota_boot_window.h"
#include "services/supervision_service.h"
#include "services/time_service.h"

#if defined(PICO_ON_DEVICE)
#include "services/diag_service.h"
#include "drivers/diag_journal.h"
#include <FreeRTOS.h>
#include <task.h>

#include "pico/platform/sections.h"
#include "pico/time.h"

#define AUDIT_QUEUE_SECTION __scratch_x("audit_queue")
#define AUDIT_LOCK() taskENTER_CRITICAL()
#define AUDIT_UNLOCK() taskEXIT_CRITICAL()

static TaskHandle_t g_writer_task = NULL;

static uint64_t audit_now_us(void)
{
    return time_us_64();
}
#else
/* Host builds: the test harness supplies the monotonic clock. */
uint64_t audit_journal_host_now_us(void);
#define AUDIT_QUEUE_SECTION
#define AUDIT_LOCK() ((void)0)
#define AUDIT_UNLOCK() ((void)0)

static uint64_t audit_now_us(void)
{
    return audit_journal_host_now_us();
}
#endif

/* ---- shared with producers (AUDIT_LOCK) ---- */
/* The single-core application shares scratch X SRAM with the OTA buffers. */
static audit_journal_record_t AUDIT_QUEUE_SECTION g_queue[AUDIT_JOURNAL_QUEUE_CAPACITY];
static uint32_t g_queue_head;
static uint32_t g_queue_count;
static uint32_t g_dropped_pending;
static audit_journal_stats_t g_stats;

/* ---- writer task only ---- */
static audit_journal_backend_t g_backend;
static bool g_attached;
static bool g_recovered;
static bool g_boot_written;
static bool g_journal_reset_pending;
static uint32_t g_boot_sequence;
static uint64_t g_bucket_ms = (uint64_t)AUDIT_JOURNAL_RATE_BURST * AUDIT_JOURNAL_TOKEN_MS;
static uint64_t g_bucket_updated_ms;
static bool g_bucket_started;

static void saturating_add(uint32_t *counter, uint32_t amount)
{
    *counter = (*counter > UINT32_MAX - amount) ? UINT32_MAX : *counter + amount;
}

static void copy_text(char *destination, size_t size, const char *source)
{
    size_t length = 0u;

    if (source != NULL)
    {
        while (length + 1u < size && source[length] != '\0')
        {
            ++length;
        }
        memcpy(destination, source, length);
    }
    destination[length] = '\0';
}

/** Fills time and the fixed fields; used for queued and internal records. */
static void fill_record(audit_journal_record_t *record,
                        const char *event,
                        const char *actor,
                        const char *subject,
                        bool success,
                        const char *details)
{
    uint64_t utc_us = 0u;

    memset(record, 0, sizeof(*record));
    record->uptime_ms = (uint32_t)(audit_now_us() / 1000u);
    if (time_service_get_utc_time_us(&utc_us))
    {
        record->epoch_s = (uint32_t)(utc_us / 1000000u);
        record->flags |= AUDIT_JOURNAL_FLAG_TIME_VALID;
    }
    if (success)
    {
        record->flags |= AUDIT_JOURNAL_FLAG_SUCCESS;
    }
    if (actor != NULL && strcmp(actor, AUDIT_JOURNAL_REDACTED_ACTOR) == 0)
    {
        record->flags |= AUDIT_JOURNAL_FLAG_ACTOR_REDACTED;
    }
    copy_text(record->event, sizeof(record->event), (event != NULL && event[0] != '\0') ? event : "unknown");
    copy_text(record->actor, sizeof(record->actor), (actor != NULL && actor[0] != '\0') ? actor : "system");
    copy_text(record->subject, sizeof(record->subject), (subject != NULL && subject[0] != '\0') ? subject : "-");
    copy_text(record->details, sizeof(record->details), details);
}

void audit_journal_service_submit(const char *event,
                                  const char *actor,
                                  const char *subject,
                                  bool success,
                                  const char *details)
{
    audit_journal_record_t record;
#if defined(PICO_ON_DEVICE)
    TaskHandle_t writer;
#endif

    /* Time and text are prepared outside the critical section. */
    fill_record(&record, event, actor, subject, success, details);

    AUDIT_LOCK();
    if (g_queue_count == AUDIT_JOURNAL_QUEUE_CAPACITY)
    {
        /* D5: drop the newest; earlier evidence stays queued. */
        saturating_add(&g_dropped_pending, 1u);
        saturating_add(&g_stats.dropped_overflow, 1u);
    }
    else
    {
        g_queue[(g_queue_head + g_queue_count) % AUDIT_JOURNAL_QUEUE_CAPACITY] = record;
        ++g_queue_count;
    }
#if defined(PICO_ON_DEVICE)
    writer = g_writer_task;
#endif
    AUDIT_UNLOCK();

#if defined(PICO_ON_DEVICE)
    if (writer != NULL && writer != xTaskGetCurrentTaskHandle())
    {
        xTaskNotifyGive(writer);
    }
#endif
}

static bool queue_pop(audit_journal_record_t *out_record)
{
    bool popped = false;

    AUDIT_LOCK();
    if (g_queue_count > 0u)
    {
        *out_record = g_queue[g_queue_head];
        g_queue_head = (g_queue_head + 1u) % AUDIT_JOURNAL_QUEUE_CAPACITY;
        --g_queue_count;
        popped = true;
    }
    AUDIT_UNLOCK();
    return popped;
}

static uint32_t take_dropped(void)
{
    uint32_t dropped;

    AUDIT_LOCK();
    dropped = g_dropped_pending;
    g_dropped_pending = 0u;
    AUDIT_UNLOCK();
    return dropped;
}

/** Counts @p amount dropped events into dropped_pending and @p reason_counter. */
static void count_dropped(uint32_t amount, uint32_t *reason_counter)
{
    AUDIT_LOCK();
    saturating_add(&g_dropped_pending, amount);
    if (reason_counter != NULL)
    {
        saturating_add(reason_counter, amount);
    }
    AUDIT_UNLOCK();
}

static void set_state(audit_journal_state_t state)
{
    AUDIT_LOCK();
    g_stats.state = state;
    AUDIT_UNLOCK();
}

static bool rate_admit(bool failure_event)
{
    const uint64_t now_ms = audit_now_us() / 1000u;
    const uint64_t capacity = (uint64_t)AUDIT_JOURNAL_RATE_BURST * AUDIT_JOURNAL_TOKEN_MS;
    const uint64_t needed = failure_event ? (uint64_t)(AUDIT_JOURNAL_RATE_RESERVE + 1u) * AUDIT_JOURNAL_TOKEN_MS
                                          : (uint64_t)AUDIT_JOURNAL_TOKEN_MS;

    if (!g_bucket_started)
    {
        g_bucket_started = true;
        g_bucket_updated_ms = now_ms;
    }
    if (now_ms > g_bucket_updated_ms)
    {
        g_bucket_ms += now_ms - g_bucket_updated_ms;
        if (g_bucket_ms > capacity)
        {
            g_bucket_ms = capacity;
        }
        g_bucket_updated_ms = now_ms;
    }
    if (g_bucket_ms < needed)
    {
        return false;
    }
    g_bucket_ms -= AUDIT_JOURNAL_TOKEN_MS;
    return true;
}

static void fail(audit_journal_backend_result_t result, const char *what)
{
    AUDIT_LOCK();
    g_stats.state = AUDIT_JOURNAL_STATE_FAILED;
    g_stats.last_backend_result = result;
    AUDIT_UNLOCK();
    printf("[AUDIT]\tpersistent journal disabled: %s (%s)\n", what, audit_journal_backend_result_to_string(result));
    fflush(stdout);
}

/**
 * Appends @p record with the pending drop count. On failure the taken count
 * goes back into dropped_pending, plus the record itself when it is a queued
 * event (@p counts_as_event; internal boot records are retried instead).
 * EXHAUSTED disables the journal.
 */
static bool persist(audit_journal_record_t *record, bool counts_as_event)
{
    audit_journal_backend_result_t result = AUDIT_JOURNAL_BACKEND_OK;
    const uint32_t dropped = take_dropped();

    record->boot_sequence = g_boot_sequence;
    record->dropped_before = dropped;
    for (uint32_t attempt = 0u; attempt <= AUDIT_JOURNAL_WRITE_RETRIES; ++attempt)
    {
        result = audit_journal_backend_append(&g_backend, record);
        if (result != AUDIT_JOURNAL_BACKEND_PROGRAM_FAILED)
        {
            break;
        }
    }

    AUDIT_LOCK();
    g_stats.last_backend_result = result;
    if (result == AUDIT_JOURNAL_BACKEND_OK)
    {
        saturating_add(&g_stats.persisted, 1u);
    }
    else
    {
        saturating_add(&g_dropped_pending, dropped);
        if (counts_as_event)
        {
            saturating_add(&g_dropped_pending, 1u);
            saturating_add(&g_stats.dropped_write, 1u);
        }
    }
    AUDIT_UNLOCK();

    if (result == AUDIT_JOURNAL_BACKEND_EXHAUSTED)
    {
        fail(result, "sequence exhausted");
    }
    return result == AUDIT_JOURNAL_BACKEND_OK;
}

static void drain_as_dropped(void)
{
    audit_journal_record_t record;

    while (queue_pop(&record))
    {
        count_dropped(1u, &g_stats.dropped_write);
    }
}

static bool write_boot_record(void)
{
    audit_journal_record_t record;
    char details[AUDIT_JOURNAL_DETAILS_LEN];

    (void)snprintf(details, sizeof(details), "valid=%lu invalid=%lu newest=%lu",
                   (unsigned long)g_stats.recovery.valid_pages, (unsigned long)g_stats.recovery.invalid_pages,
                   (unsigned long)g_stats.recovery.newest_sequence);
    fill_record(&record, "boot", "system", "audit-journal", true, details);
    g_boot_sequence = 0u; /* the backend assigns boot_sequence = sequence */
    if (!persist(&record, false))
    {
        return false;
    }
    g_boot_sequence = record.sequence;
    AUDIT_LOCK();
    g_stats.boot_sequence = g_boot_sequence;
    AUDIT_UNLOCK();

    return true;
}

/** Writes the recovery marker after the boot record. Retried independently. */
static bool write_journal_reset_record(void)
{
    audit_journal_record_t record;
    char details[AUDIT_JOURNAL_DETAILS_LEN];

    (void)snprintf(details, sizeof(details), "foreign or torn pages=%lu",
                   (unsigned long)g_stats.recovery.invalid_pages);
    fill_record(&record, "journal-reset", "system", "audit-journal", true, details);
    return persist(&record, false);
}

void audit_journal_service_attach(const audit_journal_storage_t *storage)
{
    if (storage != NULL)
    {
        audit_journal_backend_init(&g_backend, storage);
    }
    else
    {
        audit_journal_backend_init_flash(&g_backend);
    }
    g_attached = true;
    g_recovered = false;
    g_boot_written = false;
    g_journal_reset_pending = false;
}

void audit_journal_service_process(void)
{
    audit_journal_record_t record;
    audit_journal_state_t state;

    AUDIT_LOCK();
    state = g_stats.state;
    AUDIT_UNLOCK();
    if (state == AUDIT_JOURNAL_STATE_FAILED)
    {
        drain_as_dropped();
        return;
    }
    if (!g_attached)
    {
        return;
    }
    if (!g_recovered)
    {
        audit_journal_recovery_info_t info;
        const audit_journal_backend_result_t result = audit_journal_backend_recover(&g_backend, &info);

        if (result != AUDIT_JOURNAL_BACKEND_OK)
        {
            fail(result, "recovery failed");
            drain_as_dropped();
            return;
        }
        AUDIT_LOCK();
        g_stats.recovery = info;
        AUDIT_UNLOCK();
        g_recovered = true;
    }
    if (ota_boot_window_is_unconfirmed())
    {
        set_state(AUDIT_JOURNAL_STATE_DEFERRED);
        return;
    }
    set_state(AUDIT_JOURNAL_STATE_ACTIVE);

    if (!g_boot_written)
    {
        if (!write_boot_record())
        {
            AUDIT_LOCK();
            state = g_stats.state;
            AUDIT_UNLOCK();
            if (state == AUDIT_JOURNAL_STATE_FAILED)
            {
                drain_as_dropped();
            }
            return; /* retried on the next call */
        }
        g_boot_written = true;
        g_journal_reset_pending = g_stats.recovery.valid_pages == 0u &&
                                  g_stats.recovery.invalid_pages > 0u;
    }
    if (g_journal_reset_pending)
    {
        if (!write_journal_reset_record())
        {
            AUDIT_LOCK();
            state = g_stats.state;
            AUDIT_UNLOCK();
            if (state == AUDIT_JOURNAL_STATE_FAILED)
            {
                drain_as_dropped();
            }
            return;
        }
        g_journal_reset_pending = false;
    }

    for (uint32_t budget = 0u; budget < AUDIT_JOURNAL_QUEUE_CAPACITY && queue_pop(&record); ++budget)
    {
        if (!rate_admit((record.flags & AUDIT_JOURNAL_FLAG_SUCCESS) == 0u))
        {
            count_dropped(1u, &g_stats.dropped_rate);
            continue;
        }
        if (!persist(&record, true))
        {
            AUDIT_LOCK();
            state = g_stats.state;
            AUDIT_UNLOCK();
            if (state == AUDIT_JOURNAL_STATE_FAILED)
            {
                drain_as_dropped();
                return;
            }
        }
    }
}

void audit_journal_service_get_stats(audit_journal_stats_t *out_stats)
{
    if (out_stats == NULL)
    {
        return;
    }
    AUDIT_LOCK();
    *out_stats = g_stats;
    out_stats->queued = g_queue_count;
    out_stats->dropped_pending = g_dropped_pending;
    AUDIT_UNLOCK();
}

void audit_journal_service_reset(void)
{
    AUDIT_LOCK();
    memset(g_queue, 0, sizeof(g_queue));
    g_queue_head = 0u;
    g_queue_count = 0u;
    g_dropped_pending = 0u;
    memset(&g_stats, 0, sizeof(g_stats));
    AUDIT_UNLOCK();
    memset(&g_backend, 0, sizeof(g_backend));
    g_attached = false;
    g_recovered = false;
    g_boot_written = false;
    g_journal_reset_pending = false;
    g_boot_sequence = 0u;
    g_bucket_ms = (uint64_t)AUDIT_JOURNAL_RATE_BURST * AUDIT_JOURNAL_TOKEN_MS;
    g_bucket_updated_ms = 0u;
    g_bucket_started = false;
}

#if defined(PICO_ON_DEVICE)
void audit_journal_service_task(void *argument)
{
    (void)argument;
    AUDIT_LOCK();
    g_writer_task = xTaskGetCurrentTaskHandle();
    AUDIT_UNLOCK();
    audit_journal_service_attach(NULL);
    for (;;)
    {
        /* Only this task uses the staging page, never across calls. */
        _Static_assert(sizeof(g_backend.scratch) >= DIAG_PAGE_BYTES, "diagnostic staging");
        if (!diag_service_flush_boot(g_backend.scratch))
            puts("[DIAG] Boot journal unavailable");
        audit_journal_service_process();
        AUDIT_LOCK();
        const bool degraded = g_stats.state != AUDIT_JOURNAL_STATE_ACTIVE;
        AUDIT_UNLOCK();
        (void)supervision_report(SUPERVISION_STORAGE, degraded);
        /* Woken by submit; the timeout re-checks OTA confirmation and lets
         * the rate bucket refill without a producer. */
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000u));
    }
}
#else
void audit_journal_service_task(void *argument)
{
    (void)argument;
}
#endif
