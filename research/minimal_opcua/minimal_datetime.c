/*
 * The production datetime adapter deliberately depends on time_service.
 * The research image has no time service, configuration or NTP task.  A
 * UTC is unavailable. Preserve the port's explicit unknown-DateTime behavior;
 * open62541's separate monotonic clock still drives interval bookkeeping.
 */
#include "rp2_ua_datetime_clock.h"

bool
rp2_ua_datetime_now(int64_t *out_datetime_100ns)
{
    (void)out_datetime_100ns;
    return false;
}
