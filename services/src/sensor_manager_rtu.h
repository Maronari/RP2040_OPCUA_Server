/* Internal runtime handoff. No Flash layout or public OPC UA entry point. */
#ifndef SENSOR_MANAGER_RTU_H
#define SENSOR_MANAGER_RTU_H

#include "services/sensor_manager.h"
#include "drivers/modbus_rtu_channel_driver.h"

bool sensor_manager_activate_mapped_config(const device_profile_config_t *candidate,
                                           uint32_t revision, const modbus_rtu_config_t *mapping);
#endif
