#pragma once
#include <stdbool.h>
typedef void (*irq_handler_t)(void);
bool irq_has_shared_handler(unsigned irq);
irq_handler_t irq_get_exclusive_handler(unsigned irq);
bool irq_is_enabled(unsigned irq);
void irq_set_enabled(unsigned irq, bool enable);
void irq_set_exclusive_handler(unsigned irq, irq_handler_t handler);
void irq_remove_handler(unsigned irq, irq_handler_t handler);
void irq_clear(unsigned irq);
