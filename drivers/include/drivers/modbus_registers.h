#ifndef DRIVERS_MODBUS_REGISTERS_H
#define DRIVERS_MODBUS_REGISTERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MODBUS_MAX_REGISTERS 16u

typedef enum
{
    MODBUS_U16 = 0, MODBUS_I16 = 1, MODBUS_U32 = 2, MODBUS_I32 = 3, MODBUS_F32 = 4
} modbus_register_type_t;

/* Absolute wire address. Order 0 is high first, 1 low first. */
typedef struct
{
    uint16_t address;
    uint8_t type, width, byte_order, word_order;
    double scale, offset;
} modbus_register_point_t;

typedef enum
{
    MODBUS_REGISTER_OK, MODBUS_REGISTER_INVALID, MODBUS_REGISTER_NONFINITE
} modbus_register_result_t;

bool modbus_read_valid(uint8_t function, uint16_t address, uint16_t count);
bool modbus_point_valid(const modbus_register_point_t *point);
bool modbus_period_valid(uint32_t period_ms);
/* Data contains only register bytes from a verified response. Neither
 * the input nor the output is retained. Failure leaves *value unchanged. */
modbus_register_result_t modbus_register_decode(const uint8_t *data, size_t bytes, uint16_t start,
                                               const modbus_register_point_t *point, double *value);

#endif
