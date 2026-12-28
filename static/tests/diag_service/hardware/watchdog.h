#ifndef DIAG_SERVICE_TEST_WATCHDOG_H
#define DIAG_SERVICE_TEST_WATCHDOG_H

#include <stdbool.h>
#include <stdint.h>

bool watchdog_caused_reboot(void);
uint32_t watchdog_get_time_remaining_us(void);
void watchdog_enable(uint32_t ms, bool pause);
void watchdog_update(void);
void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms);

#endif
