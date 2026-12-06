/**
 * @file
 * @brief Bare-metal verifier arena for the OTA boot transaction.
 *
 * The bootloader is single threaded and never has an application allocator or
 * PSRAM service available.  Its verifier therefore owns one fixed 64 KiB
 * arena.  The linker places this object in the separately budgeted
 * `.ota_crypto_arena` section.  Acquiring it twice fails closed rather than
 * allowing the mbedTLS allocator state to be shared.
 */

#include "ota_verifier_platform.h"

#include <stddef.h>

enum {
    OTA_BOOTLOADER_VERIFIER_ARENA_BYTES = 65536u,
};

static uint8_t g_ota_verifier_arena[OTA_BOOTLOADER_VERIFIER_ARENA_BYTES]
    __attribute__((section(".ota_crypto_arena"), aligned(16)));
static bool g_ota_verifier_arena_acquired;

ota_verifier_platform_result_t ota_verifier_platform_acquire(uint8_t **out_arena,
                                                              size_t *out_arena_bytes)
{
    if (out_arena == NULL || out_arena_bytes == NULL)
    {
        return OTA_VERIFIER_PLATFORM_ALLOCATION_FAILED;
    }

    *out_arena = NULL;
    *out_arena_bytes = 0u;
    if (g_ota_verifier_arena_acquired)
    {
        return OTA_VERIFIER_PLATFORM_BUSY;
    }

    g_ota_verifier_arena_acquired = true;
    *out_arena = g_ota_verifier_arena;
    *out_arena_bytes = sizeof(g_ota_verifier_arena);
    return OTA_VERIFIER_PLATFORM_READY;
}

void ota_verifier_platform_release(uint8_t *arena, size_t arena_bytes)
{
    volatile uint8_t *bytes;

    if (!g_ota_verifier_arena_acquired || arena != g_ota_verifier_arena ||
        arena_bytes != sizeof(g_ota_verifier_arena))
    {
        return;
    }

    bytes = g_ota_verifier_arena;
    for (size_t index = 0u; index < sizeof(g_ota_verifier_arena); ++index)
    {
        bytes[index] = 0u;
    }
    g_ota_verifier_arena_acquired = false;
}
