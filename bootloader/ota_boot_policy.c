#include "ota_boot_policy.h"

#include <string.h>

bool __attribute__((weak)) ota_boot_policy_get(ota_verifier_policy_t *out_policy)
{
    if (out_policy != NULL)
    {
        memset(out_policy, 0, sizeof(*out_policy));
    }
    return false;
}
