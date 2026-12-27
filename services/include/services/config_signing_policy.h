/**
 * @file
 * @brief Build-time public trust policy for signed configuration packages
 * (v0.6.1 owner decision D8). Distinct from the OTA release policy: its keys
 * never authorize firmware, and OTA keys never authorize configuration.
 *
 * Exactly one provider is linked: the generated one when the build sets
 * CONFIG_SIGNING_POLICY (services/cmake/config_signing_policy.cmake), or
 * services/src/config_signing_policy_none.c, which trusts no key.
 */
#ifndef SERVICES_CONFIG_SIGNING_POLICY_H
#define SERVICES_CONFIG_SIGNING_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_SIGNING_POLICY_KEY_LIMIT 2u
#define CONFIG_SIGNING_POLICY_ID_BYTES 32u

typedef struct
{
    uint32_t key_id[CONFIG_SIGNING_POLICY_KEY_LIMIT];
    uint8_t public_key_sec1[CONFIG_SIGNING_POLICY_KEY_LIMIT][65];
    size_t key_count;
    char hardware_profile_id[CONFIG_SIGNING_POLICY_ID_BYTES];
    char firmware_profile_id[CONFIG_SIGNING_POLICY_ID_BYTES];
} config_signing_policy_t;

/**
 * @brief Copies the compiled-in policy.
 * @return false (with @p out_policy zeroed) when no policy is compiled in.
 */
bool config_signing_policy_get(config_signing_policy_t *out_policy);

#endif
