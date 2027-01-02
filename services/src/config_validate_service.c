/**
 * @file
 * @brief Implementation of configuration validation: semantic candidate
 * validation, plus a hand-rolled recursive-descent JSON reader
 * (`config_json_reader_t` and the `config_json_*` family below) that
 * decodes the public configuration export/import JSON schema.
 *
 * Responsibilities:
 * - `config_validate_service_validate_candidate()` — semantic gate for any
 *   `device_profile_config_t` (timezone, ports, network, per-channel driver/
 *   resource-claim checks). See `services/config_validate_service.h`.
 * - JSON parsing: a minimal, allocation-free, single-pass reader over a
 *   caller-owned byte range (`config_json_reader_t::cursor`/`end`). Every
 *   `config_json_reader_*`/`config_json_expect_*`/`config_json_parse_*`
 *   function returns a `config_validate_service_result_t` and advances
 *   `cursor` only on success; on the first error the whole parse aborts and
 *   propagates that result up to
 *   `config_validate_service_parse_json_payload()`.
 * - Binary payload validation: decodes via the `schema_version`-keyed
 *   `config_compat_decode_versioned()` (schema/version migration; rejects an
 *   unrecognized `schema_version` outright) then re-uses the same semantic
 *   gate. The JSON `schemaVersion` field is checked against the same
 *   migration table via `config_compat_schema_version_is_supported()`.
 *
 * Ownership: no persistent state; the JSON reader borrows the caller's
 * payload buffer and never copies it except into caller-supplied
 * `device_profile_config_t`/string-field output buffers.
 *
 * Concurrency: no internal synchronization; pure functions over
 * caller-provided memory (with the caveat noted on
 * `config_validate_service_validate_imported()` regarding the shared
 * `config_import_service` session).
 */
#include <services/config_validate_service.h>
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_profile.h"
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
#include "drivers/modbus_rtu_channel_driver.h"
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
#include "drivers/modbus_tcp_channel_driver.h"
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_MODBUS_RTU
#include "services/config_export_service.h"
#endif

#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <services/config_import_service.h>
#include <services/config_wire.h>
#include <services/driver_catalog.h>
#include <services/config_compat.h>
#include <services/telemetry_channel.h>

#define CONFIG_VALIDATE_MIN_WATCHDOG_TIMEOUT_MS 1000u

/**
 * @brief Cursor-based state for the single-pass JSON reader.
 *
 * `cursor`/`end` bound the remaining unparsed input (never reallocated,
 * never copied). `message`/`message_size` are an optional caller-provided
 * sink that `config_json_reader_fail()` writes a human-readable parse-error
 * description into. Owned entirely by the calling parse function; not
 * shared across threads.
 */
typedef struct
{
    const char *cursor;
    const char *end;
    char *message;
    size_t message_size;
    bool require_full_profile;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    computed_table_t *table;
#endif
} config_json_reader_t;

/**
 * @brief Fills @p report from the given validation outcome.
 * @param report Destination; no-op if NULL. Zeroed first, then populated
 * (`valid` is derived as `result == CONFIG_VALIDATE_RESULT_OK`).
 * @param message Optional human-readable message, truncated to fit
 * `report->message`.
 */
static void config_validate_service_set_report(config_validate_service_report_t *report,
                                               config_validate_service_result_t result,
                                               uint32_t schema_version,
                                               uint32_t payload_size,
                                               uint32_t payload_crc32,
                                               const char *message)
{
    if (report == NULL)
    {
        return;
    }

    memset(report, 0, sizeof(*report));
    report->valid = (result == CONFIG_VALIDATE_RESULT_OK);
    report->result = result;
    report->schema_version = schema_version;
    report->payload_size = payload_size;
    report->payload_crc32 = payload_crc32;
    if (message != NULL)
    {
        (void)snprintf(report->message, sizeof(report->message), "%s", message);
        report->message[sizeof(report->message) - 1u] = '\0';
    }
}

/**
 * @brief `vsnprintf`-based formatter that always leaves @p buffer
 * NUL-terminated, used to build `config_validate_service_validate_candidate()`
 * rejection messages.
 * @note No-op if @p buffer is NULL, @p buffer_size is 0, or @p format is
 * NULL.
 */
static void config_validate_service_set_message(char *buffer, size_t buffer_size, const char *format, ...)
{
    va_list args;

    if (buffer == NULL || buffer_size == 0u || format == NULL)
    {
        return;
    }

    va_start(args, format);
    (void)vsnprintf(buffer, buffer_size, format, args);
    va_end(args);
    buffer[buffer_size - 1u] = '\0';
}

/**
 * @brief Records a formatted parse-error message on @p reader (if it has a
 * message sink) and returns @p result, so callers can write
 * `return config_json_reader_fail(reader, RESULT, "...", ...);` as a single
 * error-path expression.
 * @return @p result, unconditionally.
 * @note Does not advance `reader->cursor`; purely an error-reporting helper.
 */
static config_validate_service_result_t config_json_reader_fail(config_json_reader_t *reader,
                                                                config_validate_service_result_t result,
                                                                const char *format,
                                                                ...)
{
    va_list args;

    if (reader != NULL && reader->message != NULL && reader->message_size > 0u && format != NULL)
    {
        va_start(args, format);
        (void)vsnprintf(reader->message, reader->message_size, format, args);
        va_end(args);
        reader->message[reader->message_size - 1u] = '\0';
    }

    return result;
}

static bool config_validate_service_ipv4_is_zero(const uint8_t address[4])
{
    return address == NULL ||
           (address[0] == 0u && address[1] == 0u && address[2] == 0u && address[3] == 0u);
}

static bool config_validate_service_channel_ids_equal(const config_channel_definition_t *lhs,
                                                      const config_channel_definition_t *rhs)
{
    return lhs != NULL && rhs != NULL && lhs->id[0] != '\0' && rhs->id[0] != '\0' &&
           strncmp(lhs->id, rhs->id, sizeof(lhs->id)) == 0;
}

/**
 * @brief Sniffs whether an import payload is the public JSON schema (vs.
 * the opaque binary schema) by checking the first non-whitespace byte.
 * @return true if the first non-whitespace byte is `'{'`; false for an
 * all-whitespace/empty payload, a binary payload, or NULL @p payload.
 * @note This is the sole format-detection mechanism used by
 * `config_validate_service_validate_imported()` — there is no explicit
 * format tag on the import payload itself.
 */
static bool config_validate_service_detect_json_payload(const uint8_t *payload, size_t payload_size)
{
    size_t index = 0u;

    if (payload == NULL)
    {
        return false;
    }

    while (index < payload_size)
    {
        if (!isspace((unsigned char)payload[index]))
        {
            return payload[index] == (uint8_t)'{';
        }
        ++index;
    }

    return false;
}

/** @brief Advances `reader->cursor` past any run of whitespace (isspace). No-op if @p reader is NULL. */
static void config_json_reader_skip_whitespace(config_json_reader_t *reader)
{
    if (reader == NULL)
    {
        return;
    }

    while (reader->cursor < reader->end && isspace((unsigned char)*reader->cursor))
    {
        ++reader->cursor;
    }
}

/**
 * @brief Skips leading whitespace, then consumes @p expected if it is the
 * next character.
 * @return true and advances `reader->cursor` past @p expected if matched;
 * false (cursor unchanged past the whitespace skip) otherwise.
 */
static bool config_json_reader_consume_char(config_json_reader_t *reader, char expected)
{
    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || reader->cursor >= reader->end || *reader->cursor != expected)
    {
        return false;
    }

    ++reader->cursor;
    return true;
}

/**
 * @brief Like `config_json_reader_consume_char()`, but returns a
 * `config_validate_service_result_t` and records a parse-error message
 * naming @p context on mismatch.
 * @return `CONFIG_VALIDATE_RESULT_OK` on match;
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` otherwise.
 */
static config_validate_service_result_t config_json_reader_expect_char(config_json_reader_t *reader,
                                                                       char expected,
                                                                       const char *context)
{
    if (config_json_reader_consume_char(reader, expected))
    {
        return CONFIG_VALIDATE_RESULT_OK;
    }

    return config_json_reader_fail(reader,
                                   CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                   "expected '%c' while parsing %s",
                                   expected,
                                   context != NULL ? context : "json");
}

static bool config_json_reader_is_value_delimiter(char ch)
{
    return ch == '\0' || ch == ',' || ch == '}' || ch == ']' || isspace((unsigned char)ch);
}

static bool read_escape(config_json_reader_t *reader, char *out)
{
    if (reader->cursor >= reader->end)
        return false;
    const char ch = *reader->cursor++;
    switch (ch)
    {
        case '"': case '\\': case '/': *out = ch; break;
        case 'b': *out = '\b'; break;
        case 'f': *out = '\f'; break;
        case 'n': *out = '\n'; break;
        case 'r': *out = '\r'; break;
        case 't': *out = '\t'; break;
        default: return false;
    }
    return true;
}

/**
 * @brief Parses one JSON string literal (with `\"\\/bfnrt` escapes; no
 * `\uXXXX` escape support) starting at the next non-whitespace character.
 *
 * @param buffer Destination for the decoded string, NUL-terminated;
 * optional (may be NULL to only advance the cursor / validate syntax).
 * @param buffer_size Capacity of @p buffer; ignored if @p buffer is NULL.
 * @param out_overflow Set to true if the decoded string was longer than
 * @p buffer_size - 1 (in which case @p buffer holds a truncated,
 * NUL-terminated prefix); optional (may be NULL).
 * @return `CONFIG_VALIDATE_RESULT_OK` on a syntactically valid string
 * (regardless of overflow — the caller decides whether overflow is fatal,
 * see `config_json_reader_parse_string_field()`); an error result for a
 * missing opening quote, unterminated string, unterminated escape, or
 * unsupported escape character (`\uXXXX` is rejected, not decoded).
 */
static config_validate_service_result_t config_json_reader_parse_string(config_json_reader_t *reader,
                                                                        char *buffer,
                                                                        size_t buffer_size,
                                                                        bool *out_overflow)
{
    size_t length = 0u;
    if (buffer == NULL)
        buffer_size = 0u;

    if (out_overflow != NULL)
    {
        *out_overflow = false;
    }

    if (!config_json_reader_consume_char(reader, '"'))
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected string value");
    }

    while (reader->cursor < reader->end)
    {
        char ch = *reader->cursor++;
        if ((unsigned char)ch < 0x20)
            return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "raw control in string");

        if (ch == '"')
        {
            if (buffer_size > 0u)
            {
                buffer[(length < buffer_size) ? length : (buffer_size - 1u)] = '\0';
            }
            return CONFIG_VALIDATE_RESULT_OK;
        }

        if (ch == '\\' && !read_escape(reader, &ch))
            return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "invalid string escape");

        if (buffer_size > 0u)
        {
            if (length + 1u < buffer_size)
            {
                buffer[length] = ch;
            }
            else if (out_overflow != NULL)
            {
                *out_overflow = true;
            }
        }
        ++length;
    }

    return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "unterminated string value");
}

/**
 * @brief Like `config_json_reader_parse_string()`, but treats overflow as a
 * hard error naming @p field_path (used everywhere a fixed-size
 * `device_profile_config_t` string field is being populated).
 * @return `CONFIG_VALIDATE_RESULT_OK` on success; the parse error, or
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` on overflow.
 */
