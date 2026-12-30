/* One half-duplex port, owned by a serialized caller on the IRQ core. */
#include "drivers/rp2350_rs485_uart.h"

#include <string.h>
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/uart.h"

_Static_assert(sizeof(rp2350_rs485_uart_state_t) <= 896u, "RS485 allocation budget");
_Static_assert(RP2350_RS485_CAPACITY == 64u, "uint8_t ring distance and mask");

static rp2350_rs485_uart_state_t *owner;

static uart_inst_t *port(const rp2350_rs485_uart_state_t *s)
{
    return s->config.uart_instance ? uart1 : uart0;
}

static bool valid_format(const rp2350_rs485_uart_config_t *c)
{
    if (!c || c->uart_instance > 1u || c->tx_gpio >= NUM_BANK0_GPIOS ||
        c->rx_gpio >= NUM_BANK0_GPIOS || c->de_re_gpio >= NUM_BANK0_GPIOS ||
        c->tx_gpio == c->rx_gpio || c->de_re_gpio == c->tx_gpio || c->de_re_gpio == c->rx_gpio)
        return false;

    switch (c->baudrate_hz)
    {
    case 9600u:
    case 19200u:
    case 38400u:
    case 57600u:
    case 115200u:
        break;
    default:
        return false;
    }
    if (c->parity == RS485_NONE)
        return c->stop_bits == 0u || c->stop_bits == 2u;
    return (c->parity == RS485_EVEN || c->parity == RS485_ODD) && c->stop_bits == 1u;
}

static bool irq_available(unsigned irq)
{
    return !irq_is_enabled(irq) && !irq_has_shared_handler(irq) && !irq_get_exclusive_handler(irq);
}

/* No FIFO batching. Overrun, break, parity and framing errors invalidate
 * everything queued, including any otherwise plausible frame prefix. */
static void receive_irq(void)
{
    rp2350_rs485_uart_state_t *s = owner;
    uart_inst_t *u = port(s);
    for (unsigned i = 0; i < 8u && uart_is_readable(u); ++i)
    {
        const uint32_t dr = uart_get_hw(u)->dr;
        const uint64_t now = time_us_64();
        if (s->head == s->tail)
            s->rx_origin_us = now;
        /* More than one byte ready in the same IRQ with FIFO disabled
         * means individual completion times cannot be trusted. */
        if (i || now - s->rx_origin_us > UINT32_MAX ||
            (dr & (UART_UARTDR_OE_BITS | UART_UARTDR_BE_BITS | UART_UARTDR_PE_BITS | UART_UARTDR_FE_BITS)) ||
            (uint8_t)(s->head - s->tail) == RP2350_RS485_CAPACITY || s->tx == UART_BUS_TX_ACTIVE)
        {
            s->lost = true;
            continue;
        }
        const unsigned slot = s->head % RP2350_RS485_CAPACITY;
        s->bytes[slot] = (uint8_t)dr;
        s->offsets_us[slot] = (uint32_t)(now - s->rx_origin_us);
        ++s->head;
    }
}

static void finish(rp2350_rs485_uart_state_t *s, uart_bus_tx_t result)
{
    gpio_put(s->config.de_re_gpio, 0);
    s->finished_us = time_us_64();
    s->tx = result;
}

/* Exclusive comparator on the default timer. Use its low-word match
 * directly: every target is at most 32 us away, even across a low-word
 * wrap. No shared alarm pool, allocation or SDK timer lock in the ISR. */
static void advance_tx(rp2350_rs485_uart_state_t *s)
{
    uart_inst_t *u = port(s);
    const uint64_t now = time_us_64();
    if (now >= s->deadline_us || now > s->next_irq_us + 32u)
    {
        finish(s, UART_BUS_TX_FAILED);
        return;
    }
    if (s->sent < s->length)
    {
        if (uart_is_writable(u))
            uart_get_hw(u)->dr = s->sending[s->sent++];
    }
    else if (!(uart_get_hw(u)->fr & UART_UARTFR_BUSY_BITS))
    {
        finish(s, UART_BUS_TX_COMPLETE);
        return;
    }

    /* Poll more frequently than one 115200 baud character. Never release
     * DE at the last data-register write. Detect a missed comparator. */
    const uint64_t next = now + 32u < s->deadline_us ? now + 32u : s->deadline_us;
    s->next_irq_us = next;
    PICO_DEFAULT_TIMER_INSTANCE()->alarm[s->alarm] = (uint32_t)next;
    if (time_us_64() >= next)
    {
        PICO_DEFAULT_TIMER_INSTANCE()->armed = 1u << s->alarm;
        finish(s, UART_BUS_TX_FAILED);
    }
}

