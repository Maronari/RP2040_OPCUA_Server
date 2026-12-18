/**
 * @file
 * @brief Bounded X.509 validity-period reader; see the header.
 */
#include "services/security_certificate_validity.h"

#include <string.h>

#define DER_TAG_SEQUENCE           0x30u
#define DER_TAG_INTEGER            0x02u
#define DER_TAG_EXPLICIT_VERSION   0xA0u
#define DER_TAG_OID                0x06u
#define DER_TAG_BIT_STRING         0x03u
#define DER_TAG_BOOLEAN            0x01u
#define DER_TAG_OCTET_STRING       0x04u
#define DER_TAG_EXTENSIONS         0xA3u /* [3] EXPLICIT Extensions */
#define DER_TAG_GENERAL_NAME_URI   0x86u /* [6] IMPLICIT IA5String */
#define DER_TAG_UTC_TIME           0x17u
#define DER_TAG_GENERALIZED_TIME   0x18u
/* Certificates are bounded by SECURITY_SERVICE_TRUST_LIST_MAX_LEN and the
 * open62541 message limits; three length octets (16 MiB) is ample and keeps
 * every size computation far from overflow. */
#define DER_MAX_LENGTH_OCTETS      3u

typedef struct
{
    const uint8_t *data;
    size_t length;
} der_cursor_t;

/** Reads one TLV from @p in into @p out_content and advances @p in. */
static bool der_next(der_cursor_t *in, uint8_t *out_tag, der_cursor_t *out_content)
{
    size_t header = 2u;
    size_t length;

    if (in->length < 2u)
    {
        return false;
    }

    length = in->data[1];
    if ((length & 0x80u) != 0u)
    {
        const size_t octets = length & 0x7Fu;

        if (octets == 0u || octets > DER_MAX_LENGTH_OCTETS || in->length < 2u + octets)
        {
            return false;
        }
        length = 0u;
        for (size_t i = 0u; i < octets; ++i)
        {
            length = (length << 8) | in->data[2u + i];
        }
        header += octets;
    }

    if (length > in->length - header)
    {
        return false;
    }

    *out_tag = in->data[0];
    out_content->data = in->data + header;
    out_content->length = length;
    in->data += header + length;
    in->length -= header + length;
    return true;
}

static bool der_expect(der_cursor_t *in, uint8_t tag, der_cursor_t *out_content)
{
    uint8_t actual = 0u;

    return der_next(in, &actual, out_content) && actual == tag;
}

static bool parse_digits(const uint8_t *text, size_t count, int *out_value)
{
    int value = 0;

    for (size_t i = 0u; i < count; ++i)
    {
        if (text[i] < (uint8_t)'0' || text[i] > (uint8_t)'9')
        {
            return false;
        }
        value = value * 10 + (int)(text[i] - (uint8_t)'0');
    }
    *out_value = value;
    return true;
}

static bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

