/**
 * @file
 * @brief Chunked trust-list import pipeline. See header for module-level docs.
 */
#include "services/security_trust_import_service.h"

#include <string.h>

#include <FreeRTOS.h>

#include "mbedtls/pem.h"
#include "mbedtls/x509_crt.h"
#include "ota/ota_state.h"
#include "services/ota_boot_window.h"
#include "services/security_service.h"

/** Single in-flight import session; see `security_trust_import_service.h` file header for lifetime/ownership. */
typedef struct
{
    bool session_active;
    uint8_t *payload_buffer;
    uint32_t expected_payload_size;
    uint32_t expected_payload_crc32;
    uint32_t schema_version;
    uint32_t bytes_written;
    security_trust_import_service_result_t last_result;
} security_trust_import_runtime_t;

/** The sole trust-list import session; owned by this module, one at a time. */
static security_trust_import_runtime_t g_security_trust_import_runtime = {0};

/** @brief Frees the staging buffer (if any) and resets the session fields to idle, preserving `last_result`. */
static void security_trust_import_service_clear_session(void)
{
    if (g_security_trust_import_runtime.payload_buffer != NULL)
    {
        vPortFree(g_security_trust_import_runtime.payload_buffer);
    }

    g_security_trust_import_runtime.session_active = false;
    g_security_trust_import_runtime.payload_buffer = NULL;
    g_security_trust_import_runtime.expected_payload_size = 0u;
    g_security_trust_import_runtime.expected_payload_crc32 = 0u;
    g_security_trust_import_runtime.schema_version = 0u;
    g_security_trust_import_runtime.bytes_written = 0u;
}

static bool security_trust_import_service_payload_complete(void)
{
    return g_security_trust_import_runtime.session_active &&
           g_security_trust_import_runtime.expected_payload_size > 0u &&
           g_security_trust_import_runtime.bytes_written == g_security_trust_import_runtime.expected_payload_size;
}

/**
 * @brief Validates the staged payload's CRC32 against the caller-declared
 * `expected_payload_crc32`. Only meaningful once the payload is fully
 * written; returns false for an incomplete or absent session.
 */
static bool security_trust_import_service_payload_crc32_matches(void)
{
    if (!security_trust_import_service_payload_complete() ||
        g_security_trust_import_runtime.payload_buffer == NULL)
    {
        return false;
    }

    return ota_crc32_compute(g_security_trust_import_runtime.payload_buffer,
                             g_security_trust_import_runtime.expected_payload_size) ==
           g_security_trust_import_runtime.expected_payload_crc32;
}

/** @brief Sniffs whether the staged payload is PEM-encoded ("-----BEGIN" prefix) vs. raw DER, to size the mbedTLS parse length. */
static bool security_trust_import_service_payload_is_pem(const uint8_t *payload, size_t payload_size)
{
    static const char pem_prefix[] = "-----BEGIN";

    return payload != NULL &&
           payload_size >= (sizeof(pem_prefix) - 1u) &&
           memcmp(payload, pem_prefix, sizeof(pem_prefix) - 1u) == 0;
}

/** @brief Maps an mbedTLS parse error, keeping a memory shortage apart from bad data. */
static security_trust_import_service_result_t security_trust_import_service_map_parse_error(int rc)
{
    return rc == MBEDTLS_ERR_X509_ALLOC_FAILED || rc == MBEDTLS_ERR_PEM_ALLOC_FAILED
               ? SECURITY_TRUST_IMPORT_RESULT_OUT_OF_MEMORY
               : SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED;
}

/** @brief Accepts @p der only if one certificate parses and uses all @p size bytes. */
static security_trust_import_service_result_t security_trust_import_service_check_der(const uint8_t *der,
                                                                                    size_t size)
{
    mbedtls_x509_crt certificate;
    security_trust_import_service_result_t result = SECURITY_TRUST_IMPORT_RESULT_OK;
    int rc;

    mbedtls_x509_crt_init(&certificate);
    rc = mbedtls_x509_crt_parse_der(&certificate, der, size);
    if (rc != 0)
    {
        result = security_trust_import_service_map_parse_error(rc);
    }
    else if (certificate.raw.len != size)
    {
        result = SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED;
    }
    mbedtls_x509_crt_free(&certificate);
    return result;
}

/**
 * @brief Checks that @p payload holds X.509 certificates and nothing else; the
 * only acceptance rule for a remotely supplied trust list, shared by the
 * chunked and direct paths.
 *
 * The stored bytes can be read back through ExportTrustList, so every byte must
 * belong to a certificate: one DER certificate, or CERTIFICATE PEM blocks
 * separated by whitespace only. `mbedtls_x509_crt_parse()` alone is not enough:
 * it skips text and other PEM blocks around a certificate and DER trailers.
 * @param payload Must hold @p payload_size bytes followed by one NUL byte,
 * which mbedTLS needs to read PEM.
 * @return `_OK` when there is at least one certificate and nothing else.
 */