static void timer_irq(void)
{
    rp2350_rs485_uart_state_t *s = owner;
    PICO_DEFAULT_TIMER_INSTANCE()->intr = 1u << s->alarm;
    if (s->tx == UART_BUS_TX_ACTIVE)
        advance_tx(s);
}

bool rp2350_rs485_uart_init(rp2350_rs485_uart_state_t *s, const rp2350_rs485_uart_config_t *c)
{
    if (!s || owner || !valid_format(c))
        return false;
    uart_inst_t *u = c->uart_instance ? uart1 : uart0;
    if (uart_is_enabled(u) || !irq_available(UART_IRQ_NUM(u)) ||
        gpio_get_function(c->tx_gpio) != GPIO_FUNC_NULL ||
        gpio_get_function(c->rx_gpio) != GPIO_FUNC_NULL ||
        gpio_get_function(c->de_re_gpio) != GPIO_FUNC_NULL)
        return false;

    const int alarm = hardware_alarm_claim_unused(false);
    if (alarm < 0)
        return false;
    const unsigned timer_irq_num = hardware_alarm_get_irq_num((unsigned)alarm);
    if (!irq_available(timer_irq_num))
    {
        hardware_alarm_unclaim((unsigned)alarm);
        return false;
    }

    gpio_init(c->de_re_gpio);
    gpio_put(c->de_re_gpio, 0);
    gpio_set_dir(c->de_re_gpio, GPIO_OUT);
    const unsigned actual = uart_init(u, c->baudrate_hz);
    const unsigned tolerance = c->baudrate_hz / 100u;
    if (actual < c->baudrate_hz - tolerance || actual > c->baudrate_hz + tolerance)
    {
        uart_deinit(u);
        gpio_deinit(c->de_re_gpio); /* external pull-down keeps receive selected */
        hardware_alarm_unclaim((unsigned)alarm);
        return false;
    }
    uart_set_format(u, 8u, c->stop_bits ? c->stop_bits : 1u,
                    c->parity == RS485_EVEN ? UART_PARITY_EVEN :
                    c->parity == RS485_ODD ? UART_PARITY_ODD : UART_PARITY_NONE);
    uart_set_fifo_enabled(u, false);
    *s = (rp2350_rs485_uart_state_t){.config = *c, .alarm = (unsigned)alarm};
    owner = s;
    const uint32_t mask = 1u << s->alarm;
    PICO_DEFAULT_TIMER_INSTANCE()->armed = mask;
    PICO_DEFAULT_TIMER_INSTANCE()->intr = mask;
    hw_clear_bits(&PICO_DEFAULT_TIMER_INSTANCE()->intf, mask);
    irq_set_exclusive_handler(timer_irq_num, timer_irq);
    irq_clear(timer_irq_num);
    irq_set_enabled(timer_irq_num, true);
    hw_set_bits(&PICO_DEFAULT_TIMER_INSTANCE()->inte, mask);
    irq_set_exclusive_handler(UART_IRQ_NUM(u), receive_irq);
    irq_clear(UART_IRQ_NUM(u));
    irq_set_enabled(UART_IRQ_NUM(u), true);
    uart_set_irqs_enabled(u, true, false);
    gpio_set_function(c->tx_gpio, GPIO_FUNC_UART);
    gpio_set_function(c->rx_gpio, GPIO_FUNC_UART);
    return true;
}

static void abort_tx(void *context)
{
    rp2350_rs485_uart_state_t *s = context;
    if (!s || s != owner)
        return;
    const uint32_t saved = save_and_disable_interrupts();
    if (s->tx == UART_BUS_TX_ACTIVE)
    {
        PICO_DEFAULT_TIMER_INSTANCE()->armed = 1u << s->alarm;
        finish(s, UART_BUS_TX_FAILED);
    }
    restore_interrupts(saved);
}

