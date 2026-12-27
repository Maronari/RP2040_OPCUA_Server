/* Host stub: deterministic non-cryptographic digest with the pico_sha256 shape. */
#ifndef SECURITY_STORE_ROTATION_SHA256_STUB_H
#define SECURITY_STORE_ROTATION_SHA256_STUB_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PICO_OK 0
enum sha256_endianness { SHA256_LITTLE_ENDIAN, SHA256_BIG_ENDIAN };
typedef struct { uint8_t bytes[32]; } sha256_result_t;
typedef struct { uint64_t h; } pico_sha256_state_t;
int pico_sha256_start_blocking(pico_sha256_state_t *state, enum sha256_endianness endianness, bool use_dma);
void pico_sha256_update_blocking(pico_sha256_state_t *state, const uint8_t *data, size_t data_size_bytes);
void pico_sha256_finish(pico_sha256_state_t *state, sha256_result_t *out);
#endif
