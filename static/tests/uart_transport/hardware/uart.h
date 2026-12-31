#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct
{
    uint32_t dr, fr;
    bool enabled, writable, rx_irq;
    unsigned available;
} uart_inst_t;
extern uart_inst_t test_ports[2];
#define uart0 (&test_ports[0])
#define uart1 (&test_ports[1])
#define UART_IRQ_NUM(u) ((u) == uart1 ? 1u : 0u)
#define UART_UARTFR_BUSY_BITS 8u
#define UART_UARTDR_OE_BITS 0x800u
#define UART_UARTDR_BE_BITS 0x400u
#define UART_UARTDR_PE_BITS 0x200u
#define UART_UARTDR_FE_BITS 0x100u
typedef enum { UART_PARITY_NONE, UART_PARITY_ODD, UART_PARITY_EVEN } uart_parity_t;
static inline uart_inst_t *uart_get_hw(uart_inst_t *u) { return u; }
static inline bool uart_is_enabled(uart_inst_t *u) { return u->enabled; }
static inline bool uart_is_writable(uart_inst_t *u) { return u->writable; }
static inline bool uart_is_readable(uart_inst_t *u)
{
    if (!u->available) return false;
    --u->available;
    return true;
}
unsigned uart_init(uart_inst_t *u, unsigned baud);
void uart_deinit(uart_inst_t *u);
void uart_set_format(uart_inst_t *u, unsigned bits, unsigned stops, uart_parity_t parity);
void uart_set_fifo_enabled(uart_inst_t *u, bool enabled);
void uart_set_irqs_enabled(uart_inst_t *u, bool rx, bool tx);
