#ifndef SENSOR_MANAGER_TEST_FREERTOS_H
#define SENSOR_MANAGER_TEST_FREERTOS_H

#include <stdint.h>
#include <stddef.h>

void *pvPortMalloc(size_t size);
void vPortFree(void *pointer);

typedef uint32_t TickType_t;
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* Types used by the Device Health report's diagnostics dependency. */
#define configMAX_TASK_NAME_LEN 16u
typedef enum { eRunning, eReady, eBlocked, eSuspended, eDeleted, eInvalid } eTaskState;
#endif
#define portTICK_PERIOD_MS 1u
#define pdMS_TO_TICKS(value) (value)
#define pdTRUE 1
#define pdFALSE 0
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)

#endif
