/**
 * @file
 * @brief v0.6.1 persistent security audit journal: physical Flash format and
 *        append-only page ring (docs/releases/v0.6.1-audit-journal-design.md).
 *
 * This is a physical driver contract, not a service state machine: queueing,
 * rate limiting, drop accounting and OTA gating live in
 * services/audit_journal_service.c.
 *
 * Region: OTA_LAYOUT_SECURITY_TRUST_SLOT_1 (D1), 16 sectors x 16 pages. One
 * record occupies one 256-byte page, programmed exactly once (D2). A page is
 * ERASED (all 0xFF), VALID (magic and CRC-32 match) or INVALID (anything
 * else: torn program, interrupted erase, foreign content). INVALID pages are
 * never decoded.
 *
 * Ring (D3): the head is the page after the VALID record with the highest
 * sequence. A sector is verified erased (and erased if not) before the head
 * writes its first page; the head never erases the sector holding the newest
 * record, so a power cut at any step leaves every record committed before
 * it VALID. Retention is at least AUDIT_JOURNAL_MIN_RETAINED_RECORDS.
 *
 * Success of a program is decided only by reading the page back and
 * comparing it byte for byte; the program callback's return value is not
 * trusted on its own.
 */
#ifndef DRIVERS_AUDIT_JOURNAL_BACKEND_H
#define DRIVERS_AUDIT_JOURNAL_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIT_JOURNAL_PAGE_SIZE 256u
#define AUDIT_JOURNAL_SECTOR_SIZE 4096u
#define AUDIT_JOURNAL_SECTOR_COUNT 16u
#define AUDIT_JOURNAL_PAGES_PER_SECTOR (AUDIT_JOURNAL_SECTOR_SIZE / AUDIT_JOURNAL_PAGE_SIZE)
#define AUDIT_JOURNAL_PAGE_COUNT (AUDIT_JOURNAL_SECTOR_COUNT * AUDIT_JOURNAL_PAGES_PER_SECTOR)
#define AUDIT_JOURNAL_REGION_SIZE (AUDIT_JOURNAL_SECTOR_COUNT * AUDIT_JOURNAL_SECTOR_SIZE)
#define AUDIT_JOURNAL_MIN_RETAINED_RECORDS ((AUDIT_JOURNAL_SECTOR_COUNT - 1u) * AUDIT_JOURNAL_PAGES_PER_SECTOR)

#define AUDIT_JOURNAL_MAGIC 0x31445541u /* "AUD1", little endian */
/** Highest sequence ever written; appending past it fails closed (EXHAUSTED). */
#define AUDIT_JOURNAL_SEQUENCE_LIMIT 0xFFFFFFFEu

#define AUDIT_JOURNAL_EVENT_LEN 32u
#define AUDIT_JOURNAL_ACTOR_LEN 32u
#define AUDIT_JOURNAL_SUBJECT_LEN 64u
#define AUDIT_JOURNAL_DETAILS_LEN 96u

#define AUDIT_JOURNAL_FLAG_SUCCESS 0x01u
#define AUDIT_JOURNAL_FLAG_TIME_VALID 0x02u
#define AUDIT_JOURNAL_FLAG_ACTOR_REDACTED 0x04u
#define AUDIT_JOURNAL_FLAGS_KNOWN 0x07u

/* Byte offsets of the frozen page layout (design section 3). */
#define AUDIT_JOURNAL_OFFSET_MAGIC 0u
#define AUDIT_JOURNAL_OFFSET_SEQUENCE 4u
#define AUDIT_JOURNAL_OFFSET_BOOT_SEQUENCE 8u
#define AUDIT_JOURNAL_OFFSET_UPTIME_MS 12u
#define AUDIT_JOURNAL_OFFSET_EPOCH_S 16u
#define AUDIT_JOURNAL_OFFSET_FLAGS 20u
#define AUDIT_JOURNAL_OFFSET_DROPPED_BEFORE 24u
#define AUDIT_JOURNAL_OFFSET_EVENT 28u
#define AUDIT_JOURNAL_OFFSET_ACTOR 60u
#define AUDIT_JOURNAL_OFFSET_SUBJECT 92u
#define AUDIT_JOURNAL_OFFSET_DETAILS 156u
#define AUDIT_JOURNAL_OFFSET_CRC32 252u

