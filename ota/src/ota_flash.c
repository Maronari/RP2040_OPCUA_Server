/**
 * @file
 * @brief Implements the OTA state record I/O and Bank B staging writer
 *        declared in `ota/ota_flash.h`.
 *
 * Responsibilities:
 * - Erase-then-program the single OTA state Flash sector on every state
 *   write.
 * - Buffer arbitrary-sized caller writes into full Flash program pages and
 *   flush them into Bank B (`ota_flash_writer_*` family).
 * - Bounds-check every offset/size against Bank B's configured capacity
 *   before touching Flash.
 *
 * Ownership:
 * The caller supplies the bounded page scratch for the boot copy primitive;
 * this module retains no image-sized staging memory.
 *
 * Concurrency:
 * No internal locking. All Flash access is funneled through
 * `ota_flash_backend_erase()`/`ota_flash_backend_program()`
 * (`ota_flash_backend.h`); on the application side that backend is
 * serialized by `drivers/flash_operation_coordinator`, but callers of this
 * module (e.g. `firmware_update_service.c`) must still ensure only one OTA
 * write session is active at a time, since `ota_flash_writer_t` state is not
 * protected here.
 */

#include "ota/ota_flash.h"

#include <string.h>

#include "ota_flash_backend.h"
#include "ota_layout.h"
#include "pico/stdlib.h"

static uint8_t __scratch_x("ota_boot_state")
    g_ota_boot_state_record_buffer[OTA_BOOT_STATE_V2_RECORD_BYTES];
static uint8_t __scratch_x("ota_boot_state")
    g_ota_boot_state_commit_buffer[OTA_BOOT_STATE_V2_COMMIT_BYTES];

_Static_assert(OTA_FLASH_WRITER_PAGE_BUFFER_SIZE == OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES,
               "OTA writer page buffer must match flash program size");
_Static_assert(OTA_BOOT_STATE_V2_SECTOR_BYTES == OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES,
               "v2 boot state must occupy one Flash sector");
_Static_assert(OTA_BOOT_STATE_V2_RECORD_BYTES % OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES == 0u,
               "v2 boot state record must use whole program pages");
_Static_assert(OTA_BOOT_STATE_V2_COMMIT_BYTES == OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES,
               "v2 boot state commit must be exactly one program page");

/**
 * @brief Computes the Bank B byte offset of the page currently buffered in
 *        @p writer.
 *
 * `bytes_written` includes the bytes still sitting in `page_buffer`
 * (`buffered_bytes`), so subtracting them back out yields the offset where
 * that buffered page actually starts once flushed.
 *
 * @param writer Writer whose current page offset is computed. Must not be
 *        NULL (caller-guaranteed; not checked here).
 * @return Byte offset within Bank B of the start of the buffered page.
 */
static uint32_t ota_flash_slot_c_offset_for_writer(const ota_flash_writer_t *writer)
{
    return (uint32_t)(writer->bytes_written - writer->buffered_bytes);
}

/**
 * @brief Checks whether a `[offset, offset + size)` byte range lies
 *        entirely within Bank B's configured capacity.
 *
 * Written to avoid overflow: computed as
 * `offset <= BANK_B_SIZE - size` rather than `offset + size <= BANK_B_SIZE`,
 * so it cannot wrap around for very large @p offset/@p size.
 *
 * @param offset Candidate start offset within Bank B.
 * @param size Candidate range length in bytes.
 * @return true if the whole range fits within Bank B; false otherwise
 *         (including when @p size alone exceeds Bank B's capacity).
 */
static bool ota_flash_range_is_within_slot_c_payload(uint32_t offset, size_t size)
{
    return offset <= OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES &&
           size <= OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES &&
           offset <= (OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES - (uint32_t)size);
}

static bool ota_flash_range_is_within_bank_b(uint32_t offset, size_t size)
{
    return offset <= OTA_LAYOUT_BANK_B_SIZE_BYTES &&
           size <= OTA_LAYOUT_BANK_B_SIZE_BYTES &&
           offset <= OTA_LAYOUT_BANK_B_SIZE_BYTES - (uint32_t)size;
}