static security_trust_import_service_result_t security_trust_import_service_parse(const uint8_t *payload,
                                                                                size_t payload_size,
                                                                                uint32_t *out_certificate_count)
{
    static const char begin[] = "-----BEGIN CERTIFICATE-----";
    static const char end[] = "-----END CERTIFICATE-----";
    security_trust_import_service_result_t result = SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED;
    uint32_t certificate_count = 0u;
    size_t offset = 0u;

    if (!security_trust_import_service_payload_is_pem(payload, payload_size))
    {
        result = security_trust_import_service_check_der(payload, payload_size);
        certificate_count = 1u;
        offset = payload_size;
    }

    while (offset < payload_size)
    {
        mbedtls_pem_context pem;
        const unsigned char *der;
        size_t der_size = 0u;
        size_t used = 0u;
        int rc;

        if (payload[offset] == ' ' || payload[offset] == '\t' || payload[offset] == '\r' || payload[offset] == '\n')
        {
            ++offset;
            continue;
        }
        if (payload_size - offset < sizeof(begin) - 1u ||
            memcmp(&payload[offset], begin, sizeof(begin) - 1u) != 0)
        {
            result = SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED;
            break;
        }

        mbedtls_pem_init(&pem);
        rc = mbedtls_pem_read_buffer(&pem, begin, end, &payload[offset], NULL, 0u, &used);
        if (rc == 0)
        {
            der = mbedtls_pem_get_buffer(&pem, &der_size);
            result = security_trust_import_service_check_der(der, der_size);
        }
        else
        {
            result = security_trust_import_service_map_parse_error(rc);
        }
        mbedtls_pem_free(&pem);
        if (result != SECURITY_TRUST_IMPORT_RESULT_OK)
        {
            break;
        }
        ++certificate_count;
        offset += used;
    }

    if (result == SECURITY_TRUST_IMPORT_RESULT_OK && out_certificate_count != NULL)
    {
        *out_certificate_count = certificate_count;
    }
    return result;
}

/**
 * @brief Core validation logic shared by `validate_staged()`/`apply_staged()`:
 * checks session/completeness/CRC32/schema version, then parses the staged
 * bytes as an X.509 certificate chain via mbedTLS.
 *
 * @param out_certificate_count On `SECURITY_TRUST_IMPORT_RESULT_OK`, set to
 * the number of certificates recovered (guaranteed >= 1).
 * @return `SECURITY_TRUST_IMPORT_RESULT_OK`, `_NOT_ACTIVE`, `_NOT_READY`,
 * `_CRC_MISMATCH`, `_SCHEMA_MISMATCH`, or `_PARSE_FAILED` (including the
 * case where parsing "succeeds" but yields zero usable certificates).
 */
static security_trust_import_service_result_t security_trust_import_service_validate_payload(uint32_t *out_certificate_count)
{
    if (!g_security_trust_import_runtime.session_active ||
        g_security_trust_import_runtime.payload_buffer == NULL)
    {
        return SECURITY_TRUST_IMPORT_RESULT_NOT_ACTIVE;
    }

    if (!security_trust_import_service_payload_complete())
    {
        return SECURITY_TRUST_IMPORT_RESULT_NOT_READY;
    }

    if (!security_trust_import_service_payload_crc32_matches())
    {
        return SECURITY_TRUST_IMPORT_RESULT_CRC_MISMATCH;
    }

    if (g_security_trust_import_runtime.schema_version != SECURITY_TRUST_IMPORT_SERVICE_SCHEMA_VERSION)
    {
        return SECURITY_TRUST_IMPORT_RESULT_SCHEMA_MISMATCH;
    }

    return security_trust_import_service_parse(g_security_trust_import_runtime.payload_buffer,
                                               g_security_trust_import_runtime.expected_payload_size,
                                               out_certificate_count);
}

void security_trust_import_service_init(void)
{
    memset(&g_security_trust_import_runtime, 0, sizeof(g_security_trust_import_runtime));
    g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_NONE;
}

