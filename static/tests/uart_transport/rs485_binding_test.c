/* Run the production UART and board binding with scripted IRQs and time. */
#include "industrial_board_bindings.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/uart.h"
#include <assert.h>
#include <stdio.h>

uart_inst_t test_ports[2];
timer_hw_t test_timer;
static uint64_t now;
static unsigned time_step, pins[NUM_BANK0_GPIOS], baud_error;
static bool masked, claimed, transmitting, enabled[4], shared[4], auto_tick;
static irq_handler_t handlers[4];
static unsigned stop_bits;
static uart_parity_t parity;
static uart_bus_t bus;
static rp2350_rs485_uart_state_t state;

unsigned gpio_get_function(unsigned pin) { return pins[pin]; }
void gpio_set_function(unsigned pin, unsigned fn) { pins[pin] = fn; }
void gpio_init(unsigned pin) { assert(pin == 38); pins[pin] = 5; }
void gpio_deinit(unsigned pin) { assert(!transmitting); pins[pin] = GPIO_FUNC_NULL; }
void gpio_put(unsigned pin, bool value) { assert(pin == 38); transmitting = value; }
void gpio_set_dir(unsigned pin, bool output) { assert(pin == 38 && output && !transmitting); }

bool irq_has_shared_handler(unsigned irq) { return shared[irq]; }
irq_handler_t irq_get_exclusive_handler(unsigned irq) { return handlers[irq]; }
bool irq_is_enabled(unsigned irq) { return enabled[irq]; }
void irq_set_enabled(unsigned irq, bool enable) { enabled[irq] = enable; }
void irq_set_exclusive_handler(unsigned irq, irq_handler_t handler)
{
    assert(!handlers[irq] && !shared[irq]);
    handlers[irq] = handler;
}
void irq_remove_handler(unsigned irq, irq_handler_t handler)
{
    assert(!enabled[irq] && handlers[irq] == handler);
    handlers[irq] = NULL;
}
void irq_clear(unsigned irq) { assert(irq == 1 || irq == 3); }
uint32_t save_and_disable_interrupts(void) { assert(!masked); masked = true; return 0; }
void restore_interrupts(uint32_t saved) { assert(masked && !saved); masked = false; }

uint64_t time_us_64(void)
{
    now += time_step;
    if (auto_tick && !masked && transmitting && (uint32_t)now == test_timer.alarm[2])
    {
        auto_tick = false;
        handlers[3]();
    }
    return now;
}
int hardware_alarm_claim_unused(bool required)
{
    assert(!required);
    if (claimed) return -1;
    claimed = true;
    return 2;
}
void hardware_alarm_unclaim(unsigned alarm) { assert(alarm == 2 && claimed); claimed = false; }
unsigned hardware_alarm_get_irq_num(unsigned alarm) { assert(alarm == 2); return 3; }
unsigned uart_init(uart_inst_t *u, unsigned baud)
{
    assert(u == uart1 && !u->enabled && !transmitting);
    u->enabled = u->writable = true;
    return baud + baud_error;
}
void uart_deinit(uart_inst_t *u) { assert(!transmitting); *u = (uart_inst_t){0}; }
void uart_set_format(uart_inst_t *u, unsigned bits, unsigned stops, uart_parity_t p)
{
    assert(u == uart1 && bits == 8);
    stop_bits = stops;
    parity = p;
}
void uart_set_fifo_enabled(uart_inst_t *u, bool on) { assert(u == uart1 && !on); }
void uart_set_irqs_enabled(uart_inst_t *u, bool rx, bool tx)
{
    assert(!tx);
    u->rx_irq = rx;
}

static void check_idle(void)
{
    assert(!transmitting && !claimed && !masked && !uart1->enabled && !test_timer.inte);
    assert(!handlers[1] && !handlers[3] && !enabled[1] && !enabled[3]);
    for (unsigned pin = 36; pin <= 38; ++pin) assert(pins[pin] == GPIO_FUNC_NULL);
}

static void open_port(void)
{
    assert(industrial_rs485_open(&bus, &state, 19200, RS485_EVEN, 1));
    assert(uart_bus_has_timing(&bus) && !transmitting && claimed && uart1->rx_irq);
    assert(enabled[1] && enabled[3] && handlers[1] && handlers[3]);
    assert(pins[36] == GPIO_FUNC_UART && pins[37] == GPIO_FUNC_UART);
    assert(stop_bits == 1 && parity == UART_PARITY_EVEN);
}

