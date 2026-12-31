#ifndef MODBUS_TCP_TRANSPORT_H
#define MODBUS_TCP_TRANSPORT_H

#include "drivers/modbus_tcp_client.h"
#include <stdatomic.h>

struct tcp_pcb;
typedef struct
{
    mb_client_t client;
    struct tcp_pcb *pcb;
    uint32_t generation, epoch;
    atomic_uint invalidations;
    uint16_t unacked;
} mb_lwip_peer_t;

typedef struct
{
    uint32_t bank;
    unsigned index;
    mb_endpoint_t endpoint;
    bool read; /* Only after READY. Unit and transaction come from the client. */
    modbus_tcp_request_t request;
} mb_grant_t;

typedef struct
{
    uint32_t bank, generation, epoch, received;
    unsigned index;
    mb_phase_t phase;
    mb_event_t event;
    modbus_tcp_t codec; /* valid only for READ or EXCEPTION */
} mb_completion_t;

/* One zero-initialized, stable, caller-owned pair per active configuration.
 * Only the core touches peers. One task submits, takes and drains. Never
 * move, reset or release storage until stop returns MB_STOPPED. */
typedef struct
{
    mb_lwip_peer_t peers[MB_PEERS];
    mb_grant_t grant;
    mb_completion_t completions[MB_PEERS];
    atomic_uint state;
    atomic_bool stopping;
    uint32_t posted, stop_started, bank, epoch, online_since, completion_stamp;
    /* Task-only timestamps survive mailbox pressure independently per peer. */
    uint32_t first_post[MB_PEERS], retry_bank[MB_PEERS];
    uint32_t post_failures[MB_PEERS]; /* Task-owned saturating mailbox contention. */
    bool retry[MB_PEERS], retry_read[MB_PEERS];
    bool active, online;
} mb_transport_t;

typedef enum { MB_STOPPING, MB_STALLED, MB_STOPPED } mb_stop_t;

/* Posts are refused until lwIP runs. Retry refused posts on a later grant.
 * Use the same bank for both endpoints. Change bank for every rebind. */
bool mb_transport_post(mb_transport_t *t, const mb_grant_t *grant);
bool mb_transport_take(mb_transport_t *t, uint32_t bank, mb_completion_t *out);
/* Repeat until acknowledged, including after STALLED (quarantined). */
mb_stop_t mb_transport_stop(mb_transport_t *t);

#endif
