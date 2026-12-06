#include "services/ota_boot_window.h"

/* Host suites that exercise older service behavior do not create a candidate
 * boot. The production implementation is linked by FIRMWARE_SERVICES. */
bool ota_boot_window_is_unconfirmed(void)
{
    return false;
}
