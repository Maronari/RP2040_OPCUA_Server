#pragma once
#include <stdbool.h>
#include <stdint.h>

uint32_t watchdog_get_time_remaining_us(void);
void watchdog_update(void);
void watchdog_enable(uint32_t ms, bool pause);
void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t ms);
