#include "drivers/modbus_tcp_client.h"

/* Invalidate immediately. The raw callback or grant that observed failure
 * must detach the PCB before returning to the core. */
void mb_client_fail(mb_client_t *c, mb_event_t reason, uint32_t now)
{
    ++c->generation;
    c->phase = MB_BACKOFF;
    c->event = reason;
    c->started = now;
    c->delay = !c->delay ? 500u : c->delay < 8000u ? 2u * c->delay : 8000u;
    c->codec = (modbus_tcp_t){0};
}

void mb_client_connected(mb_client_t *c, uint32_t generation, uint32_t now)
{
    if (generation != c->generation || c->phase != MB_CONNECTING)
        return;
    if (now - c->started >= MB_CONNECT_MS)
        mb_client_fail(c, MB_TIMEOUT, now);
    else
        c->phase = MB_READY;
}

void mb_client_receive(mb_client_t *c, uint32_t generation, const uint8_t *data,
                       size_t count, uint32_t now)
{
    if (generation != c->generation)
        return;
    if (c->phase != MB_WAITING || now - c->started >= MB_REPLY_MS)
    {
        mb_client_fail(c, c->phase == MB_WAITING ? MB_TIMEOUT : MB_BAD_FRAME, now);
        return;
    }
    const modbus_tcp_result_t result = modbus_tcp_feed(&c->codec, data, count);
    if (result == MODBUS_TCP_PENDING)
        return;
    if (result != MODBUS_TCP_OK && result != MODBUS_TCP_EXCEPTION)
    {
        mb_client_fail(c, MB_BAD_FRAME, now);
        return;
    }
    c->received = now;
    c->phase = MB_READY;
    c->event = result == MODBUS_TCP_OK ? MB_READ : MB_EXCEPTION;
    if (result == MODBUS_TCP_OK)
        c->delay = 0;
}

static void transmit(mb_client_t *c, const mb_io_t *io, void *ctx, uint32_t now)
{
    const size_t left = sizeof(c->codec.tx) - c->sent;
    const int n = io->write(ctx, c->codec.tx + c->sent, left);
    if (n < 0 || (size_t)n > left)
    {
        mb_client_fail(c, MB_RESET, now);
        return;
    }
    c->sent += (uint8_t)n;
    if (c->sent == sizeof(c->codec.tx))
        c->phase = MB_WAITING;
}

static void start_read(mb_client_t *c, const modbus_tcp_request_t *r, uint32_t now)
{
    modbus_tcp_request_t wire = *r;
    wire.transaction = c->next_id;
    wire.unit = c->endpoint.unit;
    if (modbus_tcp_begin(&c->codec, &wire) != MODBUS_TCP_PENDING)
    {
        c->event = MB_INVALID;
        return;
    }
    ++c->next_id;
    c->sent = 0;
    c->started = now;
    c->phase = MB_SENDING;
}

static void connect_peer(mb_client_t *c, const mb_io_t *io, void *ctx, uint32_t posted, uint32_t now)
{
    if (now - posted >= MB_CONNECT_MS)
    {
        mb_client_fail(c, MB_TIMEOUT, now);
        return;
    }
    ++c->generation;
    c->started = posted;
    c->phase = MB_CONNECTING;
    const mb_event_t error = io->open(ctx, &c->endpoint);
    if (error != MB_NONE)
        mb_client_fail(c, error, now);
}

static void advance_phase(mb_client_t *c, const mb_io_t *io, void *ctx,
                          const modbus_tcp_request_t *read, uint32_t posted, uint32_t now)
{
    switch (c->phase)
    {
        case MB_BACKOFF:
            if (now - c->started < c->delay)
                break;
            /* fall through */
        case MB_DOWN:
            connect_peer(c, io, ctx, posted, now);
            break;
        case MB_CONNECTING:
            if (now - c->started >= MB_CONNECT_MS)
                mb_client_fail(c, MB_TIMEOUT, now);
            break;
        case MB_READY:
            if (!read)
                return;
            start_read(c, read, posted);
            if (c->event == MB_INVALID)
                return;
            /* fall through */
        case MB_SENDING:
        case MB_WAITING:
            if (now - c->started >= MB_REPLY_MS)
                mb_client_fail(c, MB_TIMEOUT, now);
            else if (c->phase == MB_SENDING)
                transmit(c, io, ctx, now);
            break;
    }
}

void mb_client_step(mb_client_t *c, const mb_io_t *io, void *ctx,
                    const modbus_tcp_request_t *read, uint32_t posted, uint32_t now)
{
    if (c->event != MB_NONE)
        return;
    const bool busy = read && c->phase != MB_READY;
    advance_phase(c, io, ctx, read, posted, now);
    if (c->event != MB_NONE)
        io->close(ctx);
    else if (busy)
        c->event = MB_BUSY;
}