/** @brief Decoded record. Strings are always NUL-terminated (truncated on encode). */
typedef struct
{
    uint32_t sequence;
    uint32_t boot_sequence;
    uint32_t uptime_ms;
    uint32_t epoch_s;
    uint32_t dropped_before;
    uint8_t flags;
    char event[AUDIT_JOURNAL_EVENT_LEN];
    char actor[AUDIT_JOURNAL_ACTOR_LEN];
    char subject[AUDIT_JOURNAL_SUBJECT_LEN];
    char details[AUDIT_JOURNAL_DETAILS_LEN];
} audit_journal_record_t;

typedef enum
{
    AUDIT_JOURNAL_PAGE_ERASED = 0,
    AUDIT_JOURNAL_PAGE_VALID,
    AUDIT_JOURNAL_PAGE_INVALID,
} audit_journal_page_state_t;

typedef enum
{
    AUDIT_JOURNAL_BACKEND_OK = 0,
    AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT, /**< NULL argument or uninitialized storage. */
    AUDIT_JOURNAL_BACKEND_NOT_RECOVERED,    /**< append before a successful recover(). */
    AUDIT_JOURNAL_BACKEND_IO,               /**< read or erase failed, or an erase did not read back erased. */
    AUDIT_JOURNAL_BACKEND_PROGRAM_FAILED,   /**< page did not read back exactly; head moved past it, sequence not used. */
    AUDIT_JOURNAL_BACKEND_EXHAUSTED,        /**< sequence would exceed AUDIT_JOURNAL_SEQUENCE_LIMIT. */
} audit_journal_backend_result_t;

typedef bool (*audit_journal_read_fn)(void *context, uint32_t offset, uint8_t *destination, size_t size);
typedef bool (*audit_journal_program_fn)(void *context, uint32_t offset, const uint8_t page[AUDIT_JOURNAL_PAGE_SIZE]);
typedef bool (*audit_journal_erase_fn)(void *context, uint32_t offset);

/** @brief Injected storage: offsets are relative to the region start. */
typedef struct
{
    void *context;
    audit_journal_read_fn read;
    audit_journal_program_fn program_page;
    audit_journal_erase_fn erase_sector;
} audit_journal_storage_t;

/** @brief Counts from the last recover(). */
typedef struct
{
    uint32_t valid_pages;
    uint32_t invalid_pages;
    uint32_t erased_pages;
    uint32_t newest_sequence; /**< 0 when no VALID page exists. */
} audit_journal_recovery_info_t;

/**
 * @brief One instance per region. Owned by a single task (the audit writer);
 *        not internally synchronized.
 */
typedef struct
{
    audit_journal_storage_t storage;
    bool initialized;
    bool recovered;
    /** True when pages head..end of the head sector are known erased. */
    bool head_sector_ready;
    uint32_t head_page;
    uint32_t next_sequence;
    audit_journal_recovery_info_t recovery;
    uint8_t scratch[AUDIT_JOURNAL_PAGE_SIZE];
    uint8_t encoded[AUDIT_JOURNAL_PAGE_SIZE];
} audit_journal_backend_t;

/** @brief Binds @p storage (copied); NULL leaves the backend unusable. */
void audit_journal_backend_init(audit_journal_backend_t *backend, const audit_journal_storage_t *storage);
/** @brief Binds trust slot 1 through flash_operation_coordinator (device builds only). */
void audit_journal_backend_init_flash(audit_journal_backend_t *backend);

/**
 * @brief Scans every page, selects the head and the next sequence.
 * Performs no write. IO when a page cannot be read.
 */
audit_journal_backend_result_t audit_journal_backend_recover(audit_journal_backend_t *backend,
                                                             audit_journal_recovery_info_t *out_info);

/**
 * @brief Appends one record at the head. Assigns @p record->sequence (and
 * @p record->boot_sequence when it is 0, i.e. for a boot record) on OK only.
 * May erase the sector ahead of the head; at most one erase per call.
 */
audit_journal_backend_result_t audit_journal_backend_append(audit_journal_backend_t *backend,
                                                            audit_journal_record_t *record);

/** @brief Sequence the next successful append will use (0 if not recovered). */
uint32_t audit_journal_backend_next_sequence(const audit_journal_backend_t *backend);

/** @brief Encodes @p record into @p page (strings truncated, padding zeroed). */
bool audit_journal_record_encode(const audit_journal_record_t *record, uint8_t page[AUDIT_JOURNAL_PAGE_SIZE]);
/** @brief Classifies @p page; fills @p out_record (optional) only for VALID. */
audit_journal_page_state_t audit_journal_record_decode(const uint8_t page[AUDIT_JOURNAL_PAGE_SIZE],
                                                       audit_journal_record_t *out_record);

/** @return Stable text for @p result. */
const char *audit_journal_backend_result_to_string(audit_journal_backend_result_t result);

#endif