static void close_port(void)
{
    industrial_rs485_close(&bus);
    industrial_rs485_close(&bus);
    assert(!uart_bus_has_timing(&bus));
    check_idle();
}

static void test_claims(void)
{
    assert(industrial_board_bindings_apply());
    check_idle();
    assert(!industrial_rs485_open(NULL, &state, 9600, RS485_EVEN, 1));
    assert(!industrial_rs485_open(&bus, NULL, 9600, RS485_EVEN, 1));
    assert(!industrial_rs485_open(&bus, &state, 0, RS485_EVEN, 1));
    assert(!industrial_rs485_open(&bus, &state, 1200, RS485_EVEN, 1));
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_NONE, 0));
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_NONE, 1));
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_ODD, 2));
    assert(!industrial_rs485_open(&bus, &state, 9600, (rp2350_rs485_parity_t)3, 1));
    check_idle();
    claimed = true;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1) && claimed);
    claimed = false;
    shared[3] = true;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1) && !claimed);
    shared[3] = false;
    enabled[1] = true;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1) && enabled[1]);
    enabled[1] = false;
    uart1->enabled = true;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1) && uart1->enabled);
    uart1->enabled = false;
    pins[38] = 5;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1) && pins[38] == 5);
    pins[38] = GPIO_FUNC_NULL;
    baud_error = 100;
    assert(!industrial_rs485_open(&bus, &state, 9600, RS485_EVEN, 1));
    baud_error = 0;
    check_idle();

    const unsigned rates[] = {9600, 19200, 38400, 57600, 115200};
    for (unsigned i = 0; i < 5; ++i)
    {
        assert(industrial_rs485_open(&bus, &state, rates[i], RS485_NONE, 2));
        assert(stop_bits == 2 && parity == UART_PARITY_NONE);
        assert(!industrial_rs485_open(&bus, &state, rates[i], RS485_ODD, 1));
        assert(bus.context == &state && parity == UART_PARITY_NONE);
        close_port();
    }
    assert(industrial_rs485_open(&bus, &state, 9600, RS485_ODD, 1));
    assert(parity == UART_PARITY_ODD);
    close_port();
    rp2350_rs485_uart_config_t raw = {.uart_instance=1, .tx_gpio=36, .rx_gpio=37,
                                       .de_re_gpio=38, .baudrate_hz=9600};
    assert(rp2350_rs485_uart_init(&state, &raw));
    assert(stop_bits == 1 && parity == UART_PARITY_NONE);
    uart_bus_t legacy = {.vtbl = &rp2350_rs485_uart_vtbl, .context = &state};
    const uint8_t byte = 0x9a;
    time_step = 1;
    auto_tick = true;
    assert(uart_bus_write(&legacy, &byte, 1) && !transmitting && uart1->dr == byte);
    time_step = 0;
    rp2350_rs485_uart_deinit(&state);
    check_idle();
}

static void tick(void)
{
    assert(!masked && enabled[3] && claimed && test_timer.inte == 4);
    uint32_t delta = test_timer.alarm[2] - (uint32_t)now;
    assert(delta && delta <= 32);
    now += delta;
    handlers[3]();
}

