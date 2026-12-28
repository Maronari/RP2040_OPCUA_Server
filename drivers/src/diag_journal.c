#include "drivers/diag_journal.h"
#include "drivers/config_transaction_backend.h"
#include "drivers/flash_operation_coordinator.h"
#include "journal_codec.h"
#include "ota_layout.h"
#include <string.h>

#define ROLES_BYTES (CONFIG_TXN_ROLE_COUNT * CONFIG_TXN_ROLE_SIZE_BYTES)
#define BASE (OTA_LAYOUT_CONFIG_SLOT_0_OFFSET_BYTES + ROLES_BYTES)
#define SECTOR OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES
#define PAGES (SECTOR / DIAG_PAGE_BYTES)
#define MAGIC UINT32_C(0x31474442) /* BDG1 */

_Static_assert(OTA_LAYOUT_CONFIG_SLOT_1_OFFSET_BYTES ==
               OTA_LAYOUT_CONFIG_SLOT_0_OFFSET_BYTES + OTA_LAYOUT_CONFIG_SLOT_SIZE_BYTES &&
               ROLES_BYTES + 2 * SECTOR == 2 * OTA_LAYOUT_CONFIG_SLOT_SIZE_BYTES &&
               BASE % SECTOR == 0 && SECTOR == 4096 &&
               OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES == DIAG_PAGE_BYTES, "diagnostic tail geometry");

static bool blank(const uint8_t *p, unsigned bytes)
{
    while (bytes--)
        if (*p++ != 0xff)
            return false;
    return true;
}

static unsigned next_blank(const uint8_t *media, unsigned slot, unsigned end)
{
    while (slot < end && !blank(media + slot * DIAG_PAGE_BYTES, DIAG_PAGE_BYTES))
        ++slot;
    return slot;
}

static uint32_t sequence(const uint8_t *p)
{
    if (get_le32(p) != MAGIC || p[255] != 0 || get_le32(p + 12) != journal_crc32(p, 12))
        return 0;
    /* Complement protects against any partial NOR program or erase of
     * the fields, including a torn erase that leaves the marker intact. */
    for (unsigned i = 0; i < 16; ++i)
        if ((p[i] ^ p[16 + i]) != 0xff)
            return 0;
    return get_le32(p + 4);
}

uint32_t diag_journal_append(watchdog_evidence_t evidence, uint8_t page[DIAG_PAGE_BYTES])
{
    const uint8_t *media = (const uint8_t *)(OTA_LAYOUT_CONFIG_SLOT_0_ORIGIN + ROLES_BYTES);
    uint32_t count = 0;
    unsigned latest = 0;
    bool duplicate = false;
    bool committed_marker[2] = {false, false};
    for (unsigned i = 0; i < 2 * PAGES; ++i)
    {
        const uint8_t *p = media + i * DIAG_PAGE_BYTES;
        if (get_le32(p) != MAGIC && !blank(p, DIAG_PAGE_BYTES))
        {
            /* Only accept a partial program/erase of this magic. */
            if ((get_le32(p) & MAGIC) != MAGIC && get_le32(p + 16) != ~MAGIC)
                return 0;
        }
        committed_marker[i / PAGES] |= p[255] != 0xff;
        const uint32_t n = sequence(p);
        if (n > count)
        {
            latest = i;
            count = n;
            duplicate = false;
        }
        else if (n && n == count)
            duplicate = true;
    }
    if (duplicate || count == UINT32_MAX || (!count && (committed_marker[0] || committed_marker[1])))
        return 0;
    const unsigned end = (latest / PAGES + 1) * PAGES;
    unsigned slot = next_blank(media, count ? latest + 1 : 0, end);
    if (slot == end)
    {
        const unsigned other = end % (2 * PAGES);
        /* Skip torn pages after rotation instead of erasing once per
         * failed boot. Never erase the sector holding the newest record. */
        slot = committed_marker[other / PAGES] ? other + PAGES :
               next_blank(media, other, other + PAGES);
        if (slot == other + PAGES)
        {
            if (!count || flash_operation_erase_sector(BASE + other * DIAG_PAGE_BYTES) != FLASH_OPERATION_OK ||
                !blank(media + other * DIAG_PAGE_BYTES, SECTOR))
                return 0;
            slot = other;
        }
    }

    memset(page, 0xff, DIAG_PAGE_BYTES);
    put_le32(page, MAGIC);
    put_le32(page + 4, count + 1);
    page[8] = evidence.reason;
    page[9] = evidence.expired;
    page[10] = evidence.fault;
    page[11] = evidence.available;
    put_le32(page + 12, journal_crc32(page, 12));
    for (unsigned i = 0; i < 16; ++i)
        page[16 + i] = (uint8_t)~page[i];
    page[255] = 0;
    /* A timeout may occur after the final bit reached Flash. */
    (void)flash_operation_program_page(BASE + slot * DIAG_PAGE_BYTES, page);
    return memcmp(media + slot * DIAG_PAGE_BYTES, page, DIAG_PAGE_BYTES) == 0 ? count + 1 : 0;
}