static config_validate_service_result_t config_json_reader_parse_string_field(config_json_reader_t *reader,
                                                                              const char *field_path,
                                                                              char *buffer,
                                                                              size_t buffer_size)
{
    bool overflow = false;
    config_validate_service_result_t result =
        config_json_reader_parse_string(reader, buffer, buffer_size, &overflow);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }
    if (overflow)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                       "%s exceeds the supported string length",
                                       field_path);
    }

    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses the literal JSON tokens `true`/`false`.
 * @return `CONFIG_VALIDATE_RESULT_OK` and advances the cursor past the
 * matched literal; `CONFIG_VALIDATE_RESULT_INVALID_JSON` otherwise.
 */
static config_validate_service_result_t config_json_reader_parse_bool(config_json_reader_t *reader, bool *out_value)
{
    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || out_value == NULL || reader->cursor >= reader->end)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected boolean value");
    }

    if ((size_t)(reader->end - reader->cursor) >= 4u && strncmp(reader->cursor, "true", 4u) == 0)
    {
        reader->cursor += 4;
        *out_value = true;
        return CONFIG_VALIDATE_RESULT_OK;
    }
    if ((size_t)(reader->end - reader->cursor) >= 5u && strncmp(reader->cursor, "false", 5u) == 0)
    {
        reader->cursor += 5;
        *out_value = false;
        return CONFIG_VALIDATE_RESULT_OK;
    }

    return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected boolean value");
}

/**
 * @brief Parses a non-negative decimal integer via `strtoull()`, rejecting a
 * leading `-`, a non-numeric token, or a value exceeding `UINT32_MAX`.
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed value immediately
 * followed by a value delimiter (`,`/`}`/`]`/whitespace/end);
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` otherwise.
 */
static config_validate_service_result_t config_json_reader_parse_u32(config_json_reader_t *reader, uint32_t *out_value)
{
    char *end_ptr = NULL;
    unsigned long long parsed = 0u;

    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || out_value == NULL || reader->cursor >= reader->end ||
        !isdigit((unsigned char)*reader->cursor) ||
        (*reader->cursor == '0' && reader->cursor + 1 < reader->end &&
         isdigit((unsigned char)reader->cursor[1])))
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected uint32 value");
    }

    parsed = strtoull(reader->cursor, &end_ptr, 10);
    if (end_ptr == reader->cursor || end_ptr == NULL || end_ptr > reader->end ||
        !config_json_reader_is_value_delimiter(*end_ptr) || parsed > UINT32_MAX)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected uint32 value");
    }

    reader->cursor = end_ptr;
    *out_value = (uint32_t)parsed;
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses a signed decimal integer via `strtol()`, bounded to
 * `INT16_MIN..INT16_MAX`.
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed, in-range value
 * followed by a value delimiter; `CONFIG_VALIDATE_RESULT_INVALID_JSON`
 * otherwise.
 */
static config_validate_service_result_t config_json_reader_parse_i16(config_json_reader_t *reader, int16_t *out_value)
{
    char *end_ptr = NULL;
    long parsed = 0;

    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || out_value == NULL || reader->cursor >= reader->end)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected int16 value");
    }

    parsed = strtol(reader->cursor, &end_ptr, 10);
    if (end_ptr == reader->cursor || end_ptr == NULL || end_ptr > reader->end ||
        !config_json_reader_is_value_delimiter(*end_ptr) || parsed < INT16_MIN || parsed > INT16_MAX)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected int16 value");
    }

    reader->cursor = end_ptr;
    *out_value = (int16_t)parsed;
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses a signed decimal integer via `strtoll()` (used for
 * `manufactureDateUtc`/`calibrationDateUtc`, epoch seconds).
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed value followed by a
 * value delimiter; `CONFIG_VALIDATE_RESULT_INVALID_JSON` otherwise.
 */
static config_validate_service_result_t config_json_reader_parse_i64(config_json_reader_t *reader, int64_t *out_value)
{
    char *end_ptr = NULL;
    long long parsed = 0;

    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || out_value == NULL || reader->cursor >= reader->end)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected int64 value");
    }

    parsed = strtoll(reader->cursor, &end_ptr, 10);
    if (end_ptr == reader->cursor || end_ptr == NULL || end_ptr > reader->end ||
        !config_json_reader_is_value_delimiter(*end_ptr))
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected int64 value");
    }

    reader->cursor = end_ptr;
    *out_value = (int64_t)parsed;
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses a numeric literal via `strtod()`, rejecting non-finite
 * results (NaN/Inf).
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed finite value followed
 * by a value delimiter; `CONFIG_VALIDATE_RESULT_INVALID_JSON` otherwise.
 */
static config_validate_service_result_t config_json_reader_parse_double(config_json_reader_t *reader, double *out_value)
{
    char *end_ptr = NULL;
    double parsed = 0.0;

    config_json_reader_skip_whitespace(reader);
    if (reader == NULL || out_value == NULL || reader->cursor >= reader->end)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected numeric value");
    }

    parsed = strtod(reader->cursor, &end_ptr);
    if (end_ptr == reader->cursor || end_ptr == NULL || end_ptr > reader->end ||
        !config_json_reader_is_value_delimiter(*end_ptr) || !isfinite(parsed))
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "expected finite numeric value");
    }

    reader->cursor = end_ptr;
    *out_value = parsed;
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses a JSON string key and the following `:`, requiring it to
 * exactly match @p expected_key.
 * @return `CONFIG_VALIDATE_RESULT_OK` on a matching key+colon;
 * `CONFIG_VALIDATE_RESULT_MISSING_FIELD` if the key text doesn't match (or
 * overflowed the internal 32-byte key buffer); the string/char parse error
 * otherwise.
 * @note This parser requires object keys in each JSON object to appear in
 * exactly the order the corresponding `config_json_parse_*_object()`
 * function expects — it is not a general unordered-object parser.
 */
static config_validate_service_result_t config_json_reader_expect_key(config_json_reader_t *reader,
                                                                      const char *expected_key,
                                                                      const char *context)
{
    char key[32] = {0};
    bool overflow = false;
    config_validate_service_result_t result =
        config_json_reader_parse_string(reader, key, sizeof(key), &overflow);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }
    if (overflow || strcmp(key, expected_key) != 0)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_MISSING_FIELD,
                                       "missing %s",
                                       context != NULL ? context : expected_key);
    }

    return config_json_reader_expect_char(reader, ':', context);
}

/**
 * @brief Consumes a leading `,` (unless @p first) then the named key+colon.
 * @param first true for the first field of an object (no leading comma
 * expected); false for every subsequent field.
 * @return As `config_json_reader_expect_key()`, or the comma-parse error.
 */
static config_validate_service_result_t config_json_expect_separator_and_key(config_json_reader_t *reader,
                                                                             bool first,
                                                                             const char *key,
                                                                             const char *context)
{
    config_validate_service_result_t result;

    if (!first)
    {
        result = config_json_reader_expect_char(reader, ',', context);
        if (result != CONFIG_VALIDATE_RESULT_OK)
        {
            return result;
        }
    }

    return config_json_reader_expect_key(reader, key, context);
}

/*
 * The config_json_expect_named_*() family below is a thin, uniform
 * composition: consume separator+key (config_json_expect_separator_and_key)
 * then parse the named value with the matching config_json_reader_parse_*()
 * function. `first` suppresses the leading comma for an object's first
 * field; `field_path` is used only for error messages (e.g. "device.model")
 * and, for the string variant, to name the field on overflow.
 */

/** @brief Named-field variant of `config_json_reader_parse_string_field()`. */
static config_validate_service_result_t config_json_expect_named_string(config_json_reader_t *reader,
                                                                        bool first,
                                                                        const char *key,
                                                                        const char *field_path,
                                                                        char *buffer,
                                                                        size_t buffer_size)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_string_field(reader, field_path, buffer, buffer_size);
}

/** @brief Named-field variant of `config_json_reader_parse_bool()`. */
static config_validate_service_result_t config_json_expect_named_bool(config_json_reader_t *reader,
                                                                      bool first,
                                                                      const char *key,
                                                                      const char *field_path,
                                                                      bool *out_value)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_bool(reader, out_value);
}

/** @brief Named-field variant of `config_json_reader_parse_u32()`. */
static config_validate_service_result_t config_json_expect_named_u32(config_json_reader_t *reader,
                                                                     bool first,
                                                                     const char *key,
                                                                     const char *field_path,
                                                                     uint32_t *out_value)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_u32(reader, out_value);
}

/** @brief Named-field variant of `config_json_reader_parse_i16()`. */
static config_validate_service_result_t config_json_expect_named_i16(config_json_reader_t *reader,
                                                                     bool first,
                                                                     const char *key,
                                                                     const char *field_path,
                                                                     int16_t *out_value)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_i16(reader, out_value);
}

/** @brief Named-field variant of `config_json_reader_parse_i64()`. */
static config_validate_service_result_t config_json_expect_named_i64(config_json_reader_t *reader,
                                                                     bool first,
                                                                     const char *key,
                                                                     const char *field_path,
                                                                     int64_t *out_value)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_i64(reader, out_value);
}

/** @brief Named-field variant of `config_json_reader_parse_double()`. */
static config_validate_service_result_t config_json_expect_named_double(config_json_reader_t *reader,
                                                                        bool first,
                                                                        const char *key,
                                                                        const char *field_path,
                                                                        double *out_value)
{
    config_validate_service_result_t result =
        config_json_expect_separator_and_key(reader, first, key, field_path);

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    return config_json_reader_parse_double(reader, out_value);
}

/**
 * @brief Parses a named JSON string field as a dotted-quad IPv4 address
 * (`"a.b.c.d"`, each octet 0-255) into @p address.
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed address;
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` on wrong format or an out-of-range
 * octet; propagates the underlying string-field parse error otherwise.
 */
