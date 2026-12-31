#pragma once
#include <stdint.h>
uint32_t save_and_disable_interrupts(void);
void restore_interrupts(uint32_t state);
static inline void hw_clear_bits(uint32_t *reg, uint32_t bits) { *reg &= ~bits; }
static inline void hw_set_bits(uint32_t *reg, uint32_t bits) { *reg |= bits; }
