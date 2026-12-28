/* Isolated service tests run without the application startup policy. */
#include "services/supervision_service.h"

bool supervision_report(supervision_owner_t owner, bool degraded)
{
    (void)owner;
    (void)degraded;
    return false;
}
