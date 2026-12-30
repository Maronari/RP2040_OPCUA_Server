#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct
{
    uint32_t alarm[4], armed, intr, intf, inte;
} timer_hw_t;
extern timer_hw_t test_timer;
#define PICO_DEFAULT_TIMER_INSTANCE() (&test_timer)
uint64_t time_us_64(void);
int hardware_alarm_claim_unused(bool required);
void hardware_alarm_unclaim(unsigned alarm);
unsigned hardware_alarm_get_irq_num(unsigned alarm);