static config_validate_service_result_t config_json_parse_ipv4_field(config_json_reader_t *reader,
                                                                     bool first,
                                                                     const char *key,
                                                                     const char *field_path,
                                                                     uint8_t address[4])
{
    char text[24] = {0};
    unsigned int octets[4] = {0};
    config_validate_service_result_t result =
        config_json_expect_named_string(reader, first, key, field_path, text, sizeof(text));

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    if (sscanf(text, "%u.%u.%u.%u", &octets[0], &octets[1], &octets[2], &octets[3]) != 4)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                       "%s must be an IPv4 string",
                                       field_path);
    }

    for (size_t index = 0u; index < 4u; ++index)
    {
        if (octets[index] > 255u)
        {
            return config_json_reader_fail(reader,
                                           CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                           "%s contains an out of range IPv4 octet",
                                           field_path);
        }
        address[index] = (uint8_t)octets[index];
    }

    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses a named JSON string field as a colon-separated MAC address
 * (`"XX:XX:XX:XX:XX:XX"`, hex octets) into @p mac.
 * @return `CONFIG_VALIDATE_RESULT_OK` on a well-formed address;
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` on wrong format or an out-of-range
 * byte; propagates the underlying string-field parse error otherwise.
 */
static config_validate_service_result_t config_json_parse_mac_field(config_json_reader_t *reader,
                                                                    bool first,
                                                                    const char *key,
                                                                    const char *field_path,
                                                                    uint8_t mac[6])
{
    char text[24] = {0};
    unsigned int bytes[6] = {0};
    config_validate_service_result_t result =
        config_json_expect_named_string(reader, first, key, field_path, text, sizeof(text));

    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    if (sscanf(text,
               "%2x:%2x:%2x:%2x:%2x:%2x",
               &bytes[0],
               &bytes[1],
               &bytes[2],
               &bytes[3],
               &bytes[4],
               &bytes[5]) != 6)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                       "%s must be a MAC address string",
                                       field_path);
    }

    for (size_t index = 0u; index < 6u; ++index)
    {
        if (bytes[index] > 255u)
        {
            return config_json_reader_fail(reader,
                                           CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                           "%s contains an out of range byte",
                                           field_path);
        }
        mac[index] = (uint8_t)bytes[index];
    }

    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t parse_device_identity(config_json_reader_t *reader,
                                                                device_profile_config_t *candidate)
{
    config_validate_service_result_t result;
    result = config_json_expect_named_string(reader, true, "manufacturer", "device.manufacturer", candidate->manufacturer, sizeof(candidate->manufacturer));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "model", "device.model", candidate->model, sizeof(candidate->model));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "deviceName", "device.deviceName", candidate->device_name, sizeof(candidate->device_name));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "opcuaHostname", "device.opcuaHostname", candidate->opcua_hostname, sizeof(candidate->opcua_hostname));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "serialNumber", "device.serialNumber", candidate->serial_number, sizeof(candidate->serial_number));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "productInstanceUri", "device.productInstanceUri", candidate->product_instance_uri, sizeof(candidate->product_instance_uri));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "assetId", "device.assetId", candidate->asset_id, sizeof(candidate->asset_id));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "hwRevision", "device.hwRevision", candidate->hw_revision, sizeof(candidate->hw_revision));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "fwRevision", "device.fwRevision", candidate->fw_revision, sizeof(candidate->fw_revision));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "buildTime", "device.buildTime", candidate->build_time, sizeof(candidate->build_time));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "gitHash", "device.gitHash", candidate->git_hash, sizeof(candidate->git_hash));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses the `"device": { ... }` object into @p candidate's identity
 * fields, in the fixed key order the public JSON schema requires
 * (manufacturer, model, deviceName, opcuaHostname, serialNumber,
 * productInstanceUri, assetId, hwRevision, fwRevision, buildTime, gitHash,
 * location, assetClass, manufactureDateUtc, calibrationDateUtc, then an
 * optional trailing `hierarchicalLocationPath`/`operationalLocationPath`
 * pair for schemas that include the v0.4.3 location-path fields).
 * @return `CONFIG_VALIDATE_RESULT_OK` on success; the first field's parse
 * error otherwise. `fw_revision`/`build_time`/`git_hash` are decoded here
 * but are later overwritten by `config_service_apply_runtime_identity()`
 * during normalization.
 */
static config_validate_service_result_t config_json_parse_device_object(config_json_reader_t *reader,
                                                                        device_profile_config_t *candidate)
{
    config_validate_service_result_t result;

    result = config_json_reader_expect_char(reader, '{', "device object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_device_identity(reader, candidate);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "location", "device.location", candidate->location, sizeof(candidate->location));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "assetClass", "device.assetClass", candidate->asset_class, sizeof(candidate->asset_class));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_i64(reader, false, "manufactureDateUtc", "device.manufactureDateUtc", &candidate->manufacture_date_utc);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_i64(reader, false, "calibrationDateUtc", "device.calibrationDateUtc", &candidate->calibration_date_utc);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;

    config_json_reader_skip_whitespace(reader);
    if (config_json_reader_consume_char(reader, ','))
    {
        result = config_json_reader_expect_key(reader,
                                               "hierarchicalLocationPath",
                                               "device.hierarchicalLocationPath");
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_reader_parse_string_field(reader,
                                                       "device.hierarchicalLocationPath",
                                                       candidate->hierarchical_location_path,
                                                       sizeof(candidate->hierarchical_location_path));
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_expect_named_string(reader,
                                                 false,
                                                 "operationalLocationPath",
                                                 "device.operationalLocationPath",
                                                 candidate->operational_location_path,
                                                 sizeof(candidate->operational_location_path));
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    }
    else if (reader->require_full_profile)
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_MISSING_FIELD, "device location paths required");
    return config_json_reader_expect_char(reader, '}', "device object");
}

/**
 * @brief Parses the `"network": { ... }` object: `mode` (`"dhcp"`/
 * `"static"` only), `mac`, `staticIp`, `staticNetmask`, `staticGateway`,
 * `staticDns`, in that fixed key order.
 * @return `CONFIG_VALIDATE_RESULT_OK` on success;
 * `CONFIG_VALIDATE_RESULT_INVALID_JSON` for an unrecognized `mode` string;
 * the first field's parse error otherwise.
 */
static config_validate_service_result_t config_json_parse_network_object(config_json_reader_t *reader,
                                                                         device_profile_config_t *candidate)
{
    char mode[16] = {0};
    config_validate_service_result_t result;

    result = config_json_reader_expect_char(reader, '{', "network object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, true, "mode", "network.mode", mode, sizeof(mode));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (strcmp(mode, "dhcp") == 0)
    {
        candidate->network_mode = NETWORK_MODE_DHCP;
    }
    else if (strcmp(mode, "static") == 0)
    {
        candidate->network_mode = NETWORK_MODE_STATIC;
    }
    else
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "network.mode must be dhcp or static");
    }
    result = config_json_parse_mac_field(reader, false, "mac", "network.mac", candidate->mac);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_parse_ipv4_field(reader, false, "staticIp", "network.staticIp", candidate->static_ip);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_parse_ipv4_field(reader, false, "staticNetmask", "network.staticNetmask", candidate->static_netmask);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_parse_ipv4_field(reader, false, "staticGateway", "network.staticGateway", candidate->static_gateway);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_parse_ipv4_field(reader, false, "staticDns", "network.staticDns", candidate->static_dns);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return config_json_reader_expect_char(reader, '}', "network object");
}

/** @brief Parses the `"time": { ntpServer, timezoneOffsetMinutes }` object. */
static config_validate_service_result_t config_json_parse_time_object(config_json_reader_t *reader,
                                                                      device_profile_config_t *candidate)
{
    config_validate_service_result_t result;

    result = config_json_reader_expect_char(reader, '{', "time object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, true, "ntpServer", "time.ntpServer", candidate->ntp_server, sizeof(candidate->ntp_server));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_i16(reader, false, "timezoneOffsetMinutes", "time.timezoneOffsetMinutes", &candidate->timezone_offset_minutes);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return config_json_reader_expect_char(reader, '}', "time object");
}

/** @brief Parses the `"mqtt": { enabled, useJson, brokerUrl, topicRoot }` object. */
static config_validate_service_result_t config_json_parse_mqtt_object(config_json_reader_t *reader,
                                                                      device_profile_config_t *candidate)
{
    config_validate_service_result_t result;

    result = config_json_reader_expect_char(reader, '{', "mqtt object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_bool(reader, true, "enabled", "mqtt.enabled", &candidate->enable_mqtt_pubsub);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_bool(reader, false, "useJson", "mqtt.useJson", &candidate->mqtt_pubsub_use_json);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "brokerUrl", "mqtt.brokerUrl", candidate->mqtt_broker_url, sizeof(candidate->mqtt_broker_url));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (config_validate_service_url_has_credentials(candidate->mqtt_broker_url))
    {
        /* v0.6.1 D6: credentials would be persisted and exported verbatim. */
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_CREDENTIALS_IN_URL,
                                       "mqtt.brokerUrl must not contain credentials");
    }
    result = config_json_expect_named_string(reader, false, "topicRoot", "mqtt.topicRoot", candidate->mqtt_topic_root, sizeof(candidate->mqtt_topic_root));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return config_json_reader_expect_char(reader, '}', "mqtt object");
}

/** @brief Parses the `"diagnostics": { enableHeapDiagnostics, enableTaskDiagnostics, watchdogTimeoutMs }` object. */
static config_validate_service_result_t config_json_parse_diagnostics_object(config_json_reader_t *reader,
                                                                             device_profile_config_t *candidate)
{
    config_validate_service_result_t result;

    result = config_json_reader_expect_char(reader, '{', "diagnostics object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_bool(reader, true, "enableHeapDiagnostics", "diagnostics.enableHeapDiagnostics", &candidate->enable_heap_diagnostics);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_bool(reader, false, "enableTaskDiagnostics", "diagnostics.enableTaskDiagnostics", &candidate->enable_task_diagnostics);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, false, "watchdogTimeoutMs", "diagnostics.watchdogTimeoutMs", &candidate->watchdog_timeout_ms);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return config_json_reader_expect_char(reader, '}', "diagnostics object");
}

/**
 * @brief Parses the `"opcua": { port, enableAlarmAckMethod }` object.
 * @return `CONFIG_VALIDATE_RESULT_INVALID_JSON` if `port` exceeds
 * `UINT16_MAX`; otherwise as the field parses.
 */
static config_validate_service_result_t config_json_parse_opcua_object(config_json_reader_t *reader,
                                                                       device_profile_config_t *candidate)
{
    config_validate_service_result_t result;
    uint32_t port = 0u;

    result = config_json_reader_expect_char(reader, '{', "opcua object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, true, "port", "opcua.port", &port);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (port > UINT16_MAX)
    {
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "opcua.port is out of range");
    }
    candidate->opcua_port = (uint16_t)port;
    result = config_json_expect_named_bool(reader, false, "enableAlarmAckMethod", "opcua.enableAlarmAckMethod", &candidate->enable_alarm_ack_method);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return config_json_reader_expect_char(reader, '}', "opcua object");
}

static config_validate_service_result_t parse_channel_byte(config_json_reader_t *reader,
                                                            const char *key, const char *path, uint8_t *out)
{
    uint32_t value = 0u;
    config_validate_service_result_t result = config_json_expect_named_u32(reader, false, key, path, &value);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (value > UINT8_MAX)
        return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "%s is out of range", path);
    *out = (uint8_t)value;
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t parse_channel_metadata(config_json_reader_t *reader,
    config_channel_definition_t *channel)
{
    config_validate_service_result_t result;
    bool parsed_bool = false;
    result = config_json_expect_named_string(reader, false, "id", "channels[].id", channel->id, sizeof(channel->id));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "name", "channels[].name", channel->name, sizeof(channel->name));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "description", "channels[].description", channel->description, sizeof(channel->description));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_string(reader, false, "unit", "channels[].unit", channel->unit, sizeof(channel->unit));
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, false, "flags", "channels[].flags", &channel->flags);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "minimum", "channels[].minimum", &channel->minimum);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "maximum", "channels[].maximum", &channel->maximum);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_bool(reader, false, "hasMinimum", "channels[].hasMinimum", &parsed_bool);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    channel->has_minimum = parsed_bool ? 1u : 0u;
    result = config_json_expect_named_bool(reader, false, "hasMaximum", "channels[].hasMaximum", &parsed_bool);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    channel->has_maximum = parsed_bool ? 1u : 0u;
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t parse_channel_settings(config_json_reader_t *reader,
    config_channel_definition_t *channel)
{
    config_validate_service_result_t result;
    result = config_json_expect_named_bool(reader, false, "enabled", "channels[].enabled", &channel->settings.enabled);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, false, "samplePeriodMs", "channels[].samplePeriodMs", &channel->settings.sample_period_ms);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, false, "publishPeriodMs", "channels[].publishPeriodMs", &channel->settings.publish_period_ms);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, false, "historyIntervalMs", "channels[].historyIntervalMs", &channel->settings.history_interval_ms);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "scale", "channels[].scale", &channel->settings.scale);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "offset", "channels[].offset", &channel->settings.offset);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "warningThreshold", "channels[].warningThreshold", &channel->settings.warning_threshold);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_double(reader, false, "criticalThreshold", "channels[].criticalThreshold", &channel->settings.critical_threshold);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t parse_channel_alarm_fields(config_json_reader_t *reader,
    config_channel_definition_t *channel)
{
    config_validate_service_result_t result;
    /* v0.4.0-v0.4.2 JSON export has no lower alarm tuning suffix.  Preserve
     * high-only behavior for that public schema by mapping its omission to
     * the same finite sentinel used by the binary compatibility decoder.
     * Once a suffix begins, all four v0.4.3 fields are mandatory and ordered
     * exactly as the exporter writes them. */
    config_json_reader_skip_whitespace(reader);
    if (reader->cursor < reader->end && *reader->cursor != '}')
    {
        result = config_json_expect_named_double(reader, false, "lowThreshold", "channels[].lowThreshold", &channel->settings.low_threshold);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_expect_named_double(reader, false, "lowLowThreshold", "channels[].lowLowThreshold", &channel->settings.low_low_threshold);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_expect_named_double(reader, false, "alarmHysteresis", "channels[].alarmHysteresis", &channel->settings.alarm_hysteresis);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_expect_named_u32(reader, false, "alarmDebounceMs", "channels[].alarmDebounceMs", &channel->settings.alarm_debounce_ms);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    }
    else
    {
        if (reader->require_full_profile)
            return config_json_reader_fail(reader, CONFIG_VALIDATE_RESULT_MISSING_FIELD, "channel alarm fields required");
        channel->settings.low_threshold = DBL_MAX;
        channel->settings.low_low_threshold = DBL_MAX;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Parses one element of the `"channels": [ ... ]` array into
 * @p out_channel.
 *
 * Field order: `slot` (must equal @p expected_slot — the array must be
 * densely, sequentially indexed, not sparse/reordered), `inUse`, `kind`,
 * `valueType`, `driverId`, `sourceIndex`, `sourceFlags`, `id`, `name`,
 * `description`, `unit`, `flags`, `minimum`, `maximum`, `hasMinimum`,
 * `hasMaximum`, `enabled`, `samplePeriodMs`, `publishPeriodMs`,
 * `historyIntervalMs`, `scale`, `offset`, `warningThreshold`,
 * `criticalThreshold`, then optionally `lowThreshold`, `lowLowThreshold`,
 * `alarmHysteresis`, `alarmDebounceMs` as a group.
 *
 * The v0.4.3 lower-alarm fields are backward-compatible: if the object ends
 * (next non-whitespace char is `}`) right after `criticalThreshold`, this
 * is a pre-v0.4.3 export and `low_threshold`/`low_low_threshold` are set to
 * the `DBL_MAX` "disabled" sentinel (matching `config_compat`'s binary
 * migration behavior); otherwise all four trailing fields are mandatory.
 *
 * @param expected_slot Zero-based slot index this element must declare via
 * its own `"slot"` field.
 * @param out_channel Filled with the parsed channel definition only on
 * success (a local scratch copy is built first, so a failed parse never
 * partially overwrites the caller's storage).
 * @return `CONFIG_VALIDATE_RESULT_OK` on success;
 * `CONFIG_VALIDATE_RESULT_INVALID_CHANNEL` if `slot` doesn't match
 * @p expected_slot; `CONFIG_VALIDATE_RESULT_INVALID_JSON` for an
 * out-of-range `kind`/`valueType`/`driverId`/`sourceIndex`/`sourceFlags`;
 * the first field's parse error otherwise.
 */
static config_validate_service_result_t config_json_parse_channel_object(config_json_reader_t *reader,
                                                                         size_t expected_slot,
                                                                         config_channel_definition_t *out_channel)
{
    config_channel_definition_t channel = {0};
    config_validate_service_result_t result;
    uint32_t slot = 0u;
    bool parsed_bool = false;

    result = config_json_reader_expect_char(reader, '{', "channel object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(reader, true, "slot", "channels[].slot", &slot);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (slot != expected_slot)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_CHANNEL,
                                       "expected channels[%lu] but received slot %lu",
                                       (unsigned long)expected_slot,
                                       (unsigned long)slot);
    }
    result = config_json_expect_named_bool(reader, false, "inUse", "channels[].inUse", &parsed_bool);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    channel.in_use = parsed_bool ? 1u : 0u;
    result = parse_channel_byte(reader, "kind", "channels[].kind", &channel.kind);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_byte(reader, "valueType", "channels[].valueType", &channel.value_type);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_byte(reader, "driverId", "channels[].driverId", &channel.driver_id);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_byte(reader, "sourceIndex", "channels[].sourceIndex", &channel.source_index);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_byte(reader, "sourceFlags", "channels[].sourceFlags", &channel.source_flags);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_metadata(reader, &channel);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_settings(reader, &channel);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_channel_alarm_fields(reader, &channel);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_reader_expect_char(reader, '}', "channel object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;

    *out_channel = channel;
    return CONFIG_VALIDATE_RESULT_OK;
}

#if FIRMWARE_ENABLE_MODBUS_RTU
static config_validate_service_result_t parse_rtu(config_json_reader_t *r, modbus_rtu_config_t *bus)
{
    static const char *const keys[] = {"index", "slave", "function", "address", "type",
                                       "width", "byteOrder", "wordOrder"};
    uint32_t values[8];
    unsigned next = 0;
    config_validate_service_result_t result;
#define REQUIRE_JSON(call) do { result = (call); if (result != CONFIG_VALIDATE_RESULT_OK) return result; } while (0)
    if (!config_json_reader_consume_char(r, ','))
        return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_MISSING_FIELD, "modbusRtu required");
    REQUIRE_JSON(config_json_reader_expect_key(r, "modbusRtu", "modbusRtu"));
    REQUIRE_JSON(config_json_reader_expect_char(r, '{', "modbusRtu"));
    REQUIRE_JSON(config_json_expect_named_u32(r, true, "baud", "baud", &bus->baud));
    REQUIRE_JSON(config_json_expect_named_u32(r, false, "parity", "parity", &values[0]));
    REQUIRE_JSON(config_json_expect_named_u32(r, false, "stopBits", "stopBits", &values[1]));
    if (values[0] > 2 || values[1] > 2 || !bus->baud)
        return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "invalid modbusRtu serial parameters");
    bus->parity = (uint8_t)values[0];
    bus->stops = (uint8_t)values[1];
    REQUIRE_JSON(config_json_expect_separator_and_key(r, false, "mappings", "mappings"));
    REQUIRE_JSON(config_json_reader_expect_char(r, '[', "mappings"));
    do
    {
        REQUIRE_JSON(config_json_reader_expect_char(r, '{', "mapping"));
        for (unsigned j = 0; j < 8; ++j)
        {
            REQUIRE_JSON(config_json_expect_named_u32(r, j == 0, keys[j], keys[j], &values[j]));
            if (values[j] > (j == 3 ? UINT16_MAX : UINT8_MAX))
                return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "mapping %s overflow", keys[j]);
        }
        REQUIRE_JSON(config_json_reader_expect_char(r, '}', "mapping"));
        const unsigned i = values[0];
        if (i < next || i >= MODBUS_RTU_POINTS)
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "invalid mapping index %u", i);
        if (!values[1])
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "mapping %u has slave zero", i);
        bus->points[i] = (modbus_rtu_mapping_t){
            .slave = values[1], .function = values[2], .address = values[3], .type = values[4],
            .width = values[5], .byte_order = values[6], .word_order = values[7]};
        next = i + 1;
    } while (config_json_reader_consume_char(r, ','));
    REQUIRE_JSON(config_json_reader_expect_char(r, ']', "mappings"));
#undef REQUIRE_JSON
    return config_json_reader_expect_char(r, '}', "modbusRtu");
}
#endif

#if FIRMWARE_ENABLE_MODBUS_TCP
static bool parse_octets(const char *text, uint8_t ip[4])
{
    for (unsigned i = 0; i < 4; ++i)
    {
        if (*text < '0' || *text > '9' || (*text == '0' && isdigit((unsigned char)text[1])))
            return false;
        unsigned value = 0;
        do
        {
            value = value * 10 + (*text++ - '0');
            if (value > 255)
                return false;
        } while (isdigit((unsigned char)*text));
        ip[i] = value;
        if (*text++ != (i == 3 ? 0 : '.'))
            return false;
    }
    return true;
}

#define TCP_FIELD(call) do { result = (call); if (result != CONFIG_VALIDATE_RESULT_OK) return result; } while (0)
static config_validate_service_result_t parse_endpoints(config_json_reader_t *r, mb_config_t *tcp)
{
    config_validate_service_result_t result;
    unsigned next = 0;
    do
    {
        char ip[16];
        uint32_t i, port, unit;
        TCP_FIELD(config_json_reader_expect_char(r, '{', "endpoint"));
        TCP_FIELD(config_json_expect_named_u32(r, true, "index", "index", &i));
        TCP_FIELD(config_json_expect_named_string(r, false, "ipv4", "ipv4", ip, sizeof(ip)));
        TCP_FIELD(config_json_expect_named_u32(r, false, "port", "port", &port));
        TCP_FIELD(config_json_expect_named_u32(r, false, "unit", "unit", &unit));
        TCP_FIELD(config_json_reader_expect_char(r, '}', "endpoint"));
        if (i < next || i >= MB_PEERS)
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "invalid endpoint index");
        if (!port || port > UINT16_MAX || unit > UINT8_MAX || !parse_octets(ip, tcp->devices[i].ip))
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "invalid TCP endpoint");
        tcp->devices[i].port = port;
        tcp->devices[i].unit = unit;
        next = i + 1;
    } while (config_json_reader_consume_char(r, ','));
    return config_json_reader_expect_char(r, ']', "endpoints");
}

static config_validate_service_result_t parse_tcp_mappings(config_json_reader_t *r, mb_config_t *tcp)
{
    static const char *const keys[] = {"index", "endpoint", "function", "address", "type",
                                       "width", "byteOrder", "wordOrder"};
    config_validate_service_result_t result;
    unsigned next = 0;
    do
    {
        uint32_t v[8];
        TCP_FIELD(config_json_reader_expect_char(r, '{', "mapping"));
        for (unsigned j = 0; j < 8; ++j)
        {
            TCP_FIELD(config_json_expect_named_u32(r, j == 0, keys[j], keys[j], &v[j]));
            if (v[j] > (j == 3 ? UINT16_MAX : UINT8_MAX))
                return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "TCP mapping overflow");
        }
        TCP_FIELD(config_json_reader_expect_char(r, '}', "mapping"));
        if (v[0] < next || v[0] >= MB_POINTS)
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "invalid TCP mapping index");
        if (!v[2])
            return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "missing TCP function");
        tcp->points[v[0]] = (mb_mapping_t){v[3], v[1], v[2], v[4], v[5], v[6], v[7]};
        next = v[0] + 1;
    } while (config_json_reader_consume_char(r, ','));
    return config_json_reader_expect_char(r, ']', "mappings");
}

static config_validate_service_result_t parse_tcp(config_json_reader_t *r, mb_config_t *tcp)
{
    config_validate_service_result_t result;
    TCP_FIELD(config_json_expect_separator_and_key(r, false, "modbusTcp", "modbusTcp"));
    TCP_FIELD(config_json_reader_expect_char(r, '{', "modbusTcp"));
    TCP_FIELD(config_json_reader_expect_key(r, "endpoints", "endpoints"));
    TCP_FIELD(config_json_reader_expect_char(r, '[', "endpoints"));
    TCP_FIELD(parse_endpoints(r, tcp));
    TCP_FIELD(config_json_expect_separator_and_key(r, false, "mappings", "mappings"));
    TCP_FIELD(config_json_reader_expect_char(r, '[', "mappings"));
    TCP_FIELD(parse_tcp_mappings(r, tcp));
    return config_json_reader_expect_char(r, '}', "modbusTcp");
}
#undef TCP_FIELD
#endif

static config_validate_service_result_t parse_adapters(config_json_reader_t *r, device_profile_config_t *cfg,
                                                        uint32_t schema)
{
    (void)r;
    (void)cfg;
    if (schema == CONFIG_STORE_SCHEMA_VERSION_CURRENT)
        return CONFIG_VALIDATE_RESULT_OK;
#if FIRMWARE_ENABLE_MODBUS_RTU
    bool serial = schema == CONFIG_STORE_SCHEMA_VERSION_RTU;
    for (unsigned i = 0; i < PLATFORM_CHANNEL_LIMIT; ++i)
        if (cfg->channels[i].in_use && cfg->channels[i].driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_RTU)
            serial = true;
    if (serial)
    {
        config_validate_service_result_t result = parse_rtu(r, &cfg->modbus_rtu);
        if (result != CONFIG_VALIDATE_RESULT_OK)
            return result;
    }
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (schema == CONFIG_STORE_SCHEMA_VERSION_TCP
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        || (r->table && computed_profile_uses(cfg, CONFIG_CHANNEL_DRIVER_MODBUS_TCP))
#endif
       )
        return parse_tcp(r, &cfg->modbus_tcp);
#endif
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t parse_profile_sections(config_json_reader_t *reader,
                                                                device_profile_config_t *candidate)
{
    static const struct {
        const char *key;
        config_validate_service_result_t (*parse)(config_json_reader_t *, device_profile_config_t *);
    } sections[] = {
        {"device", config_json_parse_device_object},
        {"network", config_json_parse_network_object},
        {"time", config_json_parse_time_object},
        {"mqtt", config_json_parse_mqtt_object},
        {"diagnostics", config_json_parse_diagnostics_object},
        {"opcua", config_json_parse_opcua_object},
    };
    for (size_t i = 0; i < sizeof(sections) / sizeof(sections[0]); ++i)
    {
        config_validate_service_result_t result = config_json_reader_expect_char(reader, ',', "root object");
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = config_json_reader_expect_key(reader, sections[i].key, sections[i].key);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = sections[i].parse(reader, candidate);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t finish_channels(config_json_reader_t *reader, size_t channel_count)
{
    if (channel_count != PLATFORM_CHANNEL_LIMIT &&
        (reader->require_full_profile || channel_count != CONFIG_COMPAT_V040_CHANNEL_LIMIT))
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                       "channels array must contain the current or v0.4.0 slot count");
    }
    return config_json_reader_expect_char(reader, ']', "channels array");
}

static config_validate_service_result_t parse_profile_channels(config_json_reader_t *reader,
                                                                device_profile_config_t *candidate)
{
    config_validate_service_result_t result;
    result = config_json_reader_expect_char(reader, ',', "root object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_reader_expect_key(reader, "channels", "channels");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_reader_expect_char(reader, '[', "channels array");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    size_t channel_count = 0u;
    for (;;)
    {
        config_channel_definition_t overflow_channel = {0};
        config_channel_definition_t *channel = NULL;

        config_json_reader_skip_whitespace(reader);
        if (reader->cursor < reader->end && *reader->cursor == ']')
        {
            break;
        }
        if (channel_count >= PLATFORM_CHANNEL_LIMIT &&
            channel_count >= CONFIG_COMPAT_V040_CHANNEL_LIMIT)
        {
            return config_json_reader_fail(reader,
                                           CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                           "channels array exceeds the supported channel capacity");
        }
        if (channel_count > 0u)
        {
            result = config_json_reader_expect_char(reader, ',', "channels array");
            if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        }
        channel = channel_count < PLATFORM_CHANNEL_LIMIT ?
                      &candidate->channels[channel_count] : &overflow_channel;
        result = config_json_parse_channel_object(reader, channel_count, channel);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        if (channel_count >= PLATFORM_CHANNEL_LIMIT && overflow_channel.in_use != 0u)
        {
            return config_json_reader_fail(reader,
                                           CONFIG_VALIDATE_RESULT_INVALID_CHANNEL,
                                           "legacy channel configuration exceeds the platform channel capacity");
        }
        ++channel_count;
    }
    return finish_channels(reader, channel_count);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#define CHECK_FIELD(expr) do { result = (expr); if (result != CONFIG_VALIDATE_RESULT_OK) return result; } while (0)
static config_validate_service_result_t parse_definition(config_json_reader_t *r, unsigned *next)
{
    config_validate_service_result_t result;
    uint32_t index, op, n;
    CHECK_FIELD(config_json_reader_expect_char(r, '{', "definition"));
    CHECK_FIELD(config_json_expect_named_u32(r, true, "index", "index", &index));
    if (index < *next || index >= COMPUTED_OUTPUT_LIMIT)
        return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_JSON, "invalid definition index");
    *next = index + 1;
    computed_record_t *d = &r->table->records[index];
    CHECK_FIELD(config_json_expect_named_u32(r, false, "op", "op", &op));
    CHECK_FIELD(config_json_expect_named_string(r, false, "x", "x", d->input[0], sizeof(d->input[0])));
    CHECK_FIELD(config_json_expect_named_string(r, false, "y", "y", d->input[1], sizeof(d->input[1])));
    CHECK_FIELD(config_json_expect_named_u32(r, false, "n", "n", &n));
    if (op > UINT8_MAX || n > UINT8_MAX)
        return config_json_reader_fail(r, CONFIG_VALIDATE_RESULT_INVALID_JSON, "definition overflow");
    d->op = op;
    d->arity = op >= COMPUTED_SUM && op <= COMPUTED_MAX ? 2 : 1;
    d->window = n;
    CHECK_FIELD(config_json_expect_named_double(r, false, "a", "a", &d->a));
    CHECK_FIELD(config_json_expect_named_double(r, false, "b", "b", &d->b));
    return config_json_reader_expect_char(r, '}', "definition");
}

static config_validate_service_result_t parse_definitions(config_json_reader_t *r)
{
    config_validate_service_result_t result;
    unsigned next = 0;
    CHECK_FIELD(config_json_expect_separator_and_key(r, false, "computed", "computed"));
    CHECK_FIELD(config_json_reader_expect_char(r, '[', "computed"));
    do
    {
        CHECK_FIELD(parse_definition(r, &next));
    } while (config_json_reader_consume_char(r, ','));
    return config_json_reader_expect_char(r, ']', "computed");
}
#undef CHECK_FIELD
#endif

static config_validate_service_result_t parse_document_body(config_json_reader_t *reader,
                                                              device_profile_config_t *candidate,
                                                              uint32_t document_schema_version)
{
    config_validate_service_result_t result;
    result = parse_profile_sections(reader, candidate);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_profile_channels(reader, candidate);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = parse_adapters(reader, candidate, document_schema_version);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (reader->table)
    {
        result = parse_definitions(reader);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    }
#endif
    result = config_json_reader_expect_char(reader, '}', "root object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    config_json_reader_skip_whitespace(reader);
    if (reader->cursor != reader->end)
    {
        return config_json_reader_fail(reader,
                                       CONFIG_VALIDATE_RESULT_INVALID_JSON,
                                       "unexpected trailing characters after root object");
    }

    return CONFIG_VALIDATE_RESULT_OK;
}

/**
 * @brief Top-level JSON payload parser: decodes the public configuration
 * export/import JSON schema into a `device_profile_config_t`.
 *
 * Root object key order (fixed, all mandatory):
 * `schemaVersion`, `device`, `network`, `time`, `mqtt`, `diagnostics`,
 * `opcua`, `channels`. `channels` must contain exactly
 * `PLATFORM_CHANNEL_LIMIT` (current) or `CONFIG_COMPAT_V040_CHANNEL_LIMIT`
 * (legacy 4-channel export) elements, each validated against its own
 * `"slot"` index; a legacy import with more elements than
 * `PLATFORM_CHANNEL_LIMIT` is only accepted if every slot beyond the
 * current capacity has `"inUse": false`. No trailing bytes are permitted
 * after the closing `}`.
 *
 * @param reader Bounded input span and optional error buffer
 * (`end = payload + payload_size` bounds every read).
 * @param import_schema_version Expected schema version from the import
 * session metadata; if non-zero, must match the JSON document's own
 * `schemaVersion` field or this fails with
 * `CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA`. Pass 0 to skip this
 * cross-check.
 * @param out_candidate Caller-owned zeroed scratch. The outer validation
 * routine publishes this profile only after all checks succeed.
 * @param out_payload_schema_version Filled with the document's own
 * `schemaVersion` on success; optional (may be NULL).
 * @return `CONFIG_VALIDATE_RESULT_OK` if the entire document parses and
 * matches the schema/channel-count invariants; otherwise the specific
 * `config_validate_service_result_t` for the first problem encountered.
 * @note This only checks *syntactic* schema conformance — semantic
 * validation (ranges, driver/resource conflicts) is a separate call to
 * `config_validate_service_validate_candidate()` by the caller.
 */
static config_validate_service_result_t config_validate_service_parse_json_payload(
    config_json_reader_t reader, uint32_t import_schema_version, device_profile_config_t *out_candidate,
    uint32_t *out_payload_schema_version)
{
    config_validate_service_result_t result;
    uint32_t document_schema_version = 0u;

    /* The numeric readers use strto* with JSON punctuation as delimiter.
     * Enforce a closing delimiter within the supplied span before parsing. */
    const char *end = reader.end;
    while (end > reader.cursor && isspace((unsigned char)end[-1]))
        --end;
    if (end == reader.cursor || end[-1] != '}')
        return config_json_reader_fail(&reader, CONFIG_VALIDATE_RESULT_INVALID_JSON, "incomplete JSON object");
    result = config_json_reader_expect_char(&reader, '{', "root object");
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    result = config_json_expect_named_u32(&reader, true, "schemaVersion", "schemaVersion", &document_schema_version);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (reader.table ? document_schema_version != CONFIG_STORE_SCHEMA_VERSION_COMPUTED :
                       !config_compat_schema_version_is_supported(document_schema_version))
#else
    if (!config_compat_schema_version_is_supported(document_schema_version))
#endif
    {
        return config_json_reader_fail(&reader,
                                       CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA,
                                       "json schemaVersion %lu is not supported",
                                       (unsigned long)document_schema_version);
    }
    reader.require_full_profile = document_schema_version != CONFIG_STORE_SCHEMA_VERSION_CURRENT;
    if (import_schema_version != 0u && import_schema_version != document_schema_version)
    {
        return config_json_reader_fail(&reader,
                                       CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA,
                                       "session schemaVersion %lu does not match json schemaVersion %lu",
                                       (unsigned long)import_schema_version,
                                       (unsigned long)document_schema_version);
    }
    result = parse_document_body(&reader, out_candidate, document_schema_version);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    if (out_payload_schema_version != NULL)
    {
        *out_payload_schema_version = document_schema_version;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t validate_device_fields(
    const device_profile_config_t *candidate, char *message, size_t message_size)
{
    if (candidate == NULL)
    {
        config_validate_service_set_message(message, message_size, "configuration candidate is unavailable");
        return CONFIG_VALIDATE_RESULT_INTERNAL_ERROR;
    }

    if (candidate->timezone_offset_minutes < -720 || candidate->timezone_offset_minutes > 840)
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "timezone offset must stay within -720..840 minutes");
        return CONFIG_VALIDATE_RESULT_INVALID_TIMEZONE;
    }
    if (!config_service_location_path_is_valid(candidate->hierarchical_location_path))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "device.hierarchicalLocationPath is invalid");
        return CONFIG_VALIDATE_RESULT_INVALID_LOCATION_PATH;
    }
    if (!config_service_location_path_is_valid(candidate->operational_location_path))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "device.operationalLocationPath is invalid");
        return CONFIG_VALIDATE_RESULT_INVALID_LOCATION_PATH;
    }
    if (candidate->opcua_port == 0u)
    {
        config_validate_service_set_message(message, message_size, "opc ua port must be non-zero");
        return CONFIG_VALIDATE_RESULT_INVALID_PORT;
    }
    if (candidate->watchdog_timeout_ms != 0u && candidate->watchdog_timeout_ms < CONFIG_VALIDATE_MIN_WATCHDOG_TIMEOUT_MS)
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "watchdog timeout must be zero or at least 1000 ms");
        return CONFIG_VALIDATE_RESULT_INVALID_WATCHDOG;
    }
    if (candidate->network_mode != NETWORK_MODE_DHCP && candidate->network_mode != NETWORK_MODE_STATIC)
    {
        config_validate_service_set_message(message, message_size, "network mode is invalid");
        return CONFIG_VALIDATE_RESULT_INVALID_NETWORK;
    }
    if (candidate->network_mode == NETWORK_MODE_STATIC &&
        (config_validate_service_ipv4_is_zero(candidate->static_ip) ||
         config_validate_service_ipv4_is_zero(candidate->static_netmask) ||
         config_validate_service_ipv4_is_zero(candidate->static_gateway)))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "static network mode requires ip netmask and gateway");
        return CONFIG_VALIDATE_RESULT_INVALID_NETWORK;
    }

    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t validate_mapping(const device_profile_config_t *candidate, size_t index,
    unsigned *mapped, char *message, size_t message_size)
{
    const config_channel_definition_t *channel = &candidate->channels[index];
    (void)channel;
    (void)message;
    (void)message_size;
#if FIRMWARE_ENABLE_MODBUS_TCP
    if (channel->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_TCP)
    {
        const unsigned k = channel->source_index;
        if (k >= MB_POINTS || !mb_valid_point(&candidate->modbus_tcp.points[k], &channel->settings,
            channel->kind, channel->value_type, channel->flags, channel->source_flags))
        {
            config_validate_service_set_message(message, message_size, "invalid TCP mapping for slot %u", (unsigned)index);
            return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
        }
        if (*mapped & (256u << k))
        {
            config_validate_service_set_message(message, message_size, "duplicate TCP mapping %u", k);
            return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
        }
        *mapped |= 256u << k;
    }
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU
    if (channel->driver_id == CONFIG_CHANNEL_DRIVER_MODBUS_RTU)
    {
        const unsigned k = channel->source_index;
        if (k >= MODBUS_RTU_POINTS || !modbus_rtu_valid_point(&candidate->modbus_rtu.points[k],
            &channel->settings, channel->kind, channel->value_type, channel->flags, channel->source_flags))
        {
            config_validate_service_set_message(message, message_size, "invalid RTU channel %u mapping %u",
                                                (unsigned)index, k);
            return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
        }
        if (*mapped & (1u << k))
        {
            config_validate_service_set_message(message, message_size, "duplicate RTU mapping %u", k);
            return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
        }
        *mapped |= 1u << k;
    }
#else
    (void)mapped;
#endif
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t validate_channel_driver(
    const device_profile_config_t *candidate, size_t index, const driver_catalog_entry_t *driver,
    unsigned *mapped, char *message, size_t message_size)
{
    const config_channel_definition_t *channel = &candidate->channels[index];
    if ((driver->validate_source != NULL && !driver->validate_source(channel->source_index, channel->source_flags)) ||
        channel->kind > (uint8_t)TELEMETRY_CHANNEL_KIND_COMPUTED ||
        channel->value_type > (uint8_t)TELEMETRY_CHANNEL_VALUE_STRING)
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "channel %u configuration is invalid",
                                            (unsigned)index);
        return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
    }
    if (!driver_catalog_supports_value_type(
            driver, (telemetry_channel_value_type_t)channel->value_type))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "channel %u value type is unsupported by driver %u",
                                            (unsigned)index,
                                            (unsigned)channel->driver_id);
        return CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE;
    }
    return validate_mapping(candidate, index, mapped, message, message_size);
}

static config_validate_service_result_t validate_channel_write(
    const config_channel_definition_t *channel, size_t index, const driver_catalog_entry_t *driver,
    char *message, size_t message_size)
{
    /* Preserve v0.4.1 opaque reserved-flag payloads.  An otherwise-valid
     * v0.4.2 writable declaration must be backed by the catalog/vtable
     * before it can reach activation. */
    if ((channel->flags & TELEMETRY_CHANNEL_FLAG_WRITABLE) != 0u &&
        (channel->flags & ~(TELEMETRY_CHANNEL_FLAG_ENABLED | TELEMETRY_CHANNEL_FLAG_HISTORIZED |
                            TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED | TELEMETRY_CHANNEL_FLAG_WRITABLE)) == 0u &&
        ((driver->capabilities & TELEMETRY_DRIVER_CAPABILITY_WRITE) == 0u || driver->driver == NULL ||
         driver->driver->write == NULL))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "channel %u is writable but driver %u has no write operation",
                                            (unsigned)index,
                                            (unsigned)channel->driver_id);
        return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t validate_claims(
    const driver_catalog_resource_claim_t *claims, size_t claim_count,
    config_validate_service_missing_driver_report_t *out_missing_drivers,
    char *message, size_t message_size)
{
    if (out_missing_drivers != NULL && out_missing_drivers->count > 0u)
    {
        /* Resource-claim compatibility only covers channels whose driver was
         * resolved (claims[] was only ever populated for those) -- computing
         * it here, rather than skipping straight to UNKNOWN_DRIVER, is what
         * lets a candidate with both problems surface both diagnostics in
         * one call instead of only the first one found. */
        char driver_list[80] = {0};
        size_t list_offset = 0u;

        for (size_t missing = 0u; missing < out_missing_drivers->count; ++missing)
        {
            int written = snprintf(driver_list + list_offset,
                                   list_offset < sizeof(driver_list) ? sizeof(driver_list) - list_offset : 0u,
                                   "%schannel %u driver_id %u",
                                   missing == 0u ? "" : ", ",
                                   (unsigned)out_missing_drivers->entries[missing].channel_index,
                                   (unsigned)out_missing_drivers->entries[missing].driver_id);
            if (written <= 0)
            {
                break;
            }
            list_offset += (size_t)written;
            if (list_offset >= sizeof(driver_list))
            {
                break;
            }
        }

        out_missing_drivers->resource_conflict = !driver_catalog_claims_are_compatible(claims, claim_count);
        if (out_missing_drivers->resource_conflict)
        {
            config_validate_service_set_message(message,
                                                message_size,
                                                "unknown driver_id: %s; channel hardware resource claims also conflict",
                                                driver_list);
        }
        else
        {
            config_validate_service_set_message(message, message_size, "unknown driver_id: %s", driver_list);
        }
        return CONFIG_VALIDATE_RESULT_UNKNOWN_DRIVER;
    }

    if (!driver_catalog_claims_are_compatible(claims, claim_count))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "channel hardware resource claims conflict");
        return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

#if FIRMWARE_ENABLE_MODBUS_RTU
static config_validate_service_result_t validate_rtu_table(
    const device_profile_config_t *candidate, unsigned mapped, char *message, size_t message_size)
{
    const modbus_rtu_config_t *bus = &candidate->modbus_rtu;
    const modbus_rtu_mapping_t empty = {0};
    for (unsigned k = 0; k < MODBUS_RTU_POINTS; ++k)
    {
        if (!(mapped & (1u << k)) && memcmp(&bus->points[k], &empty, sizeof(empty)))
        {
            config_validate_service_set_message(message, message_size, "orphan RTU mapping %u", k);
            return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
        }
    }
    if (mapped ? (!modbus_rtu_valid_bus(bus) ||
                  strncmp(candidate->hw_revision, CONFIG_RTU_HW_REVISION, sizeof(candidate->hw_revision))) :
                 (bus->baud || bus->parity || bus->stops || bus->reserved[0] || bus->reserved[1]))
    {
        config_validate_service_set_message(message, message_size, "invalid RTU serial settings or hardware revision");
        return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}
#endif

#if FIRMWARE_ENABLE_MODBUS_TCP
static uint32_t ipv4_number(const uint8_t ip[4])
{
    return ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) | ((uint32_t)ip[2] << 8) | ip[3];
}

static bool valid_endpoint(const device_profile_config_t *cfg, const mb_device_t *e)
{
    if (!e->port || e->reserved || !e->unit || (e->unit > 247 && e->unit != 255) ||
        !e->ip[0] || e->ip[0] == 127 || e->ip[0] >= 224)
        return false;
    if (cfg->network_mode != NETWORK_MODE_STATIC)
        return true;
    const uint32_t ip = ipv4_number(e->ip), local = ipv4_number(cfg->static_ip);
    const uint32_t mask = ipv4_number(cfg->static_netmask), host = ip & ~mask;
    return ip != local && (((ip ^ local) & mask) || ~mask <= 1 || (host && host != ~mask));
}

static config_validate_service_result_t check_tcp_table(const device_profile_config_t *cfg, unsigned mapped)
{
    const mb_config_t *tcp = &cfg->modbus_tcp;
    unsigned used = 0;
    for (unsigned k = 0; k < MB_POINTS; ++k)
    {
        const mb_mapping_t *m = &tcp->points[k];
        if (mapped & (1u << k))
            used |= 1u << m->endpoint; /* validated by mb_valid_point */
        else if (memcmp(m, &(mb_mapping_t){0}, sizeof(*m)))
            return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
    }
    for (unsigned i = 0; i < MB_PEERS; ++i)
    {
        const mb_device_t *e = &tcp->devices[i];
        if (!(used & (1u << i)))
        {
            if (memcmp(e, &(mb_device_t){0}, sizeof(*e)))
                return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
            continue;
        }
        if (!valid_endpoint(cfg, e))
            return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
        if (i && !memcmp(e, &tcp->devices[0], sizeof(*e)))
            return CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT;
    }
    if (mapped && strncmp(cfg->hw_revision, CONFIG_RTU_HW_REVISION, sizeof(cfg->hw_revision)))
        return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
    return CONFIG_VALIDATE_RESULT_OK;
}
#endif

static config_validate_service_result_t check_unique_id(const device_profile_config_t *candidate, size_t index,
                                                          char *message, size_t message_size)
{
    const config_channel_definition_t *channel = &candidate->channels[index];
    for (size_t other = index + 1u; other < PLATFORM_CHANNEL_LIMIT; ++other)
    {
        if (candidate->channels[other].in_use != 0u &&
            config_validate_service_channel_ids_equal(channel, &candidate->channels[other]))
        {
            config_validate_service_set_message(message,
                                                message_size,
                                                "channel ids must be unique (slots %u and %u)",
                                                (unsigned)index,
                                                (unsigned)other);
            return CONFIG_VALIDATE_RESULT_DUPLICATE_CHANNEL_ID;
        }
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

static config_validate_service_result_t validate_adapter_tables(const device_profile_config_t *candidate,
    unsigned mapped, bool saved, char *message, size_t message_size)
{
    (void)candidate;
    (void)mapped;
    (void)saved;
    config_validate_service_result_t result = CONFIG_VALIDATE_RESULT_OK;
#if FIRMWARE_ENABLE_MODBUS_RTU
    result = validate_rtu_table(candidate, mapped & 255u, message, message_size);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
#endif
#if FIRMWARE_ENABLE_MODBUS_TCP
    result = check_tcp_table(candidate, mapped >> 8);
    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        config_validate_service_set_message(message, message_size, "invalid TCP endpoint table or profile");
        return result;
    }
#endif
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP
    /* v0.7.0 accepted longer slots. Never refuse one already in Flash. */
    if (mapped && ((!saved && !config_export_service_slots_fit(candidate)) ||
                   !config_export_service_profile_fits(candidate)))
    {
        config_validate_service_set_message(message, message_size, "profile or channel exceeds export limits");
        return CONFIG_VALIDATE_RESULT_INVALID_SIZE;
    }
#endif
    config_validate_service_set_message(message, message_size, "configuration payload is valid");
    return result;
}

static config_validate_service_result_t missing_driver(config_validate_service_missing_driver_report_t *report,
                                                       size_t index, uint8_t driver_id, char *message, size_t size)
{
    if (!report)
    {
        config_validate_service_set_message(message, size, "channel %u references unknown driver_id %u",
                                            (unsigned)index, (unsigned)driver_id);
        return CONFIG_VALIDATE_RESULT_UNKNOWN_DRIVER;
    }
    if (report->count < PLATFORM_CHANNEL_LIMIT)
    {
        report->entries[report->count].channel_index = (uint8_t)index;
        report->entries[report->count].driver_id = driver_id;
        ++report->count;
    }
    return CONFIG_VALIDATE_RESULT_OK;
}

/* Each preceding slot used at most its own allowance. Write directly to
 * the remaining aggregate storage, avoiding another temporary claim array. */
static bool append_claims(const config_channel_definition_t *channel,
                          driver_catalog_resource_claim_t *claims, size_t *count)
{
    const size_t limit = DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL;
    size_t added = 0;
    if (*count > (PLATFORM_CHANNEL_LIMIT - 1u) * limit ||
        !driver_catalog_get_resource_claims(channel->driver_id, channel->source_index, channel->source_flags,
                                            claims + *count, limit, &added) || added > limit)
        return false;
    *count += added;
    return true;
}

/* Checks run in a fixed order and short-circuit on the first failure:
 * timezone -> location paths -> port -> watchdog -> network mode/static
 * completeness -> per-channel unknown-driver/kind/value-type/writable-
 * capability/resource-claim validity plus pairwise duplicate-ID check ->
 * aggregate cross-channel hardware resource-claim compatibility
 * (`driver_catalog_claims_are_compatible()`). Unknown-driver_id is the one
 * exception: when @p out_missing_drivers is non-NULL, it is collected for
 * every channel instead of stopping the whole function at the first one
 * (see `config_validate_service_validate_candidate_collect_missing_drivers()`);
 * every other condition here still stops the whole function immediately. */
static config_validate_service_result_t config_validate_service_validate_candidate_impl(
    const device_profile_config_t *candidate,
    bool saved,
    char *message,
    size_t message_size,
    config_validate_service_missing_driver_report_t *out_missing_drivers,
    bool with_graph)
{
    (void)with_graph;
    driver_catalog_resource_claim_t claims[PLATFORM_CHANNEL_LIMIT * DRIVER_CATALOG_MAX_RESOURCE_CLAIMS_PER_CHANNEL];
    size_t claim_count = 0u;
    unsigned mapped = 0;
    config_validate_service_result_t result = validate_device_fields(candidate, message, message_size);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;

    for (size_t index = 0u; index < PLATFORM_CHANNEL_LIMIT; ++index)
    {
        const config_channel_definition_t *channel = &candidate->channels[index];
        const driver_catalog_entry_t *driver = NULL;

        if (channel->in_use == 0u)
        {
            continue;
        }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        /* The graph compiler checks these virtual slots as a set. They
         * have no physical claims. Never take this path for bare profiles. */
        if (with_graph && channel->driver_id == COMPUTED_DRIVER_ID)
        {
            result = check_unique_id(candidate, index, message, message_size);
            if (result != CONFIG_VALIDATE_RESULT_OK) return result;
            continue;
        }
#endif
        driver = driver_catalog_get_by_id(channel->driver_id);
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
        if (channel->driver_id == COMPUTED_DRIVER_ID)
            driver = NULL; /* No table supplied. */
#endif
        if (driver == NULL)
        {
            result = missing_driver(out_missing_drivers, index, channel->driver_id, message, message_size);
            if (result != CONFIG_VALIDATE_RESULT_OK) return result;
            continue;
        }
        result = validate_channel_driver(candidate, index, driver, &mapped, message, message_size);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        result = validate_channel_write(channel, index, driver, message, message_size);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
        /* v0.4.3 history owns typed samples. Driver capability validation above
         * is the only value-type restriction needed for historized channels. */
        if (!append_claims(channel, claims, &claim_count))
        {
            config_validate_service_set_message(message,
                                                message_size,
                                                "channel %u resource claim is invalid",
                                                (unsigned)index);
            return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
        }

        result = check_unique_id(candidate, index, message, message_size);
        if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    }

    result = validate_claims(claims, claim_count, out_missing_drivers, message, message_size);
    if (result != CONFIG_VALIDATE_RESULT_OK) return result;
    return validate_adapter_tables(candidate, mapped, saved, message, message_size);
}

config_validate_service_result_t config_validate_service_validate_candidate(const device_profile_config_t *candidate,
                                                                             char *message,
                                                                             size_t message_size)
{
    return config_validate_service_validate_candidate_impl(candidate, false, message, message_size, NULL, false);
}

config_validate_service_result_t config_validate_service_validate_saved(const device_profile_config_t *profile)
{
    return config_validate_service_validate_candidate_impl(profile, true, NULL, 0u, NULL, false);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
config_validate_service_result_t config_validate_service_prepare_graph(
    const computed_profile_t *request, computed_graph_t *out, char *message, size_t size)
{
    if (!request || !request->table || !out)
    {
        config_validate_service_set_message(message, size, "missing graph definition table or destination");
        return CONFIG_VALIDATE_RESULT_INVALID_CHANNEL;
    }
    config_validate_service_result_t result = config_validate_service_validate_candidate_impl(
        request->profile, request->saved, message, size, NULL, true);
    if (result != CONFIG_VALIDATE_RESULT_OK)
        return result;
    return computed_graph_compile(request, out, message, size);
}
#endif

config_validate_service_result_t config_validate_service_validate_candidate_collect_missing_drivers(
    const device_profile_config_t *candidate,
    char *message,
    size_t message_size,
    config_validate_service_missing_driver_report_t *out_missing_drivers)
{
    /* Always run in collecting mode, even if the caller doesn't want the
     * structured list -- a local report keeps that mode (not stopping at the
     * first missing driver) unconditional for this entry point. */
    config_validate_service_missing_driver_report_t local_report;
    if (!out_missing_drivers)
        out_missing_drivers = &local_report;
    out_missing_drivers->count = 0;
    out_missing_drivers->resource_conflict = false;
    return config_validate_service_validate_candidate_impl(
        candidate, false, message, message_size, out_missing_drivers, false);
}

/**
 * @brief Decodes a binary config-import payload against the
 * `schema_version`-keyed migration table (`config_compat_decode_versioned()`,
 * which also handles frozen prior-version layouts under the current schema
 * version) and runs the result through
 * `config_validate_service_validate_candidate()`.
 * @param schema_version Dispatch key; any value with no migration-table
 * entry is rejected without attempting to decode.
 * @param out_candidate Caller-owned zeroed scratch. The outer validation
 * routine publishes this profile only after all checks succeed.
 * @return `CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA` for an unrecognized
 * @p schema_version; `CONFIG_VALIDATE_RESULT_INVALID_SIZE` if @p payload_size
 * doesn't match any known layout for that version (current or frozen
 * v0.4.0/v0.4.1/v0.4.2); otherwise the semantic validation result.
 */
static config_validate_service_result_t config_validate_service_validate_binary_payload(const uint8_t *payload,
                                                                                        size_t payload_size,
                                                                                        uint32_t schema_version,
                                                                                        device_profile_config_t *out_candidate,
                                                                                        char *message,
                                                                                        size_t message_size)
{

    if (!config_compat_schema_version_is_supported(schema_version))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "binary config schema version %lu is not supported",
                                            (unsigned long)schema_version);
        return CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA;
    }
    if (!config_compat_decode_versioned(schema_version,
                                        payload,
                                        payload_size,
                                        out_candidate,
                                        NULL))
    {
        config_validate_service_set_message(message,
                                            message_size,
                                            "payload size does not match a supported device profile config layout");
        return CONFIG_VALIDATE_RESULT_INVALID_SIZE;
    }

    return config_validate_service_validate_candidate(out_candidate, message, message_size);
}

const char *config_validate_service_result_to_string(config_validate_service_result_t result)
{
    static const char *const names[] = {
        [CONFIG_VALIDATE_RESULT_NONE] = "NONE",
        [CONFIG_VALIDATE_RESULT_OK] = "OK",
        [CONFIG_VALIDATE_RESULT_NO_IMPORT_SESSION] = "NO_IMPORT_SESSION",
        [CONFIG_VALIDATE_RESULT_INCOMPLETE_PAYLOAD] = "INCOMPLETE_PAYLOAD",
        [CONFIG_VALIDATE_RESULT_CRC_MISMATCH] = "CRC_MISMATCH",
        [CONFIG_VALIDATE_RESULT_UNSUPPORTED_SCHEMA] = "UNSUPPORTED_SCHEMA",
        [CONFIG_VALIDATE_RESULT_INVALID_SIZE] = "INVALID_SIZE",
        [CONFIG_VALIDATE_RESULT_INVALID_NETWORK] = "INVALID_NETWORK",
        [CONFIG_VALIDATE_RESULT_INVALID_PORT] = "INVALID_PORT",
        [CONFIG_VALIDATE_RESULT_INVALID_TIMEZONE] = "INVALID_TIMEZONE",
        [CONFIG_VALIDATE_RESULT_INVALID_WATCHDOG] = "INVALID_WATCHDOG",
        [CONFIG_VALIDATE_RESULT_DUPLICATE_CHANNEL_ID] = "DUPLICATE_CHANNEL_ID",
        [CONFIG_VALIDATE_RESULT_INVALID_CHANNEL] = "INVALID_CHANNEL",
        [CONFIG_VALIDATE_RESULT_INTERNAL_ERROR] = "INTERNAL_ERROR",
        [CONFIG_VALIDATE_RESULT_INVALID_JSON] = "INVALID_JSON",
        [CONFIG_VALIDATE_RESULT_MISSING_FIELD] = "MISSING_FIELD",
        [CONFIG_VALIDATE_RESULT_INVALID_LOCATION_PATH] = "INVALID_LOCATION_PATH",
        [CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT] = "RESOURCE_CONFLICT",
        [CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE] = "UNSUPPORTED_VALUE_TYPE",
        [CONFIG_VALIDATE_RESULT_UNKNOWN_DRIVER] = "UNKNOWN_DRIVER",
        [CONFIG_VALIDATE_RESULT_UNSIGNED_REJECTED] = "UNSIGNED_REJECTED",
        [CONFIG_VALIDATE_RESULT_PACKAGE_INVALID] = "PACKAGE_INVALID",
        [CONFIG_VALIDATE_RESULT_UNKNOWN_KEY] = "UNKNOWN_KEY",
        [CONFIG_VALIDATE_RESULT_SIGNATURE_INVALID] = "SIGNATURE_INVALID",
        [CONFIG_VALIDATE_RESULT_PAYLOAD_HASH_MISMATCH] = "PAYLOAD_HASH_MISMATCH",
        [CONFIG_VALIDATE_RESULT_WRONG_TARGET] = "WRONG_TARGET",
        [CONFIG_VALIDATE_RESULT_INCOMPATIBLE_PROFILE] = "INCOMPATIBLE_PROFILE",
        [CONFIG_VALIDATE_RESULT_REPLAYED] = "REPLAYED",
        [CONFIG_VALIDATE_RESULT_VERIFIER_BUSY] = "VERIFIER_BUSY",
        [CONFIG_VALIDATE_RESULT_NO_CONFIG_KEYS] = "NO_CONFIG_KEYS",
        [CONFIG_VALIDATE_RESULT_CREDENTIALS_IN_URL] = "CREDENTIALS_IN_URL",
    };
    const unsigned index = (unsigned)result;
    return index < sizeof(names) / sizeof(names[0]) && names[index] ? names[index] : "UNKNOWN";
}

void config_validate_service_set_import_report(config_validate_service_report_t *out_report,
                                               config_validate_service_result_t result,
                                               uint32_t schema_version,
                                               uint32_t payload_size,
                                               uint32_t payload_crc32,
                                               const char *message)
{
    config_validate_service_set_report(out_report, result, schema_version, payload_size, payload_crc32, message);
}

bool config_validate_service_url_has_credentials(const char *url)
{
    const char *authority = url;
    const char *scheme_end;

    if (url == NULL)
    {
        return false;
    }
    scheme_end = strstr(url, "://");
    if (scheme_end != NULL)
    {
        authority = scheme_end + 3;
    }
    for (const char *cursor = authority; *cursor != '\0'; ++cursor)
    {
        if (*cursor == '/' || *cursor == '?' || *cursor == '#')
        {
            return false;
        }
        if (*cursor == '@')
        {
            return true;
        }
    }
    return false;
}

config_validate_service_result_t config_validate_service_check_import_session(
    config_validate_service_report_t *out_report,
    const uint8_t **out_payload,
    size_t *out_payload_size,
    uint32_t *out_payload_crc32,
    uint32_t *out_schema_version)
{
    config_import_service_status_t import_status = {0};
    const uint8_t *payload = NULL;
    size_t payload_size = 0u;
    uint32_t payload_crc32 = 0u;
    uint32_t schema_version = 0u;

    config_import_service_get_status(&import_status);
    if (!import_status.session_active)
    {
        config_validate_service_set_report(out_report,
                                           CONFIG_VALIDATE_RESULT_NO_IMPORT_SESSION,
                                           import_status.schema_version,
                                           import_status.expected_payload_size,
                                           import_status.expected_payload_crc32,
                                           "no staged config import session is active");
        return CONFIG_VALIDATE_RESULT_NO_IMPORT_SESSION;
    }
    if (!import_status.payload_complete)
    {
        config_validate_service_set_report(out_report,
                                           CONFIG_VALIDATE_RESULT_INCOMPLETE_PAYLOAD,
                                           import_status.schema_version,
                                           import_status.expected_payload_size,
                                           import_status.expected_payload_crc32,
                                           "config payload upload is incomplete");
        return CONFIG_VALIDATE_RESULT_INCOMPLETE_PAYLOAD;
    }
    if (!import_status.payload_crc32_matches)
    {
        config_validate_service_set_report(out_report,
                                           CONFIG_VALIDATE_RESULT_CRC_MISMATCH,
                                           import_status.schema_version,
                                           import_status.expected_payload_size,
                                           import_status.expected_payload_crc32,
                                           "config payload crc32 does not match");
        return CONFIG_VALIDATE_RESULT_CRC_MISMATCH;
    }
    if (!config_import_service_get_payload_view(&payload, &payload_size, &payload_crc32, &schema_version) || payload == NULL)
    {
        config_validate_service_set_report(out_report,
                                           CONFIG_VALIDATE_RESULT_INTERNAL_ERROR,
                                           import_status.schema_version,
                                           import_status.expected_payload_size,
                                           import_status.expected_payload_crc32,
                                           "staged config payload is unavailable");
        return CONFIG_VALIDATE_RESULT_INTERNAL_ERROR;
    }

    if (out_payload != NULL) *out_payload = payload;
    if (out_payload_size != NULL) *out_payload_size = payload_size;
    if (out_payload_crc32 != NULL) *out_payload_crc32 = payload_crc32;
    if (out_schema_version != NULL) *out_schema_version = schema_version;
    return CONFIG_VALIDATE_RESULT_OK;
}

config_validate_service_result_t config_validate_service_validate_payload(
    const uint8_t *payload,
    size_t payload_size,
    uint32_t schema_version,
    config_import_identity_t identity,
    config_validate_service_report_t *out_report,
    device_profile_config_t *out_candidate)
{
    uint32_t effective_schema_version = schema_version;
    device_profile_config_t candidate = {0};
    char message[CONFIG_VALIDATE_SERVICE_MESSAGE_MAX_LEN] = {0};
    config_validate_service_result_t result;

    if (payload == NULL || payload_size == 0u)
    {
        config_validate_service_set_report(out_report, CONFIG_VALIDATE_RESULT_INVALID_SIZE, schema_version,
                                           identity.size, identity.crc32, "config payload is empty");
        return CONFIG_VALIDATE_RESULT_INVALID_SIZE;
    }

    if (config_validate_service_detect_json_payload(payload, payload_size))
    {
        config_json_reader_t reader = {
            .cursor = (const char *)payload, .end = (const char *)payload + payload_size,
            .message = message, .message_size = sizeof(message),
        };
        message[0] = 0;
        result = config_validate_service_parse_json_payload(reader, schema_version, &candidate, &effective_schema_version);
        if (result == CONFIG_VALIDATE_RESULT_OK)
        {
            result = config_validate_service_validate_candidate(&candidate, message, sizeof(message));
        }
    }
    else
    {
        result = config_validate_service_validate_binary_payload(payload,
                                                                 payload_size,
                                                                 schema_version,
                                                                 &candidate,
                                                                 message,
                                                                 sizeof(message));
    }

    config_validate_service_set_report(out_report,
                                       result,
                                       effective_schema_version,
                                       identity.size,
                                       identity.crc32,
                                       message);
    if (result == CONFIG_VALIDATE_RESULT_OK && out_candidate != NULL)
    {
        *out_candidate = candidate;
    }

    return result;
}

config_validate_service_result_t config_validate_service_validate_imported(config_validate_service_report_t *out_report,
                                                                          device_profile_config_t *out_candidate)
{
    const uint8_t *payload = NULL;
    size_t payload_size = 0u;
    uint32_t payload_crc32 = 0u;
    uint32_t schema_version = 0u;
    const config_validate_service_result_t session_result =
        config_validate_service_check_import_session(out_report, &payload, &payload_size, &payload_crc32,
                                                     &schema_version);

    if (session_result != CONFIG_VALIDATE_RESULT_OK)
    {
        return session_result;
    }
    return config_validate_service_validate_payload(payload,
                                                    payload_size,
                                                    schema_version,
                                                    (config_import_identity_t){(uint32_t)payload_size, payload_crc32},
                                                    out_report,
                                                    out_candidate);
}

bool config_validate_service_write_report_json(char *buffer,
                                               size_t buffer_size,
                                               const config_validate_service_report_t *report)
{
    int written = 0;

    if (buffer == NULL || buffer_size == 0u || report == NULL)
    {
        return false;
    }

    char escaped[2u * (sizeof(report->message) - 1u) + 1u];
    size_t used = 0u;
    for (size_t i = 0u; i < sizeof(report->message) && report->message[i]; ++i)
    {
        if (i == sizeof(report->message) - 1u)
            return false;
        const char ch = report->message[i];
        if (ch == '"' || ch == '\\')
            escaped[used++] = '\\';
        escaped[used++] = (unsigned char)ch < 0x20u ? ' ' : ch;
    }
    escaped[used] = '\0';

    written = snprintf(buffer,
                       buffer_size,
                       "{\"valid\":%s,\"result\":\"%s\",\"message\":\"%s\",\"schemaVersion\":%u,\"payloadSize\":%u,\"payloadCrc32\":\"0x%08lx\"}",
                       report->valid ? "true" : "false",
                       config_validate_service_result_to_string(report->result),
                       escaped,
                       (unsigned)report->schema_version,
                       (unsigned)report->payload_size,
                       (unsigned long)report->payload_crc32);
    return written > 0 && (size_t)written < buffer_size;
}




#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
config_validate_service_result_t computed_profile_parse(const uint8_t *data, size_t size,
    device_profile_config_t *profile, computed_table_t *table, char *message, size_t capacity)
{
    if (!data || !size || !profile || !table || memchr(data, 0, size))
        return CONFIG_VALIDATE_RESULT_INVALID_JSON;
    memset(profile, 0, sizeof(*profile));
    memset(table, 0, sizeof(*table));
    config_json_reader_t reader = {.cursor = (const char *)data, .end = (const char *)data + size,
                                    .message = message, .message_size = capacity, .table = table};
    config_validate_service_result_t result = config_validate_service_parse_json_payload(
        reader, CONFIG_STORE_SCHEMA_VERSION_COMPUTED, profile, NULL);
    if (result != CONFIG_VALIDATE_RESULT_OK)
        return result;
    computed_graph_t graph;
    const computed_profile_t request = {profile, table, COMPUTED_WINDOW_BUDGET, false};
    result = config_validate_service_prepare_graph(&request, &graph, message, capacity);
    if (result == CONFIG_VALIDATE_RESULT_OK && !computed_profile_fits(profile, table))
    {
        config_validate_service_set_message(message, capacity, "computed export exceeds capacity");
        return CONFIG_VALIDATE_RESULT_INVALID_SIZE;
    }
    return result;
}
#endif