/**
 * @brief Returns a read-only XIP-mapped pointer into Bank B at @p offset.
 *
 * @param offset Byte offset within Bank B (not validated here — callers
 *        must bounds-check first, e.g. via `ota_flash_range_is_within_bank_b()`).
 * @return Pointer into memory-mapped Flash (XIP address space); dereferencing
 *         it performs a direct Flash read, not a RAM access.
 */
static const uint8_t *ota_flash_bank_b_pointer(uint32_t offset)
{
    return (const uint8_t *)(OTA_LAYOUT_BANK_B_ORIGIN + offset);
}

static bool ota_flash_is_permitted_copy_pair(uint32_t source_offset, uint32_t destination_offset)
{
    const bool source_a = source_offset >= OTA_LAYOUT_BANK_A_OFFSET_BYTES &&
                          source_offset < OTA_LAYOUT_BANK_A_OFFSET_BYTES + OTA_LAYOUT_BANK_A_SIZE_BYTES;
    const bool source_b = source_offset >= OTA_LAYOUT_BANK_B_OFFSET_BYTES &&
                          source_offset < OTA_LAYOUT_BANK_B_OFFSET_BYTES + OTA_LAYOUT_BANK_B_SIZE_BYTES;
    const bool source_c = source_offset >= OTA_LAYOUT_BANK_C_OFFSET_BYTES &&
                          source_offset < OTA_LAYOUT_BANK_C_OFFSET_BYTES + OTA_LAYOUT_BANK_C_SIZE_BYTES;
    const bool destination_a = destination_offset >= OTA_LAYOUT_BANK_A_OFFSET_BYTES &&
                               destination_offset < OTA_LAYOUT_BANK_A_OFFSET_BYTES + OTA_LAYOUT_BANK_A_SIZE_BYTES;
    const bool destination_b = destination_offset >= OTA_LAYOUT_BANK_B_OFFSET_BYTES &&
                               destination_offset < OTA_LAYOUT_BANK_B_OFFSET_BYTES + OTA_LAYOUT_BANK_B_SIZE_BYTES;

    return (source_a && destination_b &&
            source_offset - OTA_LAYOUT_BANK_A_OFFSET_BYTES ==
                destination_offset - OTA_LAYOUT_BANK_B_OFFSET_BYTES) ||
           (source_b && destination_a &&
            source_offset - OTA_LAYOUT_BANK_B_OFFSET_BYTES ==
                destination_offset - OTA_LAYOUT_BANK_A_OFFSET_BYTES) ||
           (source_c && destination_a &&
            source_offset - OTA_LAYOUT_BANK_C_OFFSET_BYTES ==
                destination_offset - OTA_LAYOUT_BANK_A_OFFSET_BYTES);
}

/**
 * @brief Flushes the writer's currently buffered page to Bank B.
 *
 * For a non-final page the buffer must be exactly one full Flash program
 * page (`OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES`); for the final page a short
 * buffer is padded with `0xFF` up to a full page before programming, since
 * Flash can only be programmed in whole pages. A zero-length buffer is a
 * no-op success (nothing to flush). On any failure path the caller
 * (`ota_flash_writer_write()`/`ota_flash_writer_finish()`) is responsible
 * for marking the writer inactive; this function only reports the status.
 *
 * @param writer Writer whose buffered page should be flushed. Must be
 *        non-NULL and active.
 * @param final_page true if this is the last page of the image (allows a
 *        short, padded final page); false requires a full page.
 * @return `OTA_FLASH_STATUS_OK` on success (including the no-op empty-buffer
 *         case); `OTA_FLASH_STATUS_WRITER_STATE_ERROR` if @p writer is
 *         NULL/inactive, or if a non-final page is short;
 *         `OTA_FLASH_STATUS_OUT_OF_RANGE` if the resulting page falls
 *         outside Bank B; otherwise propagates `ota_flash_backend_program()`
 *         failures.
 */
