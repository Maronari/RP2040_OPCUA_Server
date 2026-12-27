/**
 * @file
 * @brief Bounded X.509 readers: v0.6.1 P4 (docs/security-operations-policy.md)
 * client certificate notBefore/notAfter check, enforced only while wall time
 * is trusted, and the subjectAltName URI comparison of the ApplicationUri
 * follow-up.
 *
 * The reference mbedTLS configuration has no `MBEDTLS_HAVE_TIME_DATE`, so
 * open62541's own validity step never rejects.  This module reads the X.509
 * validity period with a bounded DER walker (no allocation, no recursion,
 * no open62541 or mbedTLS types) and compares it with UTC seconds.
 *
 * Time trust: the caller passes `time_trusted` only while the time service
 * reports quality GOOD (SNTP has set the RTC this boot).  Without trusted
 * time the period is still parsed (a malformed certificate fails closed) but
 * not compared.  Trust still comes only from the trust list: a spoofed
 * time source can at worst return to the pre-v0.6.1 behaviour (period not
 * enforced) for a certificate that is already trusted, or deny service by
 * moving time outside the period; it never admits an untrusted certificate.
 */
#ifndef SERVICES_SECURITY_CERTIFICATE_VALIDITY_H
#define SERVICES_SECURITY_CERTIFICATE_VALIDITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum
{
    SECURITY_CERT_VALIDITY_VALID = 0,
    /** Parsed, not compared: wall time is not trusted (accepted, diagnosed). */
    SECURITY_CERT_VALIDITY_NOT_CHECKED_TIME_UNTRUSTED = 1,
    SECURITY_CERT_VALIDITY_NOT_YET_VALID = 2,
    SECURITY_CERT_VALIDITY_EXPIRED = 3,
    /** No parsable validity period: always rejected. */
    SECURITY_CERT_VALIDITY_MALFORMED = 4
} security_cert_validity_t;

/**
 * @brief Reads notBefore/notAfter (UTCTime or GeneralizedTime, RFC 5280
 * form `...Z` with seconds) from a DER X.509 certificate as Unix seconds.
 * @return false if the input is NULL, truncated, not a certificate, or a
 * time field is not a valid RFC 5280 UTC time; outputs are then untouched.
 */
bool security_certificate_read_validity(const uint8_t *der,
                                        size_t der_length,
                                        int64_t *out_not_before_s,
                                        int64_t *out_not_after_s);

/**
 * @brief Classifies @p der against @p now_unix_s.  Both period bounds are
 * inclusive (RFC 5280 4.1.2.5).
 */
security_cert_validity_t security_certificate_check_validity(const uint8_t *der,
                                                             size_t der_length,
                                                             bool time_trusted,
                                                             int64_t now_unix_s);

/** @return a static lower-case token for audit details; never NULL. */
const char *security_cert_validity_to_string(security_cert_validity_t result);

/*
 * v0.6.1 ApplicationUri follow-up (U2/U3, releases/v0.6.1-application-uri-design.md):
 * URI entries of the subjectAltName extension.  The match rule is the one
 * open62541 applies (`UA_CertificateUtils_verifyApplicationUri`): the
 * certificate matches when any URI entry equals the expected string exactly.
 */
typedef enum
{
    SECURITY_CERT_URI_MATCH = 0,
    /** At least one URI entry, none equal to the expected URI. */
    SECURITY_CERT_URI_MISMATCH = 1,
    /** Parsable certificate without a URI entry (for example the bootstrap identity). */
    SECURITY_CERT_URI_ABSENT = 2,
    SECURITY_CERT_URI_MALFORMED = 3
} security_cert_uri_result_t;

/**
 * @brief Compares the URI entries of a DER certificate's subjectAltName with
 * @p expected_uri (NUL-terminated).
 *
 * @param out_first_uri Optional (may be NULL): receives the first URI entry
 * for display, NUL-terminated.  It is left empty when the entry does not fit
 * in @p out_first_uri_size or contains a byte outside printable ASCII, `"`
 * or `\`, so the text is always safe to embed in a JSON string.  It is always empty
 * when the result is MALFORMED.
 * @return MALFORMED for NULL/unparsable input or a duplicate subjectAltName
 * extension; otherwise MATCH, MISMATCH or ABSENT.
 */
security_cert_uri_result_t security_certificate_check_uri(const uint8_t *der,
                                                          size_t der_length,
                                                          const char *expected_uri,
                                                          char *out_first_uri,
                                                          size_t out_first_uri_size);

/** @return a static lower-case token; never NULL. */
const char *security_cert_uri_result_to_string(security_cert_uri_result_t result);

/** @return true when the connection must be refused. */
static inline bool security_cert_validity_rejects(security_cert_validity_t result)
{
    return result == SECURITY_CERT_VALIDITY_NOT_YET_VALID ||
           result == SECURITY_CERT_VALIDITY_EXPIRED ||
           result == SECURITY_CERT_VALIDITY_MALFORMED;
}

#endif
