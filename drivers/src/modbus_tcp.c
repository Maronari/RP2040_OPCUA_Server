/* One outstanding FC03/04 read. No sockets, clocks or borrowed buffers. */
#include "drivers/modbus_tcp.h"
#include <string.h>

#define MBAP_BYTES 7u
#define EXCEPTION_BYTES 9u

_Static_assert(sizeof(modbus_tcp_t) <= 64u, "TCP codec storage budget");
_Static_assert(MODBUS_TCP_REPLY_BYTES == 41u, "TCP transport reply bound");

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

modbus_tcp_result_t modbus_tcp_begin(modbus_tcp_t *c, const modbus_tcp_request_t *r)
{
    if (!c || !r)
        return MODBUS_TCP_INVALID;
    if (c->result == MODBUS_TCP_PENDING)
        return MODBUS_TCP_BUSY;
    if (c->result == MODBUS_TCP_FRAME_ERROR)
        return MODBUS_TCP_FRAME_ERROR;
    if (!r->unit || (r->unit > 247u && r->unit != 255u) ||
        !modbus_read_valid(r->function, r->address, r->count))
        return MODBUS_TCP_INVALID;

    *c = (modbus_tcp_t){
        .tx = {(uint8_t)(r->transaction >> 8), (uint8_t)r->transaction, 0, 0, 0, 6,
               r->unit, r->function, (uint8_t)(r->address >> 8), (uint8_t)r->address,
               0, (uint8_t)r->count},
        .result = MODBUS_TCP_PENDING,
    };
    return c->result;
}

/* The MBAP length includes the unit byte already in the header. Derive
 * the copy limit from our request, never from an unchecked peer length. */
static bool accept_header(modbus_tcp_t *c)
{
    const uint16_t length = read_be16(c->frame + 4);
    if (memcmp(c->frame, c->tx, 4) != 0 || c->frame[6] != c->tx[6])
        return false;
    if (length != 3u && length != 3u + 2u * c->tx[11])
        return false;
    c->expected = (uint8_t)(6u + length);
    return true;
}

static modbus_tcp_result_t finish_reply(modbus_tcp_t *c)
{
    const uint8_t function = c->tx[7];
    if (c->expected == EXCEPTION_BYTES)
    {
        if (c->frame[7] != (function | 0x80u) || !c->frame[8])
            return MODBUS_TCP_FRAME_ERROR;
        c->exception_code = c->frame[8];
        return MODBUS_TCP_EXCEPTION;
    }
    if (c->frame[7] != function || c->frame[8] != 2u * c->tx[11])
        return MODBUS_TCP_FRAME_ERROR;
    return MODBUS_TCP_OK;
}

modbus_tcp_result_t modbus_tcp_feed(modbus_tcp_t *c, const uint8_t *data, size_t bytes)
{
    if (!c)
        return MODBUS_TCP_INVALID;
    if (c->result != MODBUS_TCP_PENDING || !data || !bytes || bytes > sizeof(c->frame) - c->used)
        return c->result = MODBUS_TCP_FRAME_ERROR;

    if (c->used < MBAP_BYTES)
    {
        const size_t remaining = MBAP_BYTES - c->used;
        const size_t n = bytes < remaining ? bytes : remaining;
        memcpy(c->frame + c->used, data, n);
        c->used += (uint8_t)n;
        if (c->used < MBAP_BYTES)
            return MODBUS_TCP_PENDING;
        if (!accept_header(c))
            return c->result = MODBUS_TCP_FRAME_ERROR;
        data += n;
        bytes -= n;
    }
    if (c->used + bytes > c->expected)
        return c->result = MODBUS_TCP_FRAME_ERROR;
    memcpy(c->frame + c->used, data, bytes);
    c->used += (uint8_t)bytes;
    if (c->used == c->expected)
        c->result = finish_reply(c);
    return c->result;
}

modbus_register_result_t modbus_tcp_decode(const modbus_tcp_t *c,
                                         const modbus_register_point_t *point, double *value)
{
    if (!c || c->result != MODBUS_TCP_OK)
        return MODBUS_REGISTER_INVALID;
    return modbus_register_decode(c->frame + 9u, c->used - 9u, read_be16(c->tx + 8), point, value);
}