/* Days since 1970-01-01 for a proleptic Gregorian date (H. Hinnant). */
static int64_t days_from_civil(int year, int month, int day)
{
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int mp = month + (month > 2 ? -3 : 9);
    const int doy = (153 * mp + 2) / 5 + day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/** RFC 5280 4.1.2.5: UTCTime YYMMDDHHMMSSZ, GeneralizedTime YYYYMMDDHHMMSSZ. */
static bool parse_time(uint8_t tag, const der_cursor_t *value, int64_t *out_unix_s)
{
    static const int days_in_month[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const size_t year_digits = tag == DER_TAG_UTC_TIME ? 2u : 4u;
    const uint8_t *text = value->data;
    int year, month, day, hour, minute, second, month_days;

    if ((tag != DER_TAG_UTC_TIME && tag != DER_TAG_GENERALIZED_TIME) ||
        value->length != year_digits + 11u || text[value->length - 1u] != (uint8_t)'Z' ||
        !parse_digits(text, year_digits, &year) ||
        !parse_digits(text + year_digits, 2u, &month) ||
        !parse_digits(text + year_digits + 2u, 2u, &day) ||
        !parse_digits(text + year_digits + 4u, 2u, &hour) ||
        !parse_digits(text + year_digits + 6u, 2u, &minute) ||
        !parse_digits(text + year_digits + 8u, 2u, &second))
    {
        return false;
    }

    if (tag == DER_TAG_UTC_TIME)
    {
        year += year >= 50 ? 1900 : 2000;
    }
    if (month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59)
    {
        return false;
    }
    month_days = days_in_month[month - 1] + ((month == 2 && is_leap_year(year)) ? 1 : 0);
    if (day < 1 || day > month_days)
    {
        return false;
    }

    *out_unix_s = days_from_civil(year, month, day) * 86400 +
                  (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second;
    return true;
}

/**
 * Positions @p out_tbs after the validity field of a DER certificate and
 * checks the outer structure: tbsCertificate, signatureAlgorithm SEQUENCE and
 * signatureValue BIT STRING, nothing else.  With @p require_exact the input
 * must be that one certificate; otherwise bytes after it are allowed, because
 * an OPC UA SenderCertificate may be a chain whose leaf comes first.
 */
static bool der_tbs_after_validity(const uint8_t *der, size_t der_length, bool require_exact,
                                   der_cursor_t *out_tbs, der_cursor_t *out_validity)
{
    der_cursor_t input = {der, der_length};
    der_cursor_t certificate, field;

    if (der == NULL ||
        !der_expect(&input, DER_TAG_SEQUENCE, &certificate) ||
        (require_exact && input.length != 0u) ||
        !der_expect(&certificate, DER_TAG_SEQUENCE, out_tbs) ||
        !der_expect(&certificate, DER_TAG_SEQUENCE, &field) ||
        !der_expect(&certificate, DER_TAG_BIT_STRING, &field) ||
        certificate.length != 0u)
    {
        return false;
    }

    /* tbsCertificate: [0] version (optional), serialNumber, signature,
     * issuer, validity, ... */
    if (out_tbs->length > 0u && out_tbs->data[0] == DER_TAG_EXPLICIT_VERSION &&
        !der_expect(out_tbs, DER_TAG_EXPLICIT_VERSION, &field))
    {
        return false;
    }
    return der_expect(out_tbs, DER_TAG_INTEGER, &field) &&
           der_expect(out_tbs, DER_TAG_SEQUENCE, &field) &&
           der_expect(out_tbs, DER_TAG_SEQUENCE, &field) &&
           der_expect(out_tbs, DER_TAG_SEQUENCE, out_validity);
}

bool security_certificate_read_validity(const uint8_t *der,
                                        size_t der_length,
                                        int64_t *out_not_before_s,
                                        int64_t *out_not_after_s)
{
    der_cursor_t tbs, validity, not_before, not_after;
    uint8_t tag = 0u;
    int64_t before_s = 0;
    int64_t after_s = 0;

    if (out_not_before_s == NULL || out_not_after_s == NULL ||
        !der_tbs_after_validity(der, der_length, false, &tbs, &validity) ||
        !der_next(&validity, &tag, &not_before) || !parse_time(tag, &not_before, &before_s) ||
        !der_next(&validity, &tag, &not_after) || !parse_time(tag, &not_after, &after_s) ||
        validity.length != 0u)
    {
        return false;
    }

    *out_not_before_s = before_s;
    *out_not_after_s = after_s;
    return true;
}

security_cert_validity_t security_certificate_check_validity(const uint8_t *der,
                                                             size_t der_length,
                                                             bool time_trusted,
                                                             int64_t now_unix_s)
{
    int64_t not_before_s = 0;
    int64_t not_after_s = 0;

    if (!security_certificate_read_validity(der, der_length, &not_before_s, &not_after_s))
    {
        return SECURITY_CERT_VALIDITY_MALFORMED;
    }
    if (!time_trusted)
    {
        return SECURITY_CERT_VALIDITY_NOT_CHECKED_TIME_UNTRUSTED;
    }
    if (now_unix_s < not_before_s)
    {
        return SECURITY_CERT_VALIDITY_NOT_YET_VALID;
    }
    if (now_unix_s > not_after_s)
    {
        return SECURITY_CERT_VALIDITY_EXPIRED;
    }
    return SECURITY_CERT_VALIDITY_VALID;
}

const char *security_cert_validity_to_string(security_cert_validity_t result)
{
    switch (result)
    {
    case SECURITY_CERT_VALIDITY_VALID:
        return "valid";
    case SECURITY_CERT_VALIDITY_NOT_CHECKED_TIME_UNTRUSTED:
        return "not-checked-time-untrusted";
    case SECURITY_CERT_VALIDITY_NOT_YET_VALID:
        return "not-yet-valid";
    case SECURITY_CERT_VALIDITY_EXPIRED:
        return "expired";
    case SECURITY_CERT_VALIDITY_MALFORMED:
    default:
        return "malformed";
    }
}

static bool uri_is_display_safe(const der_cursor_t *uri)
{
    for (size_t i = 0u; i < uri->length; ++i)
    {
        const uint8_t byte = uri->data[i];
        if (byte < 0x20u || byte > 0x7Eu || byte == (uint8_t)'"' || byte == (uint8_t)'\\')
        {
            return false;
        }
    }
    return true;
}

/* subjectAltName OID 2.5.29.17 */
static const uint8_t g_oid_subject_alt_name[] = {0x55u, 0x1Du, 0x11u};

static security_cert_uri_result_t check_uri(const uint8_t *der,
                                            size_t der_length,
                                            const char *expected_uri,
                                            char *out_first_uri,
                                            size_t out_first_uri_size)
{
    der_cursor_t tbs, validity, field, extensions, extension_list, general_names;
    size_t expected_length;
    bool have_san = false;
    bool have_uri = false;
    bool matched = false;
    uint8_t tag = 0u;

    if (out_first_uri != NULL && out_first_uri_size > 0u)
    {
        out_first_uri[0] = '\0';
    }
    if (expected_uri == NULL || !der_tbs_after_validity(der, der_length, true, &tbs, &validity) ||
        !der_expect(&tbs, DER_TAG_SEQUENCE, &field) ||  /* subject */
        !der_expect(&tbs, DER_TAG_SEQUENCE, &field))    /* subjectPublicKeyInfo */
    {
        return SECURITY_CERT_URI_MALFORMED;
    }
    expected_length = strlen(expected_uri);

    /* Optional issuerUniqueID [1] / subjectUniqueID [2], then extensions [3]. */
    while (tbs.length > 0u)
    {
        if (!der_next(&tbs, &tag, &field))
        {
            return SECURITY_CERT_URI_MALFORMED;
        }
        if (tag != DER_TAG_EXTENSIONS)
        {
            continue;
        }
        extensions = field;
        if (!der_expect(&extensions, DER_TAG_SEQUENCE, &extension_list) || extensions.length != 0u)
        {
            return SECURITY_CERT_URI_MALFORMED;
        }
        while (extension_list.length > 0u)
        {
            der_cursor_t extension, oid, value;

            if (!der_expect(&extension_list, DER_TAG_SEQUENCE, &extension) ||
                !der_expect(&extension, DER_TAG_OID, &oid))
            {
                return SECURITY_CERT_URI_MALFORMED;
            }
            if (extension.length > 0u && extension.data[0] == DER_TAG_BOOLEAN &&
                !der_expect(&extension, DER_TAG_BOOLEAN, &field))
            {
                return SECURITY_CERT_URI_MALFORMED;
            }
            if (!der_expect(&extension, DER_TAG_OCTET_STRING, &value) || extension.length != 0u)
            {
                return SECURITY_CERT_URI_MALFORMED;
            }
            if (oid.length != sizeof(g_oid_subject_alt_name) ||
                memcmp(oid.data, g_oid_subject_alt_name, sizeof(g_oid_subject_alt_name)) != 0)
            {
                continue;
            }
            if (have_san || !der_expect(&value, DER_TAG_SEQUENCE, &general_names) || value.length != 0u)
            {
                return SECURITY_CERT_URI_MALFORMED; /* duplicate extension or bad GeneralNames */
            }
            have_san = true;
            while (general_names.length > 0u)
            {
                der_cursor_t name;

                if (!der_next(&general_names, &tag, &name))
                {
                    return SECURITY_CERT_URI_MALFORMED;
                }
                if (tag != DER_TAG_GENERAL_NAME_URI)
                {
                    continue;
                }
                if (!have_uri && out_first_uri != NULL && name.length < out_first_uri_size &&
                    uri_is_display_safe(&name))
                {
                    memcpy(out_first_uri, name.data, name.length);
                    out_first_uri[name.length] = '\0';
                }
                have_uri = true;
                if (name.length == expected_length && memcmp(name.data, expected_uri, expected_length) == 0)
                {
                    matched = true;
                }
            }
        }
    }

    if (matched)
    {
        return SECURITY_CERT_URI_MATCH;
    }
    return have_uri ? SECURITY_CERT_URI_MISMATCH : SECURITY_CERT_URI_ABSENT;
}

security_cert_uri_result_t security_certificate_check_uri(const uint8_t *der,
                                                          size_t der_length,
                                                          const char *expected_uri,
                                                          char *out_first_uri,
                                                          size_t out_first_uri_size)
{
    const security_cert_uri_result_t result =
        check_uri(der, der_length, expected_uri, out_first_uri, out_first_uri_size);

    /* A malformed certificate never displays a URI found before the defect. */
    if (result == SECURITY_CERT_URI_MALFORMED && out_first_uri != NULL && out_first_uri_size > 0u)
    {
        out_first_uri[0] = '\0';
    }
    return result;
}

const char *security_cert_uri_result_to_string(security_cert_uri_result_t result)
{
    switch (result)
    {
    case SECURITY_CERT_URI_MATCH:
        return "match";
    case SECURITY_CERT_URI_MISMATCH:
        return "mismatch";
    case SECURITY_CERT_URI_ABSENT:
        return "absent";
    case SECURITY_CERT_URI_MALFORMED:
    default:
        return "malformed";
    }
}
