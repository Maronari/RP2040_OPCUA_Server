#pragma once

#include "drivers/history_flash_backend.h"
#include "services/maintenance_journal_codec.h"
#include <string.h>

/* NOR-flash-realistic mock: program can only clear bits (AND semantics);
 * erase sets a whole 4 KiB sector back to 0xFF. This is large enough to
 * cover every one of the 16 physical channel slots so offset math across
 * slots is exercised, not just slot 0. */
static uint8_t g_flash[HISTORY_FLASH_BACKEND_TOTAL_SIZE_BYTES];

static void reset_flash(void)
{
    memset(g_flash, 0xFF, sizeof(g_flash));
}

static bool mock_read(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    (void)context;
    if (offset > sizeof(g_flash) || size > sizeof(g_flash) - offset)
    {
        return false;
    }
    memcpy(destination, &g_flash[offset], size);
    return true;
}

static bool mock_program(void *context, uint32_t offset, const uint8_t page[HISTORY_FLASH_BACKEND_PAGE_SIZE])
{
    (void)context;
    if (offset > sizeof(g_flash) - HISTORY_FLASH_BACKEND_PAGE_SIZE || (offset % HISTORY_FLASH_BACKEND_PAGE_SIZE) != 0u)
    {
        return false;
    }
    for (size_t i = 0u; i < HISTORY_FLASH_BACKEND_PAGE_SIZE; ++i)
    {
        g_flash[offset + i] &= page[i]; /* NOR: only 1 -> 0 transitions */
    }
    return true;
}

static bool mock_erase(void *context, uint32_t offset)
{
    (void)context;
    if (offset > sizeof(g_flash) - HISTORY_FLASH_BACKEND_SECTOR_SIZE ||
        (offset % HISTORY_FLASH_BACKEND_SECTOR_SIZE) != 0u)
    {
        return false;
    }
    memset(&g_flash[offset], 0xFF, HISTORY_FLASH_BACKEND_SECTOR_SIZE);
    return true;
}

static const history_flash_backend_storage_t g_mock_storage = {
    .context = NULL,
    .read = mock_read,
    .program_page = mock_program,
    .erase_sector = mock_erase,
};

/* On-media record layout, spelled out independently of the driver. */
enum
{
    NOR_TIMESTAMP = 4,
    NOR_HASH = 22,
    NOR_MARKER = 26,
    NOR_FORMAT = 27,
    NOR_CRC = 28
};

static inline uint32_t nor_u32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t nor_u64(const uint8_t *p)
{
    return nor_u32(p) | (uint64_t)nor_u32(p + 4) << 32;
}

static inline void nor_put_u32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}

static inline bool nor_intact(const uint8_t *record)
{
    return record[NOR_MARKER] == 0xA5 && record[NOR_FORMAT] == 2 &&
           nor_u32(record + NOR_CRC) == maintenance_journal_codec_crc32(record, NOR_CRC);
}

/* Rewrite a slot as builds up to v0.6.2 left it: plain sequence numbers. */
static inline void nor_make_legacy(uint8_t slot)
{
    uint8_t *record = g_flash + slot * HISTORY_FLASH_BACKEND_CHANNEL_REGION_SIZE_BYTES;
    for (unsigned i = 0; i < HISTORY_FLASH_BACKEND_SAMPLES_PER_CHANNEL; ++i, record += HISTORY_FLASH_BACKEND_RECORD_SIZE)
    {
        if (!nor_intact(record))
            continue;
        nor_put_u32(record, nor_u32(record) & 0x7fffffffu);
        nor_put_u32(record + NOR_CRC, maintenance_journal_codec_crc32(record, NOR_CRC));
    }
}
