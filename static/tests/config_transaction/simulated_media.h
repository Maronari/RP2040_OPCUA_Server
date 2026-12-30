/* ---- Simulated Flash media, mirroring config_transaction_backend_test.c's simulated_media_t. ---- */
typedef struct
{
    uint8_t bytes[CONFIG_TXN_ROLE_SIZE_BYTES * CONFIG_TXN_ROLE_COUNT];
    unsigned program_count;
    unsigned fail_program_number; /* 0 = never fail. */
    bool apply_failed_program;
    bool unreadable;
} simulated_media_t;

static bool media_read(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    simulated_media_t *media = context;
    if (media->unreadable || offset > sizeof(media->bytes) || size > sizeof(media->bytes) - offset)
    {
        return false;
    }
    memcpy(destination, &media->bytes[offset], size);
    return true;
}

#include "../fault_campaign/fault.h"
static t6_plan_t flash;
static bool media_program(void *context, uint32_t offset, const uint8_t page[CONFIG_TXN_PAGE_SIZE_BYTES])
{
    simulated_media_t *media = context;
    ++media->program_count;
#ifdef CAPTURE_PROGRAM
    CAPTURE_PROGRAM(media);
#endif
    if (offset > sizeof(media->bytes) - CONFIG_TXN_PAGE_SIZE_BYTES)
    {
        return false;
    }
    if (t6_fault_hit(&flash, T6_FLASH))
        return false;
    if (media->fail_program_number == media->program_count && !media->apply_failed_program)
    {
        return false;
    }
    for (size_t i = 0u; i < CONFIG_TXN_PAGE_SIZE_BYTES; ++i)
    {
        media->bytes[offset + i] &= page[i];
    }
    return media->fail_program_number != media->program_count;
}

static bool media_erase(void *context, uint32_t offset)
{
    simulated_media_t *media = context;
    if (offset > sizeof(media->bytes) - CONFIG_TXN_SECTOR_SIZE_BYTES || (offset % CONFIG_TXN_SECTOR_SIZE_BYTES) != 0u)
    {
        return false;
    }
    memset(&media->bytes[offset], 0xFF, CONFIG_TXN_SECTOR_SIZE_BYTES);
    return true;
}

static config_transaction_storage_t storage(simulated_media_t *media)
{
    config_transaction_storage_t s = {.context = media, .read = media_read, .program_page = media_program, .erase_sector = media_erase};
    return s;
}

static void init_media(simulated_media_t *media)
{
    memset(media->bytes, 0xFF, sizeof(media->bytes));
    media->program_count = 0u;
    media->fail_program_number = 0u;
    media->apply_failed_program = false;
    media->unreadable = false;
}
