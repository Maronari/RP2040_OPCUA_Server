#ifndef DRIVERS_MODBUS_TCP_CONFIG_H
#define DRIVERS_MODBUS_TCP_CONFIG_H
#include "drivers/modbus_tcp_client.h"
#define MB_POINTS 8u
typedef struct { uint8_t ip[4]; uint16_t port; uint8_t unit, reserved; } mb_device_t;
typedef struct { uint16_t address; uint8_t endpoint, function, type, width, byte_order, word_order; } mb_mapping_t;
typedef struct { mb_device_t devices[MB_PEERS]; mb_mapping_t points[MB_POINTS]; } mb_config_t;
#endif
