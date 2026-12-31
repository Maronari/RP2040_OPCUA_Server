#ifndef DRIVERS_MODBUS_RTU_CONFIG_H
#define DRIVERS_MODBUS_RTU_CONFIG_H

#include <stdint.h>

#define MODBUS_RTU_POINTS 8u

/* Runtime input. The transport is shared by all referenced mapping indices. */
typedef struct
{
    uint16_t address;
    uint8_t slave, function, type, width, byte_order, word_order;
} modbus_rtu_mapping_t;

typedef struct
{
    uint32_t baud;
    uint8_t parity, stops, reserved[2];
    modbus_rtu_mapping_t points[MODBUS_RTU_POINTS];
} modbus_rtu_config_t;

#endif
