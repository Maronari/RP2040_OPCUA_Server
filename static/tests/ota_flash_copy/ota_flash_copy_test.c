#include <assert.h>
#include <string.h>

#include "ota_flash_backend.h"
#include "ota_layout.h"

enum { SECTOR = OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES, PAGE = OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES };
uint8_t mock_flash[OTA_LAYOUT_FLASH_TOTAL_SIZE_BYTES];
static unsigned operation;
static unsigned cut;
static bool corrupt_readback;

ota_flash_status_t ota_flash_backend_erase(uint32_t offset, size_t size)
{
    assert(size == SECTOR);
    const bool interrupted = ++operation == cut;
    memset(mock_flash + offset, 0xff, interrupted ? size / 2u : size);
    return interrupted ? OTA_FLASH_STATUS_VERIFY_FAILED : OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_backend_program(uint32_t offset, const uint8_t *bytes, size_t size)
{
    assert(size == PAGE);
    const bool interrupted = ++operation == cut;
    const size_t written = interrupted ? size / 2u : size;
    for (size_t i = 0; i < written; ++i)
        mock_flash[offset + i] &= bytes[i];
    if (corrupt_readback)
        mock_flash[offset] ^= 1u;
    return interrupted ? OTA_FLASH_STATUS_VERIFY_FAILED : OTA_FLASH_STATUS_OK;
}

static void check_copy(unsigned source, unsigned destination)
{
    uint8_t snapshot[sizeof(mock_flash)];
    uint8_t buffer[PAGE];
    for (unsigned boundary = 1; boundary <= 1 + SECTOR / PAGE; ++boundary)
    {
        for (unsigned i = 0; i < sizeof(mock_flash); ++i)
            mock_flash[i] = (uint8_t)(i + i / SECTOR);
        memcpy(snapshot, mock_flash, sizeof(snapshot));

        cut = boundary;
        operation = 0;
        assert(ota_flash_copy_sector(source, destination, buffer, sizeof(buffer)) ==
               OTA_FLASH_STATUS_VERIFY_FAILED);
        assert(operation == boundary);
        assert(memcmp(mock_flash, snapshot, destination) == 0);
        assert(memcmp(mock_flash + destination + SECTOR, snapshot + destination + SECTOR,
                      sizeof(mock_flash) - destination - SECTOR) == 0);

        cut = 0;
        operation = 0;
        assert(ota_flash_copy_sector(source, destination, buffer, sizeof(buffer)) ==
               OTA_FLASH_STATUS_OK);
        assert(operation == 1 + SECTOR / PAGE);
        assert(memcmp(mock_flash + destination, snapshot + source, SECTOR) == 0);
    }
}

int main(void)
{
    uint8_t buffer[PAGE];
    ota_flash_writer_t writer;
    assert(ota_flash_writer_begin(&writer, 0u) == OTA_FLASH_STATUS_INVALID_ARGUMENT);
    assert(ota_flash_reset_state() == OTA_FLASH_STATUS_WRITER_STATE_ERROR);
    assert(ota_flash_copy_sector(0, 0, buffer, sizeof(buffer)) == OTA_FLASH_STATUS_INVALID_ARGUMENT);
    assert(ota_flash_copy_sector(1, SECTOR, buffer, sizeof(buffer)) == OTA_FLASH_STATUS_INVALID_ARGUMENT);
    assert(ota_flash_copy_sector(0, sizeof(mock_flash), buffer, sizeof(buffer)) == OTA_FLASH_STATUS_INVALID_ARGUMENT);
    assert(ota_flash_copy_sector(0, SECTOR, buffer, PAGE - 1) == OTA_FLASH_STATUS_INVALID_ARGUMENT);
    assert(operation == 0);

    const unsigned a = OTA_LAYOUT_BANK_A_OFFSET_BYTES;
    const unsigned b = OTA_LAYOUT_BANK_B_OFFSET_BYTES;
    const unsigned c = OTA_LAYOUT_BANK_C_OFFSET_BYTES;
    assert(ota_flash_copy_sector(a, OTA_LAYOUT_STATE_SECTOR_0_OFFSET_BYTES, buffer, PAGE) ==
           OTA_FLASH_STATUS_INVALID_ARGUMENT);
    check_copy(a, b);
    check_copy(c, a);
    check_copy(b, a);

    operation = 0;
    memset(buffer, 0x3c, sizeof(buffer));
    assert(ota_flash_writer_begin(&writer, PAGE * 2u) == OTA_FLASH_STATUS_OK);
    assert(operation == 0);
    assert(ota_flash_writer_write(&writer, buffer, PAGE) == OTA_FLASH_STATUS_OK);
    assert(operation == 2);
    assert(ota_flash_writer_write(&writer, buffer, PAGE) == OTA_FLASH_STATUS_OK);
    assert(operation == 3);
    assert(memcmp(mock_flash + c, buffer, PAGE) == 0);
    assert(memcmp(mock_flash + c + PAGE, buffer, PAGE) == 0);

    corrupt_readback = true;
    assert(ota_flash_copy_sector(b, a, buffer, sizeof(buffer)) == OTA_FLASH_STATUS_VERIFY_FAILED);
    return 0;
}
