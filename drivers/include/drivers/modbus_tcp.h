#ifndef DRIVERS_MODBUS_TCP_H
#define DRIVERS_MODBUS_TCP_H

#include "drivers/modbus_registers.h"

#define MODBUS_TCP_REQUEST_BYTES 12u
#define MODBUS_TCP_REPLY_BYTES (9u + 2u * MODBUS_MAX_REGISTERS)

typedef struct
{
    uint16_t transaction, address, count;
    uint8_t unit, function;
} modbus_tcp_request_t;

typedef enum
{
    MODBUS_TCP_IDLE, MODBUS_TCP_PENDING, MODBUS_TCP_OK, MODBUS_TCP_EXCEPTION,
    MODBUS_TCP_BUSY, MODBUS_TCP_INVALID, MODBUS_TCP_FRAME_ERROR
} modbus_tcp_result_t;

/* Zero-initialize per stream. The caller owns request IDs, deadlines and
 * connection lifetime. Only tx after begin and exception_code after an
 * exception are outputs. Feed input must not overlap this storage. */
typedef struct
{
    uint8_t tx[MODBUS_TCP_REQUEST_BYTES];
    uint8_t frame[MODBUS_TCP_REPLY_BYTES];
    uint8_t used, expected, exception_code;
    modbus_tcp_result_t result;
} modbus_tcp_t;

/* PENDING starts a read and replaces the previous reply. BUSY leaves
 * an outstanding request intact. Reset to zero only on stream replacement. */
modbus_tcp_result_t modbus_tcp_begin(modbus_tcp_t *codec, const modbus_tcp_request_t *request);
/* One delivery or fragment at a time. Zero bytes denotes EOF. FRAME_ERROR
 * poisons the stream, including excess data after an otherwise valid ADU. */
modbus_tcp_result_t modbus_tcp_feed(modbus_tcp_t *codec, const uint8_t *data, size_t bytes);
/* Decode individual points only after OK. Failures leave *value unchanged. */
modbus_register_result_t modbus_tcp_decode(const modbus_tcp_t *codec,
                                         const modbus_register_point_t *point, double *value);

#endif
