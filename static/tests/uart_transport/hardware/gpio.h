#pragma once
#include <stdbool.h>
#define NUM_BANK0_GPIOS 48u
#define GPIO_FUNC_NULL 31u
#define GPIO_FUNC_UART 2u
#define GPIO_OUT true
unsigned gpio_get_function(unsigned pin);
void gpio_set_function(unsigned pin, unsigned fn);
void gpio_init(unsigned pin);
void gpio_deinit(unsigned pin);
void gpio_put(unsigned pin, bool value);
void gpio_set_dir(unsigned pin, bool output);
