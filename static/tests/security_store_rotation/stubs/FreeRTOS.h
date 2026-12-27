/* Host stub: FreeRTOS heap mapped to the C heap with live-allocation tracking. */
#ifndef SECURITY_STORE_ROTATION_FREERTOS_STUB_H
#define SECURITY_STORE_ROTATION_FREERTOS_STUB_H
#include <stddef.h>
void *pvPortMalloc(size_t size);
void vPortFree(void *pointer);
#endif
