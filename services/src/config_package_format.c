/**
 * @file
 * @brief Implementation of the RP2CFG01 structural parser declared in
 * `services/config_package_format.h`. Pure: no Flash, RTOS or crypto.
 */
#include "services/config_package_format.h"

#include <string.h>

static uint16_t config_package_read_le16(const uint8_t *source)
{
    return (uint16_t)((uint16_t)source[0] | ((uint16_t)source[1] << 8u));
}

static uint32_t config_package_read_le32(const uint8_t *source)
{
    return (uint32_t)source[0] | ((uint32_t)source[1] << 8u) |
           ((uint32_t)source[2] << 16u) | ((uint32_t)source[3] << 24u);
}

/** Same identifier alphabet as the OTA manifest: [A-Za-z0-9_.-]. */
static bool config_package_is_id_character(uint8_t value)
{
    return (value >= (uint8_t)'A' && value <= (uint8_t)'Z') ||
           (value >= (uint8_t)'a' && value <= (uint8_t)'z') ||
           (value >= (uint8_t)'0' && value <= (uint8_t)'9') ||
           value == (uint8_t)'_' || value == (uint8_t)'.' || value == (uint8_t)'-';
}

/** Printable ASCII without space, quote or backslash (URI-safe subset). */
static bool config_package_is_target_character(uint8_t value)
{
    return value > (uint8_t)' ' && value < 0x7Fu && value != (uint8_t)'"' && value != (uint8_t)'\\';
}

/**
 * @brief Checks a NUL-padded field: 1..size-1 accepted characters, then only
 * zero bytes. Copies the text (NUL-terminated) to @p out.
 */
static bool config_package_copy_padded(const uint8_t *source,
                                       size_t size,
                                       bool (*accept)(uint8_t),
                                       char *out)
{
    size_t length = 0u;

    while (length < size - 1u && source[length] != 0u)
    {
        if (!accept(source[length]))
        {
            return false;
        }
        ++length;
    }
    if (length == 0u || source[length] != 0u)
    {
        return false;
    }
    for (size_t index = length; index < size; ++index)
    {
        if (source[index] != 0u)
        {
            return false;
        }
    }
    memcpy(out, source, length);
    out[length] = '\0';
    return true;
}

config_package_parse_result_t config_package_parse(const uint8_t *package,
                                                   size_t package_size,
                                                   config_package_view_t *out_view)
{
    static const uint8_t magic[8] = {'R', 'P', '2', 'C', 'F', 'G', '0', '1'};
    config_package_view_t view;

    if (out_view != NULL)
    {
        memset(out_view, 0, sizeof(*out_view));
    }
    if (package == NULL || out_view == NULL || package_size <= CONFIG_PACKAGE_HEADER_BYTES)
    {
        return CONFIG_PACKAGE_PARSE_TRUNCATED;
    }

    if (memcmp(package, magic, sizeof(magic)) != 0 ||
        config_package_read_le16(package + 8u) != CONFIG_PACKAGE_FORMAT_VERSION ||
        config_package_read_le16(package + 10u) != CONFIG_PACKAGE_SIGNED_BYTES ||
        config_package_read_le32(package + 12u) != CONFIG_PACKAGE_HEADER_BYTES)
    {
        return CONFIG_PACKAGE_PARSE_BAD_LAYOUT;
    }
    for (size_t index = 200u; index < CONFIG_PACKAGE_SIGNED_BYTES; ++index)
    {
        if (package[index] != 0u)
        {
            return CONFIG_PACKAGE_PARSE_BAD_LAYOUT;
        }
    }

    memset(&view, 0, sizeof(view));
    view.key_id = config_package_read_le32(package + 16u);
    view.payload_size = config_package_read_le32(package + 20u);
    view.payload_schema_version = config_package_read_le32(package + 24u);
    view.payload_format = config_package_read_le32(package + 28u);
    view.sequence = config_package_read_le32(package + 32u);
    view.target_scope = config_package_read_le32(package + 36u);

    if ((size_t)view.payload_size != package_size - CONFIG_PACKAGE_HEADER_BYTES)
    {
        return CONFIG_PACKAGE_PARSE_SIZE_MISMATCH;
    }
    if (view.key_id == 0u || view.payload_format != CONFIG_PACKAGE_PAYLOAD_FORMAT_JSON ||
        view.sequence == 0u || view.target_scope != CONFIG_PACKAGE_TARGET_SCOPE_DEVICE ||
        view.payload_schema_version == 0u ||
        view.payload_schema_version == CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION ||
        !config_package_copy_padded(package + 40u, CONFIG_PACKAGE_ID_BYTES,
                                    config_package_is_id_character, view.hardware_profile_id) ||
        !config_package_copy_padded(package + 72u, CONFIG_PACKAGE_ID_BYTES,
                                    config_package_is_id_character, view.firmware_profile_id) ||
        !config_package_copy_padded(package + 104u, CONFIG_PACKAGE_TARGET_BYTES,
                                    config_package_is_target_character, view.target_device))
    {
        return CONFIG_PACKAGE_PARSE_BAD_FIELD;
    }

    view.signed_bytes = package;
    view.payload_sha256 = package + 168u;
    view.signature_r = package + 224u;
    view.signature_s = package + 256u;
    view.payload = package + CONFIG_PACKAGE_HEADER_BYTES;
    *out_view = view;
    return CONFIG_PACKAGE_PARSE_OK;
}

const char *config_package_parse_result_to_string(config_package_parse_result_t result)
{
    switch (result)
    {
    case CONFIG_PACKAGE_PARSE_OK:
        return "OK";
    case CONFIG_PACKAGE_PARSE_TRUNCATED:
        return "TRUNCATED";
    case CONFIG_PACKAGE_PARSE_BAD_LAYOUT:
        return "BAD_LAYOUT";
    case CONFIG_PACKAGE_PARSE_SIZE_MISMATCH:
        return "SIZE_MISMATCH";
    case CONFIG_PACKAGE_PARSE_BAD_FIELD:
        return "BAD_FIELD";
    default:
        return "UNKNOWN";
    }
}