security_trust_import_service_result_t security_trust_import_service_begin(uint32_t payload_size,
                                                                          uint32_t payload_crc32,
                                                                          uint32_t schema_version)
{
    uint8_t *payload_buffer = NULL;

    if (ota_boot_window_is_unconfirmed())
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        return g_security_trust_import_runtime.last_result;
    }

    if (g_security_trust_import_runtime.session_active)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        return g_security_trust_import_runtime.last_result;
    }

    if (payload_size == 0u)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT;
        return g_security_trust_import_runtime.last_result;
    }

    if (payload_size > SECURITY_SERVICE_TRUST_LIST_MAX_LEN)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_TOO_LARGE;
        return g_security_trust_import_runtime.last_result;
    }

    payload_buffer = (uint8_t *)pvPortMalloc((size_t)payload_size + 1u);
    if (payload_buffer == NULL)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_OUT_OF_MEMORY;
        return g_security_trust_import_runtime.last_result;
    }

    memset(payload_buffer, 0, (size_t)payload_size + 1u);
    g_security_trust_import_runtime.session_active = true;
    g_security_trust_import_runtime.payload_buffer = payload_buffer;
    g_security_trust_import_runtime.expected_payload_size = payload_size;
    g_security_trust_import_runtime.expected_payload_crc32 = payload_crc32;
    g_security_trust_import_runtime.schema_version = schema_version;
    g_security_trust_import_runtime.bytes_written = 0u;
    g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_OK;
    return g_security_trust_import_runtime.last_result;
}

security_trust_import_service_result_t security_trust_import_service_write_chunk(const uint8_t *data,
                                                                                size_t size)
{
    if (ota_boot_window_is_unconfirmed())
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        return g_security_trust_import_runtime.last_result;
    }

    if (!g_security_trust_import_runtime.session_active)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_NOT_ACTIVE;
        return g_security_trust_import_runtime.last_result;
    }

    if (data == NULL || size == 0u)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT;
        return g_security_trust_import_runtime.last_result;
    }

    if (size > SECURITY_TRUST_IMPORT_SERVICE_MAX_CHUNK_BYTES)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_CHUNK_TOO_LARGE;
        return g_security_trust_import_runtime.last_result;
    }

    if ((size_t)g_security_trust_import_runtime.bytes_written + size >
        g_security_trust_import_runtime.expected_payload_size)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT;
        return g_security_trust_import_runtime.last_result;
    }

    memcpy(&g_security_trust_import_runtime.payload_buffer[g_security_trust_import_runtime.bytes_written],
           data,
           size);
    g_security_trust_import_runtime.bytes_written += (uint32_t)size;
    g_security_trust_import_runtime.payload_buffer[g_security_trust_import_runtime.bytes_written] = '\0';
    g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_OK;
    return g_security_trust_import_runtime.last_result;
}

security_trust_import_service_result_t security_trust_import_service_abort(void)
{
    if (ota_boot_window_is_unconfirmed())
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        return g_security_trust_import_runtime.last_result;
    }

    if (!g_security_trust_import_runtime.session_active)
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_NOT_ACTIVE;
        return g_security_trust_import_runtime.last_result;
    }

    security_trust_import_service_clear_session();
    g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_OK;
    return g_security_trust_import_runtime.last_result;
}

void security_trust_import_service_get_status(security_trust_import_service_status_t *out_status)
{
    if (out_status == NULL)
    {
        return;
    }

    memset(out_status, 0, sizeof(*out_status));
    out_status->session_active = g_security_trust_import_runtime.session_active;
    out_status->expected_payload_size = g_security_trust_import_runtime.expected_payload_size;
    out_status->expected_payload_crc32 = g_security_trust_import_runtime.expected_payload_crc32;
    out_status->schema_version = g_security_trust_import_runtime.schema_version;
    out_status->bytes_written = g_security_trust_import_runtime.bytes_written;
    out_status->remaining_bytes =
        (g_security_trust_import_runtime.expected_payload_size >= g_security_trust_import_runtime.bytes_written)
            ? (g_security_trust_import_runtime.expected_payload_size - g_security_trust_import_runtime.bytes_written)
            : 0u;
    out_status->payload_complete = security_trust_import_service_payload_complete();
    out_status->payload_crc32_matches = security_trust_import_service_payload_crc32_matches();
    out_status->last_result = g_security_trust_import_runtime.last_result;
}

security_trust_import_service_result_t security_trust_import_service_validate_staged(
    security_trust_import_service_report_t *out_report)
{
    security_trust_import_service_result_t result;
    uint32_t certificate_count = 0u;

    if (out_report != NULL)
    {
        memset(out_report, 0, sizeof(*out_report));
        out_report->session_active = g_security_trust_import_runtime.session_active;
        out_report->payload_complete = security_trust_import_service_payload_complete();
        out_report->payload_crc32_matches = security_trust_import_service_payload_crc32_matches();
        out_report->payload_size = g_security_trust_import_runtime.expected_payload_size;
        out_report->expected_payload_crc32 = g_security_trust_import_runtime.expected_payload_crc32;
        out_report->schema_version = g_security_trust_import_runtime.schema_version;
    }

    result = security_trust_import_service_validate_payload(&certificate_count);
    g_security_trust_import_runtime.last_result = result;

    if (out_report != NULL)
    {
        out_report->result = result;
        out_report->valid = (result == SECURITY_TRUST_IMPORT_RESULT_OK);
        out_report->certificate_count = certificate_count;
    }

    return result;
}

