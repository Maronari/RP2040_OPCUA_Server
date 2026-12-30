/**
 * @file
 * @brief Implementation of drivers/uart_transport.h's NULL-safe wrappers.
 */
#include "drivers/uart_transport.h"

bool uart_bus_write(const uart_bus_t *bus, const uint8_t *data, size_t length)
{
    if (bus == NULL || bus->vtbl == NULL || bus->vtbl->write == NULL || !data || !length)
    {
        return false;
    }
    return bus->vtbl->write(bus->context, data, length);
}

size_t uart_bus_read(const uart_bus_t *bus, uint8_t *data, size_t length)
{
    if (bus == NULL || bus->vtbl == NULL || bus->vtbl->read == NULL || !data || !length)
    {
        return 0u;
    }
    return bus->vtbl->read(bus->context, data, length);
}

bool uart_bus_has_timing(const uart_bus_t *bus)
{
    const uart_bus_vtbl_t *v = bus ? bus->vtbl : NULL;
    return v && v->now_us && v->start && v->status && v->abort_tx && v->receive;
}

bool uart_bus_start(const uart_bus_t *bus, const uint8_t *data, size_t length)
{
    return data && length && uart_bus_has_timing(bus) && bus->vtbl->start(bus->context, data, length);
}

uart_bus_tx_t uart_bus_status(const uart_bus_t *bus, uint64_t *finished_us)
{
    if (!finished_us || !uart_bus_has_timing(bus))
        return UART_BUS_TX_FAILED;
    return bus->vtbl->status(bus->context, finished_us);
}

void uart_bus_abort(const uart_bus_t *bus)
{
    if (uart_bus_has_timing(bus))
        bus->vtbl->abort_tx(bus->context);
}

uart_bus_rx_t uart_bus_receive(const uart_bus_t *bus, uart_bus_sample_t *sample)
{
    if (!sample || !uart_bus_has_timing(bus))
        return UART_BUS_RX_LOST;
    return bus->vtbl->receive(bus->context, sample);
}
