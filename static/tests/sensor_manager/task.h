#ifndef SENSOR_MANAGER_TEST_TASK_H
#define SENSOR_MANAGER_TEST_TASK_H

#include "FreeRTOS.h"
#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || FIRMWARE_ENABLE_COMPUTED_CHANNELS
typedef void *TaskHandle_t;
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void xTaskNotifyGiveIndexed(TaskHandle_t task, unsigned index);
uint32_t ulTaskNotifyTakeIndexed(unsigned index, int clear, TickType_t wait);
#endif
TickType_t xTaskGetTickCount(void);
void vTaskDelayUntil(TickType_t *last_wake_time, TickType_t period);
void vTaskDelay(TickType_t ticks);

#endif
