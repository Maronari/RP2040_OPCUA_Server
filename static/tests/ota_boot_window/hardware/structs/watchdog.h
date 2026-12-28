#pragma once
#include <stdint.h>

#define WATCHDOG_CTRL_ENABLE_BITS (1u << 30)
#define WATCHDOG_CTRL_TRIGGER_BITS (1u << 31)
typedef struct
{
    uint32_t ctrl;
    uint32_t load;
    uint32_t scratch[8];
} mock_watchdog_t;
extern mock_watchdog_t *watchdog_hw;
