#ifndef SECURITY_STORE_ROTATION_SHA1_STUB_H
#define SECURITY_STORE_ROTATION_SHA1_STUB_H
#include <stddef.h>
int mbedtls_sha1(const unsigned char *input, size_t ilen, unsigned char output[20]);
#endif