void rp2350_rs485_uart_deinit(rp2350_rs485_uart_state_t *s)
{
    if (!s || s != owner)
        return;
    abort_tx(s);
    uart_inst_t *u = port(s);
    const unsigned timer_irq_num = hardware_alarm_get_irq_num(s->alarm);
    const uint32_t mask = 1u << s->alarm;
    uart_set_irqs_enabled(u, false, false);
    irq_set_enabled(UART_IRQ_NUM(u), false);
    irq_set_enabled(timer_irq_num, false);
    hw_clear_bits(&PICO_DEFAULT_TIMER_INSTANCE()->inte, mask);
    PICO_DEFAULT_TIMER_INSTANCE()->armed = mask;
    PICO_DEFAULT_TIMER_INSTANCE()->intr = mask;
    irq_clear(timer_irq_num);
    irq_clear(UART_IRQ_NUM(u));
    irq_remove_handler(timer_irq_num, timer_irq);
    irq_remove_handler(UART_IRQ_NUM(u), receive_irq);
    hardware_alarm_unclaim(s->alarm);
    uart_deinit(u);
    gpio_deinit(s->config.tx_gpio);
    gpio_deinit(s->config.rx_gpio);
    gpio_deinit(s->config.de_re_gpio);
    owner = NULL;
}

static bool start(void *context, const uint8_t *data, size_t length)
{
    rp2350_rs485_uart_state_t *s = context;
    if (!s || s != owner || !data || !length || length > sizeof(s->sending) ||
        s->tx == UART_BUS_TX_ACTIVE || s->tx == UART_BUS_TX_FAILED)
        return false;
    /* Reject requests that cannot finish at the minimum accepted baud
     * (-1%), leaving one comparator period for release after drain. */
    const uint32_t bits = s->config.stop_bits ? 11u : 10u;
    const uint32_t min_baud = s->config.baudrate_hz - s->config.baudrate_hz / 100u;
    if (length * bits * 1000000u > (RP2350_RS485_TX_LIMIT_US - 32u) * min_baud)
        return false;
    memcpy(s->sending, data, length);
    s->length = (uint8_t)length;
    s->sent = 0;
    const uint32_t saved = save_and_disable_interrupts();
    s->next_irq_us = time_us_64();
    s->deadline_us = s->next_irq_us + RP2350_RS485_TX_LIMIT_US;
    s->tx = UART_BUS_TX_ACTIVE;
    gpio_put(s->config.de_re_gpio, 1);
    advance_tx(s);
    restore_interrupts(saved);
    return s->tx != UART_BUS_TX_FAILED;
}

static uart_bus_tx_t status(void *context, uint64_t *finished_us)
{
    rp2350_rs485_uart_state_t *s = context;
    if (!s || s != owner || !finished_us)
        return UART_BUS_TX_FAILED;
    const uint32_t saved = save_and_disable_interrupts();
    const uart_bus_tx_t result = s->tx;
    if (result == UART_BUS_TX_COMPLETE || result == UART_BUS_TX_FAILED)
        *finished_us = s->finished_us;
    restore_interrupts(saved);
    return result;
}

static uart_bus_rx_t receive(void *context, uart_bus_sample_t *sample)
{
    rp2350_rs485_uart_state_t *s = context;
    if (!s || s != owner || !sample)
        return UART_BUS_RX_LOST;
    uart_bus_rx_t result = UART_BUS_RX_EMPTY;
    const uint32_t saved = save_and_disable_interrupts();
    if (s->lost)
    {
        s->tail = s->head;
        s->lost = false;
        result = UART_BUS_RX_LOST;
    }
    else if (s->tail != s->head)
    {
        const unsigned slot = s->tail % RP2350_RS485_CAPACITY;
        sample->byte = s->bytes[slot];
        sample->completed_us = s->rx_origin_us + s->offsets_us[slot];
        ++s->tail;
        result = UART_BUS_RX_BYTE;
    }
    restore_interrupts(saved);
    return result;
}

/* Compatibility path only. The timed client never waits in SensorTask. */
static bool write_raw(void *context, const uint8_t *data, size_t length)
{
    rp2350_rs485_uart_state_t *s = context;
    if (!start(s, data, length))
        return false;
    while (s->tx == UART_BUS_TX_ACTIVE)
    {
        if (time_us_64() >= s->deadline_us)
            abort_tx(s);
    }
    return s->tx == UART_BUS_TX_COMPLETE;
}

static size_t read_raw(void *context, uint8_t *data, size_t length)
{
    size_t count = 0;
    uart_bus_sample_t sample;
    while (data && count < length && count < RP2350_RS485_CAPACITY &&
           receive(context, &sample) == UART_BUS_RX_BYTE)
        data[count++] = sample.byte;
    return count;
}

static uint64_t now_us(void *context)
{
    (void)context;
    return time_us_64();
}

const uart_bus_vtbl_t rp2350_rs485_uart_vtbl = {
    .write = write_raw,
    .read = read_raw,
    .now_us = now_us,
    .start = start,
    .status = status,
    .abort_tx = abort_tx,
    .receive = receive,
};
