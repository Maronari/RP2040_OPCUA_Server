/**
 * @file
 * @brief v0.6.1 persistent security audit journal service
 *        (docs/releases/v0.6.1-audit-journal-design.md, decisions D1–D10).
 *
 * Producer side: audit_journal_service_submit() is called by
 * security_service_audit_log() from any task. It copies the event into a
 * fixed SRAM queue under a short critical section and wakes the writer. It
 * never touches Flash, never allocates and never waits. When the queue is
 * full the NEW event is dropped and counted (D5).
 *
 * Writer side: audit_journal_service_process() runs only in AuditTask
 * (audit_journal_service_task()). It recovers the Flash ring once, writes one
 * "boot" record per boot (plus "journal-reset" when the region held only
 * foreign/torn content), then persists queued events subject to the rate
 * bucket (D4). While the OTA boot is unconfirmed it does not touch Flash and
 * events stay queued (D7). Every event that is not persisted is counted, and
 * the count is stored in the next persisted record's dropped_before.
 *
 * Nothing here erases the journal: factory and configuration resets keep it
 * (D10). Reading is done offline from a region dump (D9,
 * static/tools/dump_audit_journal.py).
 */
#ifndef SERVICES_AUDIT_JOURNAL_SERVICE_H
#define SERVICES_AUDIT_JOURNAL_SERVICE_H

#include <stdbool.h>
#include <stdint.h>

#include "drivers/audit_journal_backend.h"

#define AUDIT_JOURNAL_QUEUE_CAPACITY 8u
/** Sustained persistence rate (D4): one token per 60 s. */
#define AUDIT_JOURNAL_RATE_PER_HOUR 60u
#define AUDIT_JOURNAL_RATE_BURST 32u
/** Tokens a failure event may never consume (kept for non-failure events). */
#define AUDIT_JOURNAL_RATE_RESERVE 8u
#define AUDIT_JOURNAL_TOKEN_MS (3600000u / AUDIT_JOURNAL_RATE_PER_HOUR)
/** Extra attempts after a PROGRAM_FAILED page before the event is dropped. */
#define AUDIT_JOURNAL_WRITE_RETRIES 1u
/** Actor recorded for a login attempt with an unknown username (D8). */
#define AUDIT_JOURNAL_REDACTED_ACTOR "<unknown-user>"

typedef enum
{
    AUDIT_JOURNAL_STATE_STARTING = 0, /**< Writer not attached or ring not yet recovered. */
    AUDIT_JOURNAL_STATE_DEFERRED,     /**< OTA boot unconfirmed: events queued, no Flash I/O (D7). */
    AUDIT_JOURNAL_STATE_ACTIVE,
    AUDIT_JOURNAL_STATE_FAILED,       /**< Recovery failed or sequence exhausted: every event is counted as dropped. */
} audit_journal_state_t;

typedef struct
{
    audit_journal_state_t state;
    uint32_t queued;
    /** Dropped since the last persisted record (goes into its dropped_before). */
    uint32_t dropped_pending;
    uint32_t persisted;
    uint32_t dropped_overflow;
    uint32_t dropped_rate;
    uint32_t dropped_write;
    uint32_t boot_sequence;
    audit_journal_backend_result_t last_backend_result;
    audit_journal_recovery_info_t recovery;
} audit_journal_stats_t;

/** @brief Queues one event; any task; never blocks. NULL strings are stored empty. */
void audit_journal_service_submit(const char *event,
                                  const char *actor,
                                  const char *subject,
                                  bool success,
                                  const char *details);

/**
 * @brief Binds the writer to @p storage (NULL: trust slot 1 through the
 * Flash coordinator). Writer task only; keeps queued events.
 */
void audit_journal_service_attach(const audit_journal_storage_t *storage);

/**
 * @brief Writer step: recover once, boot record, then drain the queue.
 * Writer task only. Bounded: at most AUDIT_JOURNAL_QUEUE_CAPACITY + 2
 * records and (AUDIT_JOURNAL_WRITE_RETRIES + 1) program attempts each.
 */
void audit_journal_service_process(void);

/** @brief Consistent snapshot of the counters; any task. */
void audit_journal_service_get_stats(audit_journal_stats_t *out_stats);

/** @brief AuditTask entry (device builds). Never returns. */
void audit_journal_service_task(void *argument);

/** @brief Host tests only: clears every queue, counter and binding. Never called by firmware. */
void audit_journal_service_reset(void);

#endif
