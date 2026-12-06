#ifndef BOOTLOADER_OTA_BOOT_POLICY_H
#define BOOTLOADER_OTA_BOOT_POLICY_H

#include <stdbool.h>

#include "ota/ota_verifier.h"

/*
 * Returns an immutable compiled verification policy.  Production builds must
 * provide this from protected provisioning.  The default implementation is
 * deliberately unavailable so an unprovisioned loader enters recovery.
 */
bool ota_boot_policy_get(ota_verifier_policy_t *out_policy);

#endif
