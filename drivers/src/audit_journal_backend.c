/**
 * @file
 * @brief Implementation of the audit journal page ring declared in
 *        `drivers/audit_journal_backend.h`.
 */
#include "drivers/audit_journal_backend.h"

#include <string.h>

#if defined(PICO_ON_DEVICE)
#include "drivers/flash_operation_coordinator.h"
#include "ota_layout.h"
#endif

/** Standard reflected CRC-32 (zlib/IEEE), bitwise to avoid a 1 KiB table. */
static uint32_t audit_journal_crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t index = 0u; index < size; ++index)
    {
        crc ^= data[index];
        for (unsigned bit = 0u; bit < 8u; ++bit)
        {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static void put_le32(uint8_t *target, uint32_t value)
{
    target[0] = (uint8_t)value;
    target[1] = (uint8_t)(value >> 8);
    target[2] = (uint8_t)(value >> 16);
    target[3] = (uint8_t)(value >> 24);
}

static uint32_t get_le32(const uint8_t *source)
{
    return (uint32_t)source[0] | ((uint32_t)source[1] << 8) | ((uint32_t)source[2] << 16) |
           ((uint32_t)source[3] << 24);
}

static void put_text(uint8_t *target, size_t field_size, const char *text)
{
    size_t length = 0u;

    memset(target, 0, field_size);
    if (text == NULL)
    {
        return;
    }
    while (length + 1u < field_size && text[length] != '\0')
    {
        ++length;
    }
    memcpy(target, text, length);
}

/** A text field is valid if it holds a NUL and only zero bytes after it. */
static bool get_text(const uint8_t *source, size_t field_size, char *destination)
{
    size_t length = 0u;

    while (length < field_size && source[length] != 0u)
    {
        ++length;
    }
    if (length == field_size)
    {
        return false;
    }
    for (size_t index = length; index < field_size; ++index)
    {
        if (source[index] != 0u)
        {
            return false;
        }
    }
    if (destination != NULL)
    {
        memcpy(destination, source, field_size);
    }
    return true;
}

bool audit_journal_record_encode(const audit_journal_record_t *record, uint8_t page[AUDIT_JOURNAL_PAGE_SIZE])
{
    if (record == NULL || page == NULL || record->sequence == 0u ||
        record->sequence > AUDIT_JOURNAL_SEQUENCE_LIMIT || (record->flags & ~AUDIT_JOURNAL_FLAGS_KNOWN) != 0u)
    {
        return false;
    }
    memset(page, 0, AUDIT_JOURNAL_PAGE_SIZE);
    put_le32(page + AUDIT_JOURNAL_OFFSET_MAGIC, AUDIT_JOURNAL_MAGIC);
    put_le32(page + AUDIT_JOURNAL_OFFSET_SEQUENCE, record->sequence);
    put_le32(page + AUDIT_JOURNAL_OFFSET_BOOT_SEQUENCE, record->boot_sequence);
    put_le32(page + AUDIT_JOURNAL_OFFSET_UPTIME_MS, record->uptime_ms);
    put_le32(page + AUDIT_JOURNAL_OFFSET_EPOCH_S,
             (record->flags & AUDIT_JOURNAL_FLAG_TIME_VALID) != 0u ? record->epoch_s : 0u);
    page[AUDIT_JOURNAL_OFFSET_FLAGS] = record->flags;
    put_le32(page + AUDIT_JOURNAL_OFFSET_DROPPED_BEFORE, record->dropped_before);
    put_text(page + AUDIT_JOURNAL_OFFSET_EVENT, AUDIT_JOURNAL_EVENT_LEN, record->event);
    put_text(page + AUDIT_JOURNAL_OFFSET_ACTOR, AUDIT_JOURNAL_ACTOR_LEN, record->actor);
    put_text(page + AUDIT_JOURNAL_OFFSET_SUBJECT, AUDIT_JOURNAL_SUBJECT_LEN, record->subject);
    put_text(page + AUDIT_JOURNAL_OFFSET_DETAILS, AUDIT_JOURNAL_DETAILS_LEN, record->details);
    put_le32(page + AUDIT_JOURNAL_OFFSET_CRC32, audit_journal_crc32(page, AUDIT_JOURNAL_OFFSET_CRC32));
    return true;
}

audit_journal_page_state_t audit_journal_record_decode(const uint8_t page[AUDIT_JOURNAL_PAGE_SIZE],
                                                       audit_journal_record_t *out_record)
{
    audit_journal_record_t record;
    bool erased = true;

    if (page == NULL)
    {
        return AUDIT_JOURNAL_PAGE_INVALID;
    }
    for (size_t index = 0u; index < AUDIT_JOURNAL_PAGE_SIZE; ++index)
    {
        if (page[index] != 0xFFu)
        {
            erased = false;
            break;
        }
    }
    if (erased)
    {
        return AUDIT_JOURNAL_PAGE_ERASED;
    }
    if (get_le32(page + AUDIT_JOURNAL_OFFSET_MAGIC) != AUDIT_JOURNAL_MAGIC ||
        get_le32(page + AUDIT_JOURNAL_OFFSET_CRC32) != audit_journal_crc32(page, AUDIT_JOURNAL_OFFSET_CRC32))
    {
        return AUDIT_JOURNAL_PAGE_INVALID;
    }

    memset(&record, 0, sizeof(record));
    record.sequence = get_le32(page + AUDIT_JOURNAL_OFFSET_SEQUENCE);
    record.boot_sequence = get_le32(page + AUDIT_JOURNAL_OFFSET_BOOT_SEQUENCE);
    record.uptime_ms = get_le32(page + AUDIT_JOURNAL_OFFSET_UPTIME_MS);
    record.epoch_s = get_le32(page + AUDIT_JOURNAL_OFFSET_EPOCH_S);
    record.flags = page[AUDIT_JOURNAL_OFFSET_FLAGS];
    record.dropped_before = get_le32(page + AUDIT_JOURNAL_OFFSET_DROPPED_BEFORE);
    if (record.sequence == 0u || record.sequence > AUDIT_JOURNAL_SEQUENCE_LIMIT || record.boot_sequence == 0u ||
        record.boot_sequence > record.sequence || (record.flags & ~AUDIT_JOURNAL_FLAGS_KNOWN) != 0u ||
        page[AUDIT_JOURNAL_OFFSET_FLAGS + 1u] != 0u || page[AUDIT_JOURNAL_OFFSET_FLAGS + 2u] != 0u ||
        page[AUDIT_JOURNAL_OFFSET_FLAGS + 3u] != 0u ||
        ((record.flags & AUDIT_JOURNAL_FLAG_TIME_VALID) == 0u && record.epoch_s != 0u) ||
        !get_text(page + AUDIT_JOURNAL_OFFSET_EVENT, AUDIT_JOURNAL_EVENT_LEN, record.event) ||
        !get_text(page + AUDIT_JOURNAL_OFFSET_ACTOR, AUDIT_JOURNAL_ACTOR_LEN, record.actor) ||
        !get_text(page + AUDIT_JOURNAL_OFFSET_SUBJECT, AUDIT_JOURNAL_SUBJECT_LEN, record.subject) ||
        !get_text(page + AUDIT_JOURNAL_OFFSET_DETAILS, AUDIT_JOURNAL_DETAILS_LEN, record.details) ||
        record.event[0] == '\0')
    {
        return AUDIT_JOURNAL_PAGE_INVALID;
    }
    if (out_record != NULL)
    {
        *out_record = record;
    }
    return AUDIT_JOURNAL_PAGE_VALID;
}

void audit_journal_backend_init(audit_journal_backend_t *backend, const audit_journal_storage_t *storage)
{
    if (backend == NULL)
    {
        return;
    }
    memset(backend, 0, sizeof(*backend));
    if (storage != NULL && storage->read != NULL && storage->program_page != NULL && storage->erase_sector != NULL)
    {
        backend->storage = *storage;
        backend->initialized = true;
    }
}

static bool read_page(audit_journal_backend_t *backend, uint32_t page_index, uint8_t *destination)
{
    return backend->storage.read(backend->storage.context, page_index * AUDIT_JOURNAL_PAGE_SIZE, destination,
                                 AUDIT_JOURNAL_PAGE_SIZE);
}

/** @return true if pages [first, end of its sector) read back erased; false on read failure too. */
static bool sector_tail_erased(audit_journal_backend_t *backend, uint32_t first_page)
{
    const uint32_t end = first_page - (first_page % AUDIT_JOURNAL_PAGES_PER_SECTOR) + AUDIT_JOURNAL_PAGES_PER_SECTOR;

    for (uint32_t page_index = first_page; page_index < end; ++page_index)
    {
        if (!read_page(backend, page_index, backend->scratch) ||
            audit_journal_record_decode(backend->scratch, NULL) != AUDIT_JOURNAL_PAGE_ERASED)
        {
            return false;
        }
    }
    return true;
}

audit_journal_backend_result_t audit_journal_backend_recover(audit_journal_backend_t *backend,
                                                             audit_journal_recovery_info_t *out_info)
{
    audit_journal_recovery_info_t info;
    audit_journal_record_t record;
    uint32_t newest_page = 0u;

    if (backend == NULL || !backend->initialized)
    {
        return AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT;
    }
    backend->recovered = false;
    memset(&info, 0, sizeof(info));
    for (uint32_t page_index = 0u; page_index < AUDIT_JOURNAL_PAGE_COUNT; ++page_index)
    {
        if (!read_page(backend, page_index, backend->scratch))
        {
            return AUDIT_JOURNAL_BACKEND_IO;
        }
        switch (audit_journal_record_decode(backend->scratch, &record))
        {
        case AUDIT_JOURNAL_PAGE_ERASED:
            ++info.erased_pages;
            break;
        case AUDIT_JOURNAL_PAGE_VALID:
            ++info.valid_pages;
            if (record.sequence > info.newest_sequence)
            {
                info.newest_sequence = record.sequence;
                newest_page = page_index;
            }
            break;
        default:
            ++info.invalid_pages;
            break;
        }
    }

    if (info.valid_pages == 0u)
    {
        backend->head_page = 0u;
        backend->next_sequence = 1u;
    }
    else
    {
        backend->head_page = (newest_page + 1u) % AUDIT_JOURNAL_PAGE_COUNT;
        backend->next_sequence = info.newest_sequence + 1u;
    }
    backend->head_sector_ready = false;
    backend->recovery = info;
    backend->recovered = true;
    if (out_info != NULL)
    {
        *out_info = info;
    }
    return AUDIT_JOURNAL_BACKEND_OK;
}

/** Makes the head sector writable from the head onward. At most one erase. */
static audit_journal_backend_result_t prepare_head(audit_journal_backend_t *backend)
{
    while (!backend->head_sector_ready)
    {
        if ((backend->head_page % AUDIT_JOURNAL_PAGES_PER_SECTOR) == 0u)
        {
            if (!sector_tail_erased(backend, backend->head_page))
            {
                const uint32_t sector = backend->head_page / AUDIT_JOURNAL_PAGES_PER_SECTOR;

                (void)backend->storage.erase_sector(backend->storage.context, sector * AUDIT_JOURNAL_SECTOR_SIZE);
                if (!sector_tail_erased(backend, backend->head_page))
                {
                    return AUDIT_JOURNAL_BACKEND_IO;
                }
            }
            backend->head_sector_ready = true;
        }
        else if (sector_tail_erased(backend, backend->head_page))
        {
            backend->head_sector_ready = true;
        }
        else
        {
            /* Torn or foreign pages after the newest record: never write into
             * them; continue at the next sector, which holds the oldest data. */
            backend->head_page = (backend->head_page - (backend->head_page % AUDIT_JOURNAL_PAGES_PER_SECTOR) +
                                  AUDIT_JOURNAL_PAGES_PER_SECTOR) %
                                 AUDIT_JOURNAL_PAGE_COUNT;
        }
    }
    return AUDIT_JOURNAL_BACKEND_OK;
}

static void advance_head(audit_journal_backend_t *backend)
{
    backend->head_page = (backend->head_page + 1u) % AUDIT_JOURNAL_PAGE_COUNT;
    if ((backend->head_page % AUDIT_JOURNAL_PAGES_PER_SECTOR) == 0u)
    {
        backend->head_sector_ready = false;
    }
}

audit_journal_backend_result_t audit_journal_backend_append(audit_journal_backend_t *backend,
                                                            audit_journal_record_t *record)
{
    audit_journal_record_t candidate;
    audit_journal_backend_result_t result;
    bool exact;

    if (backend == NULL || record == NULL || !backend->initialized)
    {
        return AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT;
    }
    if (!backend->recovered)
    {
        return AUDIT_JOURNAL_BACKEND_NOT_RECOVERED;
    }
    if (backend->next_sequence == 0u || backend->next_sequence > AUDIT_JOURNAL_SEQUENCE_LIMIT)
    {
        return AUDIT_JOURNAL_BACKEND_EXHAUSTED;
    }
    result = prepare_head(backend);
    if (result != AUDIT_JOURNAL_BACKEND_OK)
    {
        return result;
    }

    candidate = *record;
    candidate.sequence = backend->next_sequence;
    if (candidate.boot_sequence == 0u)
    {
        candidate.boot_sequence = candidate.sequence;
    }
    if (!audit_journal_record_encode(&candidate, backend->encoded))
    {
        return AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT;
    }

    (void)backend->storage.program_page(backend->storage.context, backend->head_page * AUDIT_JOURNAL_PAGE_SIZE,
                                        backend->encoded);
    exact = read_page(backend, backend->head_page, backend->scratch) &&
            memcmp(backend->scratch, backend->encoded, AUDIT_JOURNAL_PAGE_SIZE) == 0;

    /* The sequence is consumed either way so that a page which later reads
     * back differently can never duplicate a sequence (design §3). */
    ++backend->next_sequence;
    advance_head(backend);
    if (!exact)
    {
        return AUDIT_JOURNAL_BACKEND_PROGRAM_FAILED;
    }
    *record = candidate;
    return AUDIT_JOURNAL_BACKEND_OK;
}

uint32_t audit_journal_backend_next_sequence(const audit_journal_backend_t *backend)
{
    return (backend != NULL && backend->recovered) ? backend->next_sequence : 0u;
}

const char *audit_journal_backend_result_to_string(audit_journal_backend_result_t result)
{
    switch (result)
    {
    case AUDIT_JOURNAL_BACKEND_OK: return "OK";
    case AUDIT_JOURNAL_BACKEND_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case AUDIT_JOURNAL_BACKEND_NOT_RECOVERED: return "NOT_RECOVERED";
    case AUDIT_JOURNAL_BACKEND_IO: return "IO";
    case AUDIT_JOURNAL_BACKEND_PROGRAM_FAILED: return "PROGRAM_FAILED";
    case AUDIT_JOURNAL_BACKEND_EXHAUSTED: return "EXHAUSTED";
    default: return "UNKNOWN";
    }
}

#if defined(PICO_ON_DEVICE)
_Static_assert((uint32_t)AUDIT_JOURNAL_REGION_SIZE == (uint32_t)(OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES),
               "audit journal must fill exactly trust slot 1 (v0.6.1 D1)");
_Static_assert((uint32_t)AUDIT_JOURNAL_SECTOR_SIZE == (uint32_t)(OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES),
               "audit journal sector must equal the Flash erase size");

static bool flash_read(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    (void)context;
    if (destination == NULL || offset > AUDIT_JOURNAL_REGION_SIZE || size > AUDIT_JOURNAL_REGION_SIZE - offset)
    {
        return false;
    }
    memcpy(destination, (const void *)(uintptr_t)(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_ORIGIN + offset), size);
    return true;
}

static bool flash_program(void *context, uint32_t offset, const uint8_t page[AUDIT_JOURNAL_PAGE_SIZE])
{
    (void)context;
    if (offset > AUDIT_JOURNAL_REGION_SIZE - AUDIT_JOURNAL_PAGE_SIZE || (offset % AUDIT_JOURNAL_PAGE_SIZE) != 0u)
    {
        return false;
    }
    return flash_operation_program_page(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES + offset, page) ==
           FLASH_OPERATION_OK;
}

static bool flash_erase(void *context, uint32_t offset)
{
    (void)context;
    if (offset > AUDIT_JOURNAL_REGION_SIZE - AUDIT_JOURNAL_SECTOR_SIZE || (offset % AUDIT_JOURNAL_SECTOR_SIZE) != 0u)
    {
        return false;
    }
    return flash_operation_erase_sector(OTA_LAYOUT_SECURITY_TRUST_SLOT_1_OFFSET_BYTES + offset) == FLASH_OPERATION_OK;
}

void audit_journal_backend_init_flash(audit_journal_backend_t *backend)
{
    const audit_journal_storage_t storage = {
        .context = NULL, .read = flash_read, .program_page = flash_program, .erase_sector = flash_erase
    };
    audit_journal_backend_init(backend, &storage);
}
#else
void audit_journal_backend_init_flash(audit_journal_backend_t *backend)
{
    audit_journal_backend_init(backend, NULL);
}
#endif
