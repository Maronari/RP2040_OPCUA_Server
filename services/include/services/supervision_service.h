#ifndef SERVICES_SUPERVISION_SERVICE_H
#define SERVICES_SUPERVISION_SERVICE_H

#include <stdbool.h>
#include <stdint.h>

typedef enum
{
    SUPERVISION_NETWORK,
    SUPERVISION_ACQUISITION,
    SUPERVISION_TIME,
    SUPERVISION_ALARM,
    SUPERVISION_HISTORY,
    SUPERVISION_STORAGE,
    SUPERVISION_OPCUA,
    SUPERVISION_COUNT
} supervision_owner_t;

typedef struct
{
    uint32_t startup_ms;
    uint32_t deadline_ms;
    bool critical;
} supervision_limit_t;

/* Bit i identifies owner i. Pending owners are still within startup grace.
 * A degraded report proves local progress despite an external outage. */
typedef struct
{
    uint32_t pending;
    uint32_t degraded;
    uint32_t expired;
    bool feed_permitted;
} supervision_decision_t;

/* Task context only. Start once per boot before allowing runtime feeds.
 * Supply one limit per owner, in enum order, with at least one critical
 * owner. Each interval must be in [1, INT32_MAX] ms. Limits are copied.
 * A deadline expires at equality. Critical expiry persists until reset. */
bool supervision_start(const supervision_limit_t limits[SUPERVISION_COUNT]);

/* Start only after OTA releases ownership. The network-only diagnostic
 * image omits OpcUaTask. All other profiles require every worker. */
bool supervision_start_runtime(bool opcua_enabled);

/* OpcUaTask only. A second request before a completed iteration cannot
 * extend the rebuild deadline. A missed deadline cannot be recovered. */
bool supervision_begin_opcua_restart(void);

/* Only the owning worker reports completed work or a bounded idle check.
 * False means rejected, including a late report after critical expiry. */
bool supervision_report(supervision_owner_t owner, bool degraded);

/* Poll regularly, at least once per half tick range. The result is a
 * point-in-time decision for the current feed only. Before start it denies. */
supervision_decision_t supervision_evaluate(void);

#endif