static ota_flash_status_t ota_flash_flush_writer_page(ota_flash_writer_t *writer, bool final_page)
{
    uint32_t page_offset;
    size_t page_size;

    if (writer == NULL || !writer->active)
    {
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }

    page_offset = ota_flash_slot_c_offset_for_writer(writer);
    page_size = writer->buffered_bytes;

    if (page_size == 0u)
    {
        return OTA_FLASH_STATUS_OK;
    }

    if (!final_page && page_size != OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES)
    {
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }

    if (final_page && page_size < OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES)
    {
        memset(&writer->page_buffer[page_size],
               0xFF,
               OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES - page_size);
        page_size = OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES;
    }

    if (!ota_flash_range_is_within_slot_c_payload(page_offset, page_size))
    {
        return OTA_FLASH_STATUS_OUT_OF_RANGE;
    }

    /* Erase a sector only as the first page reaches it. An upload owns
     * Slot C after the service has checked that no candidate pins it. */
    if ((page_offset % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES) == 0u)
    {
        const ota_flash_status_t status = ota_flash_backend_erase(
            OTA_LAYOUT_BANK_C_OFFSET_BYTES + page_offset, OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES);
        if (status != OTA_FLASH_STATUS_OK)
        {
            return status;
        }
    }

    return ota_flash_backend_program(OTA_LAYOUT_BANK_C_OFFSET_BYTES + page_offset,
                                     writer->page_buffer,
                                     page_size);
}

bool ota_flash_read_state(ota_state_record_t *out_record)
{
    const ota_state_record_t *record = (const ota_state_record_t *)OTA_LAYOUT_STATE_ORIGIN;

    if (out_record == NULL)
    {
        return false;
    }

    memcpy(out_record, record, sizeof(*out_record));
    return ota_state_validate(out_record);
}

static const uint8_t *ota_flash_boot_state_sector_pointer(uint32_t sector_offset)
{
    return (const uint8_t *)(OTA_LAYOUT_FLASH_XIP_BASE + sector_offset);
}

bool ota_flash_read_boot_state_v2(ota_boot_state_v2_record_t *out_record)
{
    ota_boot_state_v2_select_t selection;

    if (out_record == NULL)
    {
        return false;
    }

    memset(out_record, 0, sizeof(*out_record));
    selection = ota_boot_state_v2_select_sectors(
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES),
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES), out_record);
    return selection == OTA_BOOT_STATE_V2_SELECT_FIRST ||
           selection == OTA_BOOT_STATE_V2_SELECT_SECOND;
}

bool ota_flash_read_boot_state_v2_predecessor(
    const ota_boot_state_v2_record_t *current,
    ota_boot_state_v2_record_t *out_predecessor)
{
    ota_boot_state_v2_record_t first;
    ota_boot_state_v2_record_t second;
    const bool first_valid = ota_boot_state_v2_decode_sector(
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES),
        OTA_BOOT_STATE_V2_SECTOR_BYTES, &first);
    const bool second_valid = ota_boot_state_v2_decode_sector(
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES),
        OTA_BOOT_STATE_V2_SECTOR_BYTES, &second);

    if (out_predecessor != NULL)
    {
        memset(out_predecessor, 0, sizeof(*out_predecessor));
    }
    if (current == NULL || out_predecessor == NULL || current->generation == 0u)
    {
        return false;
    }
    if (first_valid && first.generation + 1u == current->generation)
    {
        *out_predecessor = first;
        return true;
    }
    if (second_valid && second.generation + 1u == current->generation)
    {
        *out_predecessor = second;
        return true;
    }
    return false;
}

static bool ota_flash_boot_state_matches_current(const ota_boot_state_v2_record_t *current_or_null,
                                                  ota_boot_state_v2_select_t selection,
                                                  const ota_boot_state_v2_record_t *selected)
{
    if (selection == OTA_BOOT_STATE_V2_SELECT_NONE)
    {
        return current_or_null == NULL;
    }
    if (selection == OTA_BOOT_STATE_V2_SELECT_CONFLICT || current_or_null == NULL)
    {
        return false;
    }
    return current_or_null->generation == selected->generation &&
           current_or_null->phase == selected->phase &&
           current_or_null->confirmed_version_floor == selected->confirmed_version_floor &&
           current_or_null->failure_reason == selected->failure_reason &&
           current_or_null->policy_id == selected->policy_id &&
           current_or_null->presence_bits == selected->presence_bits &&
           memcmp(current_or_null->confirmed, selected->confirmed, OTA_MANIFEST_BYTES) == 0 &&
           memcmp(current_or_null->candidate, selected->candidate, OTA_MANIFEST_BYTES) == 0 &&
           memcmp(current_or_null->backup, selected->backup, OTA_MANIFEST_BYTES) == 0;
}

