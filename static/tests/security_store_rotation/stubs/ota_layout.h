/* Host stub layout: legacy identity slot 0 and the security-state region are
 * RAM arrays owned by the test; the transactional backend uses injected storage. */
#ifndef SECURITY_STORE_ROTATION_OTA_LAYOUT_H
#define SECURITY_STORE_ROTATION_OTA_LAYOUT_H
#include <stdint.h>
extern uint8_t g_test_legacy_region[65536];
extern uint8_t g_test_state_region[65536];
#define OTA_LAYOUT_FLASH_ERASE_SIZE_BYTES 4096u
#define OTA_LAYOUT_FLASH_PROGRAM_SIZE_BYTES 256u
#define OTA_LAYOUT_SECURITY_STORE_OFFSET_BYTES 0x00100000u
#define OTA_LAYOUT_SECURITY_STORE_ORIGIN ((uintptr_t)g_test_legacy_region)
#define OTA_LAYOUT_SECURITY_STORE_SIZE_BYTES 65536u
#define OTA_LAYOUT_SECURITY_STATE_OFFSET_BYTES 0x00200000u
#define OTA_LAYOUT_SECURITY_STATE_ORIGIN ((uintptr_t)g_test_state_region)
#define OTA_LAYOUT_SECURITY_STATE_SIZE_BYTES 65536u
#endif
