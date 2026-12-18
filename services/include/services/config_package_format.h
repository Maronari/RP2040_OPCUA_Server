/**
 * @file
 * @brief Pure parser for the v0.6.1 signed configuration package "RP2CFG01"
 * (docs/releases/v0.6.1-signed-config-design.md, section 4).
 *
 * Layout (little-endian, fixed offsets):
 *   0   magic "RP2CFG01"         8
 *   8   format = 1               2
 *   10  signed bytes = 224       2
 *   12  header bytes = 288       4
 *   16  key_id (non-zero)        4
 *   20  payload size             4
 *   24  payload schemaVersion    4
 *   28  payload format = 1 JSON  4
 *   32  sequence (>= 1)          4
 *   36  target scope = 1         4
 *   40  hardware_profile_id     32  NUL-padded identifier
 *   72  firmware_profile_id     32  NUL-padded identifier
 *   104 target device URI       64  NUL-padded, 1..63 printable ASCII
 *   168 SHA-256(payload)        32
 *   200 reserved (zero)         24
 *   224 ECDSA r                 32  big-endian
 *   256 ECDSA s                 32  big-endian
 *   288 payload (JSON)           n
 * The signature is ECDSA P-256 over SHA-256 of bytes [0, 224).
 *
 * This module only checks structure and field syntax. It performs no
 * cryptography, no policy comparison and no allocation; the returned view
 * borrows @p package and is valid only as long as that buffer.
 */
#ifndef SERVICES_CONFIG_PACKAGE_FORMAT_H
#define SERVICES_CONFIG_PACKAGE_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_PACKAGE_FORMAT_VERSION 1u
#define CONFIG_PACKAGE_SIGNED_BYTES 224u
#define CONFIG_PACKAGE_HEADER_BYTES 288u
#define CONFIG_PACKAGE_ID_BYTES 32u
#define CONFIG_PACKAGE_TARGET_BYTES 64u
#define CONFIG_PACKAGE_PAYLOAD_FORMAT_JSON 1u
#define CONFIG_PACKAGE_TARGET_SCOPE_DEVICE 1u
/** BeginConfigImport schemaVersion value that announces an RP2CFG01 package (owner decision D3). */
#define CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION 0x80000001u

typedef enum
{
    CONFIG_PACKAGE_PARSE_OK = 0,
    /** NULL input or fewer bytes than the header plus one payload byte. */
    CONFIG_PACKAGE_PARSE_TRUNCATED,
    /** Magic, format, signed/header byte counts or reserved bytes differ. */
    CONFIG_PACKAGE_PARSE_BAD_LAYOUT,
    /** Declared payload size does not equal the bytes after the header. */
    CONFIG_PACKAGE_PARSE_SIZE_MISMATCH,
    /** key_id, payload format, sequence, scope or an identifier field is invalid. */
    CONFIG_PACKAGE_PARSE_BAD_FIELD,
} config_package_parse_result_t;

typedef struct
{
    uint32_t key_id;
    uint32_t payload_size;
    uint32_t payload_schema_version;
    uint32_t payload_format;
    uint32_t sequence;
    uint32_t target_scope;
    /** NUL-terminated copies of the identifier fields. */
    char hardware_profile_id[CONFIG_PACKAGE_ID_BYTES];
    char firmware_profile_id[CONFIG_PACKAGE_ID_BYTES];
    char target_device[CONFIG_PACKAGE_TARGET_BYTES];
    /** Borrowed pointers into the parsed buffer. */
    const uint8_t *signed_bytes;   /**< CONFIG_PACKAGE_SIGNED_BYTES bytes */
    const uint8_t *payload_sha256; /**< 32 bytes */
    const uint8_t *signature_r;    /**< 32 bytes */
    const uint8_t *signature_s;    /**< 32 bytes */
    const uint8_t *payload;        /**< payload_size bytes */
} config_package_view_t;

/**
 * @brief Parses and syntax-checks one complete package.
 * @param out_view Zeroed first; filled only on CONFIG_PACKAGE_PARSE_OK.
 */
config_package_parse_result_t config_package_parse(const uint8_t *package,
                                                   size_t package_size,
                                                   config_package_view_t *out_view);

/** @return Stable text for @p result ("OK", "TRUNCATED", ...). */
const char *config_package_parse_result_to_string(config_package_parse_result_t result);

#endif
