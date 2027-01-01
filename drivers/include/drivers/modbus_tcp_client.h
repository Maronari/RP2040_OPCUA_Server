#ifndef DRIVERS_MODBUS_TCP_CLIENT_H
#define DRIVERS_MODBUS_TCP_CLIENT_H

#include "drivers/modbus_tcp.h"

#define MB_PEERS 2u
#define MB_CONNECT_MS 400u
#define MB_REPLY_MS 120u
#define MB_CLOSE_MS 40u

typedef struct
{
    uint8_t ip[4], unit;
    uint16_t port;
} mb_endpoint_t;

typedef enum
{
    MB_DOWN, MB_CONNECTING, MB_READY, MB_SENDING, MB_WAITING, MB_BACKOFF
} mb_phase_t;

typedef enum
{
    MB_NONE, MB_READ, MB_EXCEPTION, MB_TIMEOUT, MB_RESET, MB_BAD_FRAME,
    MB_NO_RESOURCE, MB_NETWORK_CHANGED, MB_INVALID, MB_BUSY
} mb_event_t;

#define MB_WRITE_STARVED (-2)

/* Called serially by the transport owner. Open initiates a connection.
 * Write returns accepted bytes, zero while an earlier request awaits its
 * ACK, MB_WRITE_STARVED for a local shortage, other negatives on failure.
 * Close synchronously detaches all callbacks, including on partial open. */
typedef struct
{
    mb_event_t (*open)(void *ctx, const mb_endpoint_t *endpoint);
    int (*write)(void *ctx, const uint8_t *bytes, size_t count);
    void (*close)(void *ctx);
} mb_io_t;

typedef struct
{
    modbus_tcp_t codec;
    mb_endpoint_t endpoint;
    uint32_t generation, started, delay, received;
    uint16_t next_id;
    uint8_t sent;
    bool starved; /* The unsent request has met only a local shortage. */
    mb_phase_t phase;
    mb_event_t event;
} mb_client_t;

/* Zero-initialized, single owner. io and ctx are borrowed for one call.
 * The owner consumes event before the next grant. Callbacks carry the
 * generation captured on open. A valid reply remains until the next read. */
void mb_client_step(mb_client_t *c, const mb_io_t *io, void *ctx,
                    const modbus_tcp_request_t *read, uint32_t posted, uint32_t now);
void mb_client_connected(mb_client_t *c, uint32_t generation, uint32_t now);
void mb_client_receive(mb_client_t *c, uint32_t generation, const uint8_t *data,
                       size_t count, uint32_t now);
void mb_client_fail(mb_client_t *c, mb_event_t reason, uint32_t now);
/* The peer ended the stream. Keeps an unconsumed reply. A FIN after a good
 * read ends that exchange without an event. Anything else is MB_RESET. */
void mb_client_closed(mb_client_t *c, bool orderly, uint32_t now);

#endif
