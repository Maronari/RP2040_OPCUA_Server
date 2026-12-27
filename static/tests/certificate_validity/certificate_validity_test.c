/*
 * Host harness for services/src/security_certificate_validity.c (v0.6.1 P4).
 * Driven by static/tools/test_certificate_validity.py:
 *   read  <der>                    -> "<not_before> <not_after>" or "malformed"
 *   check <der> <trusted> <now>    -> security_cert_validity_to_string(result)
 *   uri   <der> <expected>         -> "<result> [<first uri>]" (ApplicationUri U2/U3)
 *   fuzz  <der>                    -> every strict prefix and every single-bit
 *                                     flip is parsed without a memory error;
 *                                     prefixes must all be rejected.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "services/security_certificate_validity.h"

static uint8_t *load(const char *path, size_t *out_length)
{
    FILE *file = fopen(path, "rb");
    uint8_t *buffer;
    long size;

    if (file == NULL || fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) <= 0 ||
        fseek(file, 0, SEEK_SET) != 0)
    {
        fprintf(stderr, "cannot read %s\n", path);
        exit(2);
    }
    buffer = (uint8_t *)malloc((size_t)size);
    if (buffer == NULL || fread(buffer, 1u, (size_t)size, file) != (size_t)size)
    {
        fprintf(stderr, "cannot read %s\n", path);
        exit(2);
    }
    fclose(file);
    *out_length = (size_t)size;
    return buffer;
}

static int fuzz(const uint8_t *der, size_t length)
{
    int64_t before = 0, after = 0;

    for (size_t cut = 0u; cut < length; ++cut)
    {
        /* Exact-size heap copy so ASan reports any read past the prefix. */
        uint8_t *prefix = (uint8_t *)malloc(cut == 0u ? 1u : cut);
        memcpy(prefix, der, cut);
        char first_uri[64];
        if (security_certificate_read_validity(prefix, cut, &before, &after) ||
            security_certificate_check_validity(prefix, cut, true, 0) != SECURITY_CERT_VALIDITY_MALFORMED ||
            security_certificate_check_uri(prefix, cut, "urn:x", first_uri, sizeof(first_uri)) !=
                SECURITY_CERT_URI_MALFORMED || first_uri[0] != '\0')
        {
            fprintf(stderr, "prefix of %zu bytes accepted\n", cut);
            free(prefix);
            return 1;
        }
        free(prefix);
    }
    for (size_t bit = 0u; bit < length * 8u; ++bit)
    {
        uint8_t *copy = (uint8_t *)malloc(length);
        memcpy(copy, der, length);
        copy[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        char first_uri[16];
        (void)security_certificate_read_validity(copy, length, &before, &after);
        (void)security_certificate_check_validity(copy, length, true, 0);
        (void)security_certificate_check_uri(copy, length, "urn:x", first_uri, sizeof(first_uri));
        if (strlen(first_uri) >= sizeof(first_uri))
        {
            fprintf(stderr, "display URI not terminated\n");
            free(copy);
            return 1;
        }
        free(copy);
    }
    if (security_certificate_read_validity(NULL, length, &before, &after) ||
        security_certificate_read_validity(der, length, NULL, &after) ||
        security_certificate_check_validity(NULL, 0u, false, 0) != SECURITY_CERT_VALIDITY_MALFORMED ||
        security_certificate_check_uri(NULL, length, "urn:x", NULL, 0u) != SECURITY_CERT_URI_MALFORMED ||
        security_certificate_check_uri(der, length, NULL, NULL, 0u) != SECURITY_CERT_URI_MALFORMED)
    {
        fprintf(stderr, "NULL input accepted\n");
        return 1;
    }
    printf("fuzzed %zu prefixes and %zu bit flips\n", length, length * 8u);
    return 0;
}

int main(int argc, char **argv)
{
    size_t length = 0u;
    uint8_t *der;
    int status = 0;

    if (argc < 3)
    {
        return 2;
    }
    der = load(argv[2], &length);
    if (strcmp(argv[1], "read") == 0)
    {
        int64_t before = 0, after = 0;
        if (security_certificate_read_validity(der, length, &before, &after))
        {
            printf("%lld %lld\n", (long long)before, (long long)after);
        }
        else
        {
            printf("malformed\n");
        }
    }
    else if (strcmp(argv[1], "check") == 0 && argc == 5)
    {
        const security_cert_validity_t result =
            security_certificate_check_validity(der, length, strcmp(argv[3], "1") == 0, strtoll(argv[4], NULL, 10));
        printf("%s %d\n", security_cert_validity_to_string(result), security_cert_validity_rejects(result) ? 1 : 0);
    }
    else if (strcmp(argv[1], "uri") == 0 && argc == 4)
    {
        char first_uri[128];
        const security_cert_uri_result_t result =
            security_certificate_check_uri(der, length, argv[3], first_uri, sizeof(first_uri));
        printf("%s [%s]\n", security_cert_uri_result_to_string(result), first_uri);
    }
    else if (strcmp(argv[1], "fuzz") == 0)
    {
        status = fuzz(der, length);
    }
    else
    {
        status = 2;
    }
    free(der);
    return status;
}
