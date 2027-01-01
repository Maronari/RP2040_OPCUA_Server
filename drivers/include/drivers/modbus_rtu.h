#ifndef DRIVERS_MODBUS_RTU_H
#define DRIVERS_MODBUS_RTU_H

#include "drivers/modbus_registers.h"
#include "drivers/uart_transport.h"

#define MODBUS_RTU_MAX_REGISTERS MODBUS_MAX_REGISTERS
#define MODBUS_RTU_REPLY_BYTES (5u + 2u * MODBUS_RTU_MAX_REGISTERS)

typedef enum
{
    RTU_IDLE, RTU_PENDING, RTU_OK, RTU_INVALID, RTU_BUSY, RTU_BUS_BUSY,
    RTU_TRANSPORT_ERROR, RTU_TIMEOUT, RTU_GAP, RTU_LENGTH, RTU_CRC,
    RTU_FOREIGN, RTU_EXCEPTION, RTU_NONFINITE
} modbus_rtu_result_t;

typedef enum
{
    RTU_U16 = MODBUS_U16, RTU_I16 = MODBUS_I16, RTU_U32 = MODBUS_U32,
    RTU_I32 = MODBUS_I32, RTU_F32 = MODBUS_F32
} modbus_rtu_type_t;

typedef struct
{
    uint8_t slave, function;
    uint16_t address, count;
} modbus_rtu_request_t;

typedef modbus_register_point_t modbus_rtu_point_t;

/* One instance per exclusively owned bus. Caller storage, no allocation.
 * The copied handle's vtable and context must outlive the master. Only
 * exception_code after RTU_EXCEPTION is public diagnostic data. */
typedef struct
{
    uart_bus_t bus;
    modbus_rtu_request_t request;
    uint64_t phase_us, last_us, retry_us, reply_us;
    uint32_t character_us, gap_us, silence_us;
    enum { RTU_REST, RTU_WAIT_IDLE, RTU_SEND, RTU_RECEIVE } phase;
    modbus_rtu_result_t result;
    uint8_t exception_code, used;
    uint8_t frame[MODBUS_RTU_REPLY_BYTES];
} modbus_rtu_t;

/* Initialize once on a newly opened, timed 11-bit-character bus. */
bool modbus_rtu_init(modbus_rtu_t *master, const uart_bus_t *bus, uint32_t baud);
/* PENDING accepts a copied request. BUSY rejects overlap or quarantine.
 * Poll without blocking until terminal. A transport TX fault requires
 * closing and reopening the binding. No retries occur inside the master. */
modbus_rtu_result_t modbus_rtu_begin(modbus_rtu_t *master, const modbus_rtu_request_t *request);
modbus_rtu_result_t modbus_rtu_poll(modbus_rtu_t *master);
/* Available only for the last complete valid reply, until the next
 * accepted request. Every failure leaves *value unchanged. */
modbus_rtu_result_t modbus_rtu_decode(const modbus_rtu_t *master,
                                      const modbus_rtu_point_t *point, double *value);

#endif