static void test_transmit(void)
{
    uint8_t bytes[65] = {0x12, 0x34};
    uint64_t done;
    assert(!uart_bus_start(&bus, bytes, 2));
    assert(uart_bus_status(NULL, &done) == UART_BUS_TX_FAILED);
    uart_bus_abort(NULL);
    open_port();
    assert(!uart_bus_start(&bus, NULL, 1) && !uart_bus_start(&bus, bytes, 0));
    assert(!uart_bus_start(&bus, bytes, 65) && !transmitting);
    assert(uart_bus_status(&bus, &done) == UART_BUS_TX_IDLE);
    now = UINT32_MAX - 15u;
    assert(uart_bus_start(&bus, bytes, 2) && transmitting && uart1->dr == 0x12);
    bytes[1] = 0;
    assert(!uart_bus_start(&bus, bytes, 1));
    uart1->writable = false;
    tick();
    assert(transmitting && uart1->dr == 0x12);
    uart1->writable = true;
    tick();
    assert(transmitting && uart1->dr == 0x34);
    uart1->fr = UART_UARTFR_BUSY_BITS;
    tick();
    assert(transmitting && uart_bus_status(&bus, &done) == UART_BUS_TX_ACTIVE);
    uart1->fr = 0;
    tick();
    assert(!transmitting && uart_bus_status(&bus, &done) == UART_BUS_TX_COMPLETE);
    assert(done == now && done == bus.vtbl->now_us(bus.context));
    assert(!uart_bus_start(&bus, bytes, 64) && !transmitting);
    close_port();
    assert(industrial_rs485_open(&bus, &state, 115200, RS485_EVEN, 1));
    assert(uart_bus_start(&bus, bytes, 64));
    uart_bus_abort(&bus);
    assert(!transmitting && uart_bus_status(&bus, &done) == UART_BUS_TX_FAILED);
    assert(!uart_bus_start(&bus, bytes, 1));
    close_port();

    for (unsigned stall = 0; stall < 2; ++stall)
    {
        open_port();
        uart1->writable = stall != 0;
        uart1->fr = UART_UARTFR_BUSY_BITS;
        const uint64_t before = now;
        assert(uart_bus_start(&bus, bytes, 1));
        while (transmitting) tick(); /* no task-side polling */
        assert(uart_bus_status(&bus, &done) == UART_BUS_TX_FAILED);
        assert(done - before == 15000);
        close_port();
    }
    open_port();
    assert(uart_bus_start(&bus, bytes, 1));
    now += 65; /* missed service deadline, despite empty shift register */
    handlers[3]();
    assert(!transmitting && uart_bus_status(&bus, &done) == UART_BUS_TX_FAILED);
    close_port();
    open_port();
    time_step = 32; /* comparator already missed when armed */
    assert(!uart_bus_start(&bus, bytes, 1) && !transmitting);
    time_step = 0;
    close_port();
    open_port();
    time_step = 1;
    assert(!uart_bus_write(&bus, bytes, 1) && !transmitting);
    time_step = 0;
    close_port();
    open_port();
    assert(uart_bus_start(&bus, bytes, 1));
    close_port();
}

static void inject(unsigned dr)
{
    assert(enabled[1] && uart1->rx_irq && !masked);
    uart1->dr = dr;
    uart1->available = 1;
    now += 600;
    handlers[1]();
}

static void test_receive(void)
{
    uart_bus_sample_t sample;
    uint8_t buf[8];
    assert(uart_bus_receive(NULL, &sample) == UART_BUS_RX_LOST);
    open_port();
    assert(uart_bus_receive(&bus, NULL) == UART_BUS_RX_LOST);
    inject(0x55);
    const uint64_t first = now;
    inject(0x77);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_BYTE);
    assert(sample.byte == 0x55 && sample.completed_us == first);
    assert(uart_bus_read(&bus, buf, sizeof(buf)) == 1 && buf[0] == 0x77);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_EMPTY);
    for (unsigned pass = 0; pass < 5; ++pass)
    {
        for (unsigned i = 0; i < 64; ++i) inject(i);
        for (unsigned i = 0; i < 64; ++i)
            assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_BYTE && sample.byte == i);
    }
    for (unsigned i = 0; i < 65; ++i) inject(i);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_LOST);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_EMPTY);
    for (unsigned i = 8; i < 12; ++i)
    {
        inject(1);
        inject(1u << i);
        assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_LOST);
        assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_EMPTY);
    }
    uart1->available = 9;
    handlers[1]();
    assert(uart1->available == 1);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_LOST);
    inject(0x33);
    now += UINT32_MAX;
    inject(0x44);
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_LOST);
    close_port();
    open_port();
    assert(uart_bus_receive(&bus, &sample) == UART_BUS_RX_EMPTY);
    close_port();
}

int main(void)
{
    for (unsigned i = 0; i < NUM_BANK0_GPIOS; ++i) pins[i] = GPIO_FUNC_NULL;
    test_claims();
    test_transmit();
    test_receive();
    printf("RS485 binding: PASS (%zu bytes of caller storage)\n", sizeof(state));
    return 0;
}
