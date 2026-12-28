#ifndef SUPERVISION_TEST_FREERTOS_H
#define SUPERVISION_TEST_FREERTOS_H
#include <stdint.h>
#define configTICK_RATE_HZ 1000
typedef uint32_t TickType_t;
void test_enter(void);
void test_exit(void);
#define taskENTER_CRITICAL() test_enter()
#define taskEXIT_CRITICAL() test_exit()
#endif