static bool ota_flash_checkpoint(bool (*can_continue)(void *), void *context)
{
    return can_continue == NULL || can_continue(context);
}

ota_flash_status_t ota_flash_write_boot_state_v2_checked(
    const ota_boot_state_v2_record_t *current_or_null,
    const ota_boot_state_v2_record_t *next,
    bool (*can_continue)(void *), void *context)
{
    ota_boot_state_v2_record_t selected;
    ota_boot_state_v2_select_t selection;
    uint32_t target_offset;
    ota_flash_status_t status;
    uint32_t page_offset;

    if (next == NULL)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    selection = ota_boot_state_v2_select_sectors(
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES),
        ota_flash_boot_state_sector_pointer(OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES), &selected);
    if (!ota_flash_boot_state_matches_current(current_or_null, selection, &selected) ||
        !ota_boot_state_v2_encode_successor_record(current_or_null, next,
                                                    g_ota_boot_state_record_buffer) ||
        !ota_boot_state_v2_encode_commit(next, g_ota_boot_state_record_buffer,
                                         g_ota_boot_state_commit_buffer))
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    target_offset = selection == OTA_BOOT_STATE_V2_SELECT_FIRST
                        ? OTA_LAYOUT_STATE_SECTOR_1_OFFSET_BYTES
                        : OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES;
    if (!ota_flash_checkpoint(can_continue, context))
    {
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }
    status = ota_flash_backend_erase(target_offset, OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES);
    if (status != OTA_FLASH_STATUS_OK)
    {
        return status;
    }
    for (page_offset = 0u; page_offset < OTA_BOOT_STATE_V2_RECORD_BYTES;
         page_offset += OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES)
    {
        if (!ota_flash_checkpoint(can_continue, context))
        {
            return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
        }
        status = ota_flash_backend_program(target_offset + page_offset,
                                           &g_ota_boot_state_record_buffer[page_offset],
                                           OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
        if (status != OTA_FLASH_STATUS_OK)
        {
            return status;
        }
    }
    if (!ota_flash_checkpoint(can_continue, context))
    {
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }
    if (memcmp(ota_flash_boot_state_sector_pointer(target_offset), g_ota_boot_state_record_buffer,
               OTA_BOOT_STATE_V2_RECORD_BYTES) != 0)
    {
        return OTA_FLASH_STATUS_VERIFY_FAILED;
    }
    if (!ota_flash_checkpoint(can_continue, context))
    {
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }
    status = ota_flash_backend_program(target_offset + OTA_BOOT_STATE_V2_COMMIT_OFFSET,
                                       g_ota_boot_state_commit_buffer,
                                       OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
    if (status != OTA_FLASH_STATUS_OK)
    {
        return status;
    }
    const uint8_t *const committed = ota_flash_boot_state_sector_pointer(target_offset);
    if (memcmp(committed, g_ota_boot_state_record_buffer, OTA_BOOT_STATE_V2_RECORD_BYTES) != 0 ||
        memcmp(committed + OTA_BOOT_STATE_V2_COMMIT_OFFSET, g_ota_boot_state_commit_buffer,
               OTA_BOOT_STATE_V2_COMMIT_BYTES) != 0)
    {
        return OTA_FLASH_STATUS_VERIFY_FAILED;
    }
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_write_boot_state_v2(
    const ota_boot_state_v2_record_t *current_or_null,
    const ota_boot_state_v2_record_t *next)
{
    return ota_flash_write_boot_state_v2_checked(current_or_null, next, NULL, NULL);
}

/* Erase-then-program: the full sector is erased before the new record is
 * programmed, so a power loss between the two steps leaves the state region
 * erased (invalid) rather than reverted to the previous record. */
ota_flash_status_t ota_flash_write_state(const ota_state_record_t *record)
{
    if (record == NULL)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    /* v1 state occupies the first v2 transaction sector.  Writing it can
     * destroy the newest committed state, so legacy CRC-only activation is
     * permanently rejected while the signed recovery layout is installed. */
    return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
}

ota_flash_status_t ota_flash_reset_state(void)
{
    ota_state_record_t record;

    ota_state_reset_record(&record);
    return ota_flash_write_state(&record);
}

ota_flash_status_t ota_flash_prepare_bank_b(uint32_t image_size)
{
    if (image_size == 0u || image_size > OTA_LAYOUT_BANK_B_SIZE_BYTES)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    /* Bank B is the pinned authenticated fallback. */
    return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
}

ota_flash_status_t ota_flash_program_bank_b(uint32_t image_offset, const void *data, size_t size)
{
    if (data == NULL || size == 0u)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    if ((image_offset % OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES) != 0u ||
        (size % OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES) != 0u)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    if (!ota_flash_range_is_within_bank_b(image_offset, size))
    {
        return OTA_FLASH_STATUS_OUT_OF_RANGE;
    }

    /* Bank B is never a writable staging area under the signed layout. */
    return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
}

ota_flash_status_t ota_flash_copy_sector(uint32_t source_offset,
                                         uint32_t destination_offset,
                                         uint8_t *page_buffer,
                                         size_t page_buffer_bytes)
{
    const uint8_t *source;
    const uint8_t *destination;
    ota_flash_status_t status;

    if (page_buffer == NULL || page_buffer_bytes < OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES ||
        source_offset == destination_offset ||
        (source_offset % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES) != 0u ||
        (destination_offset % OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES) != 0u ||
        source_offset > OTA_LAYOUT_FLASH_TOTAL_SIZE_BYTES - OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES ||
        destination_offset > OTA_LAYOUT_FLASH_TOTAL_SIZE_BYTES - OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES ||
        !ota_flash_is_permitted_copy_pair(source_offset, destination_offset))
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    source = (const uint8_t *)(OTA_LAYOUT_FLASH_XIP_BASE + source_offset);
    status = ota_flash_backend_erase(destination_offset, OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES);
    if (status != OTA_FLASH_STATUS_OK)
    {
        return status;
    }

    for (uint32_t page_offset = 0u; page_offset < OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES;
         page_offset += OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES)
    {
        memcpy(page_buffer, source + page_offset, OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
        status = ota_flash_backend_program(destination_offset + page_offset,
                                           page_buffer,
                                           OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
        if (status != OTA_FLASH_STATUS_OK)
        {
            return status;
        }
    }

    destination = (const uint8_t *)(OTA_LAYOUT_FLASH_XIP_BASE + destination_offset);
    if (memcmp(source, destination, OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES) != 0)
    {
        return OTA_FLASH_STATUS_VERIFY_FAILED;
    }
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_verify_bank_b(uint32_t image_size, uint32_t expected_crc32)
{
    const uint8_t *image;

    if (image_size == 0u || image_size > OTA_LAYOUT_BANK_B_SIZE_BYTES)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    image = ota_flash_bank_b_pointer(0u);
    if (ota_crc32_compute(image, image_size) != expected_crc32)
    {
        return OTA_FLASH_STATUS_VERIFY_FAILED;
    }

    return OTA_FLASH_STATUS_OK;
}

bool ota_flash_read_slot_c(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    (void)context;
    if (destination == NULL || !ota_flash_range_is_within_slot_c_payload(offset, size))
    {
        return false;
    }
    memcpy(destination, (const void *)(OTA_LAYOUT_BANK_C_ORIGIN + offset), size);
    return true;
}

ota_flash_status_t ota_flash_write_slot_c_manifest(const uint8_t manifest[OTA_MANIFEST_BYTES])
{
    ota_flash_status_t status;
    size_t manifest_offset = 0u;

    if (manifest == NULL || OTA_MANIFEST_BYTES > OTA_LAYOUT_BANK_MANIFEST_SIZE_BYTES)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }
    status = ota_flash_backend_erase(OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES,
                                     OTA_LAYOUT_BANK_MANIFEST_SIZE_BYTES);
    if (status != OTA_FLASH_STATUS_OK)
    {
        return status;
    }
    while (manifest_offset < OTA_MANIFEST_BYTES)
    {
        const size_t remaining = OTA_MANIFEST_BYTES - manifest_offset;
        const size_t copied = remaining < OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES
                                  ? remaining : OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES;

        memset(g_ota_boot_state_record_buffer, 0xff, OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
        memcpy(g_ota_boot_state_record_buffer, manifest + manifest_offset, copied);
        status = ota_flash_backend_program(OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES +
                                               (uint32_t)manifest_offset,
                                           g_ota_boot_state_record_buffer,
                                           OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES);
        if (status != OTA_FLASH_STATUS_OK)
        {
            return status;
        }
        manifest_offset += copied;
    }
    return memcmp((const void *)(OTA_LAYOUT_FLASH_XIP_BASE + OTA_LAYOUT_BANK_C_MANIFEST_OFFSET_BYTES),
                  manifest, OTA_MANIFEST_BYTES) == 0
               ? OTA_FLASH_STATUS_OK
               : OTA_FLASH_STATUS_VERIFY_FAILED;
}

void ota_flash_writer_init(ota_flash_writer_t *writer)
{
    if (writer == NULL)
    {
        return;
    }

    memset(writer, 0, sizeof(*writer));
}

ota_flash_status_t ota_flash_writer_begin(ota_flash_writer_t *writer, uint32_t image_size)
{
    if (writer == NULL || image_size == 0u || image_size > OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    ota_flash_writer_init(writer);
    writer->image_size = image_size;
    writer->active = true;
    memset(writer->page_buffer, 0xff, sizeof(writer->page_buffer));
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_writer_write(ota_flash_writer_t *writer, const void *data, size_t size)
{
    const uint8_t *cursor = (const uint8_t *)data;

    if (writer == NULL || !writer->active || data == NULL || size == 0u)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    if (writer->bytes_written + size > writer->image_size)
    {
        return OTA_FLASH_STATUS_OUT_OF_RANGE;
    }

    while (size > 0u)
    {
        const size_t space = sizeof(writer->page_buffer) - writer->buffered_bytes;
        const size_t chunk = size < space ? size : space;

        memcpy(&writer->page_buffer[writer->buffered_bytes], cursor, chunk);
        writer->buffered_bytes += chunk;
        writer->bytes_written += (uint32_t)chunk;
        cursor += chunk;
        size -= chunk;

        if (writer->buffered_bytes == sizeof(writer->page_buffer))
        {
            ota_flash_status_t flush_status = ota_flash_flush_writer_page(writer, false);
            if (flush_status != OTA_FLASH_STATUS_OK)
            {
                writer->active = false;
                return flush_status;
            }

            writer->buffered_bytes = 0u;
            memset(writer->page_buffer, 0xFF, sizeof(writer->page_buffer));
        }
    }

    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_writer_finish(ota_flash_writer_t *writer,
                                           uint32_t expected_crc32,
                                           uint32_t version_number)
{
    ota_flash_status_t status;
    const uint8_t *image;

    if (writer == NULL || !writer->active)
    {
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    }

    if (writer->bytes_written != writer->image_size)
    {
        writer->active = false;
        return OTA_FLASH_STATUS_WRITER_STATE_ERROR;
    }

    if (writer->buffered_bytes > 0u)
    {
        status = ota_flash_flush_writer_page(writer, true);
        if (status != OTA_FLASH_STATUS_OK)
        {
            writer->active = false;
            return status;
        }
    }

    image = (const uint8_t *)OTA_LAYOUT_BANK_C_ORIGIN;
    if (ota_crc32_compute(image, writer->image_size) != expected_crc32)
    {
        writer->active = false;
        return OTA_FLASH_STATUS_VERIFY_FAILED;
    }
    (void)version_number;
    writer->active = false;
    return OTA_FLASH_STATUS_OK;
}

const char *ota_flash_status_to_string(ota_flash_status_t status)
{
    switch (status)
    {
    case OTA_FLASH_STATUS_OK:
        return "OK";
    case OTA_FLASH_STATUS_INVALID_ARGUMENT:
        return "INVALID_ARGUMENT";
    case OTA_FLASH_STATUS_OUT_OF_RANGE:
        return "OUT_OF_RANGE";
    case OTA_FLASH_STATUS_FLASH_OP_FAILED:
        return "FLASH_OP_FAILED";
    case OTA_FLASH_STATUS_VERIFY_FAILED:
        return "VERIFY_FAILED";
    case OTA_FLASH_STATUS_WRITER_STATE_ERROR:
        return "WRITER_STATE_ERROR";
    default:
        return "UNKNOWN";
    }
}