security_trust_import_service_result_t security_trust_import_service_apply_staged(
    security_trust_import_service_report_t *out_report)
{
    security_trust_import_service_report_t report = {0};
    security_trust_import_service_result_t result;

    if (ota_boot_window_is_unconfirmed())
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        report.valid = false;
        report.result = SECURITY_TRUST_IMPORT_RESULT_BUSY;
        if (out_report != NULL)
        {
            *out_report = report;
        }
        return report.result;
    }

    result = security_trust_import_service_validate_staged(&report);

    if (result != SECURITY_TRUST_IMPORT_RESULT_OK)
    {
        if (out_report != NULL)
        {
            *out_report = report;
        }
        return result;
    }

    if (!security_service_set_trust_list(g_security_trust_import_runtime.payload_buffer,
                                         g_security_trust_import_runtime.expected_payload_size))
    {
        g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED;
        report.valid = false;
        report.result = SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED;
        if (out_report != NULL)
        {
            *out_report = report;
        }
        return report.result;
    }

    security_trust_import_service_clear_session();
    g_security_trust_import_runtime.last_result = SECURITY_TRUST_IMPORT_RESULT_OK;
    report.result = SECURITY_TRUST_IMPORT_RESULT_OK;
    report.valid = true;
    if (out_report != NULL)
    {
        *out_report = report;
    }
    return report.result;
}

security_trust_import_service_result_t security_trust_import_service_apply_direct(const uint8_t *trust_list,
                                                                                size_t size)
{
    security_trust_import_service_result_t result;
    uint8_t *copy;

    if (ota_boot_window_is_unconfirmed())
    {
        return SECURITY_TRUST_IMPORT_RESULT_BUSY;
    }

    if (size == 0u)
    {
        /* Strict mode does not start without a trust list: clearing it there
         * would lock every client out at the next server start. */
        if (!security_service_is_commissioning_mode())
        {
            return SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT;
        }
        return security_service_set_trust_list(NULL, 0u) ? SECURITY_TRUST_IMPORT_RESULT_OK
                                                         : SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED;
    }
    if (trust_list == NULL)
    {
        return SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT;
    }
    if (size > SECURITY_SERVICE_TRUST_LIST_MAX_LEN)
    {
        return SECURITY_TRUST_IMPORT_RESULT_TOO_LARGE;
    }

    copy = (uint8_t *)pvPortMalloc(size + 1u);
    if (copy == NULL)
    {
        return SECURITY_TRUST_IMPORT_RESULT_OUT_OF_MEMORY;
    }
    memcpy(copy, trust_list, size);
    copy[size] = 0u;

    result = security_trust_import_service_parse(copy, size, NULL);
    if (result == SECURITY_TRUST_IMPORT_RESULT_OK && !security_service_set_trust_list(copy, size))
    {
        result = SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED;
    }
    vPortFree(copy);
    return result;
}

const char *security_trust_import_service_result_to_string(security_trust_import_service_result_t result)
{
    switch (result)
    {
    case SECURITY_TRUST_IMPORT_RESULT_NONE:
        return "NONE";
    case SECURITY_TRUST_IMPORT_RESULT_OK:
        return "OK";
    case SECURITY_TRUST_IMPORT_RESULT_BUSY:
        return "BUSY";
    case SECURITY_TRUST_IMPORT_RESULT_NOT_ACTIVE:
        return "NOT_ACTIVE";
    case SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT:
        return "INVALID_ARGUMENT";
    case SECURITY_TRUST_IMPORT_RESULT_CHUNK_TOO_LARGE:
        return "CHUNK_TOO_LARGE";
    case SECURITY_TRUST_IMPORT_RESULT_TOO_LARGE:
        return "TOO_LARGE";
    case SECURITY_TRUST_IMPORT_RESULT_OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    case SECURITY_TRUST_IMPORT_RESULT_NOT_READY:
        return "NOT_READY";
    case SECURITY_TRUST_IMPORT_RESULT_CRC_MISMATCH:
        return "CRC_MISMATCH";
    case SECURITY_TRUST_IMPORT_RESULT_SCHEMA_MISMATCH:
        return "SCHEMA_MISMATCH";
    case SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED:
        return "PARSE_FAILED";
    case SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED:
        return "APPLY_FAILED";
    case SECURITY_TRUST_IMPORT_RESULT_INTERNAL_ERROR:
        return "INTERNAL_ERROR";
    default:
        return "UNKNOWN";
    }
}
