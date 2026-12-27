/* Host stub: only a terminated PEM fixture supplies an expiry for the restart test. */
#ifndef SECURITY_STORE_ROTATION_X509_STUB_H
#define SECURITY_STORE_ROTATION_X509_STUB_H
#include <stddef.h>
#define MBEDTLS_ERR_X509_ALLOC_FAILED -0x2880
typedef struct { int year, mon, day, hour, min, sec; } mbedtls_x509_time;
typedef struct { const unsigned char *p; size_t len; } mbedtls_x509_buf;
typedef struct mbedtls_x509_crt
{
    mbedtls_x509_buf raw;
    mbedtls_x509_time valid_from;
    mbedtls_x509_time valid_to;
    struct mbedtls_x509_crt *next;
} mbedtls_x509_crt;
void mbedtls_x509_crt_init(mbedtls_x509_crt *crt);
void mbedtls_x509_crt_free(mbedtls_x509_crt *crt);
int mbedtls_x509_crt_parse(mbedtls_x509_crt *chain, const unsigned char *buf, size_t buflen);
#endif
