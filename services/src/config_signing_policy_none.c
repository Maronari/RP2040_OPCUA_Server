/**
 * @file
 * @brief Provider linked when the build sets no CONFIG_SIGNING_POLICY: no
 * configuration key is trusted, so signed imports answer NO_CONFIG_KEYS.
 */
#include "services/config_signing_policy.h"

#include <string.h>

bool config_signing_policy_get(config_signing_policy_t *out_policy)
{
    if (out_policy != NULL)
    {
        memset(out_policy, 0, sizeof(*out_policy));
    }
    return false;
}
