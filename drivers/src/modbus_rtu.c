/* Bounded FC03/FC04 master. Only the transport owns UART and direction. */
#include "drivers/modbus_rtu.h"

#include <float.h>
#include <math.h>
#include <string.h>

#define IDLE_LIMIT_US 10000u
#define TX_LIMIT_US 15000u
#define RESPONSE_LIMIT_US 125000u
#define QUARANTINE_US 30000u
#define RX_BUDGET 64u

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 &&
               FLT_MAX_EXP == 128, "Modbus float requires binary32");
_Static_assert(sizeof(modbus_rtu_t) <= 128u, "RTU master storage budget");

static uint16_t crc16(const uint8_t *bytes, size_t count)
{
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < count; ++i)
    {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (uint16_t)((crc >> 1) ^ ((crc & 1u) ? 0xa001u : 0u));
    }
    return crc;
}

static uint64_t clock_us(const modbus_rtu_t *m)
{
    return m->bus.vtbl->now_us(m->bus.context);
}

bool modbus_rtu_init(modbus_rtu_t *m, const uart_bus_t *bus, uint32_t baud)
{
    if (!m || !uart_bus_has_timing(bus) ||
        (baud != 9600u && baud != 19200u && baud != 38400u && baud != 57600u && baud != 115200u))
        return false;

    *m = (modbus_rtu_t){
        .bus = *bus,
        .character_us = (11000000u + baud - 1u) / baud,
        .gap_us = baud > 19200u ? 750u : (16500000u + baud - 1u) / baud,
        .silence_us = baud > 19200u ? 1750u : (38500000u + baud - 1u) / baud,
    };
    m->last_us = clock_us(m);
    return true;
}

modbus_rtu_result_t modbus_rtu_begin(modbus_rtu_t *m, const modbus_rtu_request_t *r)
{
    if (!m || !uart_bus_has_timing(&m->bus) || !r || !r->slave || r->slave > 247u ||
        (r->function != 3u && r->function != 4u) || !r->count ||
        r->count > MODBUS_RTU_MAX_REGISTERS || (uint32_t)r->address + r->count > 65536u)
        return RTU_INVALID;

    const uint64_t now = clock_us(m);
    if (m->phase != RTU_REST || now < m->retry_us)
        return RTU_BUSY;
    m->request = *r;
    m->phase = RTU_WAIT_IDLE;
    m->phase_us = now;
    m->used = 0;
    m->exception_code = 0;
    m->result = RTU_PENDING;
    return RTU_PENDING;
}

static modbus_rtu_result_t finish(modbus_rtu_t *m, modbus_rtu_result_t result)
{
    m->phase = RTU_REST;
    m->result = result;
    if (result != RTU_OK)
    {
        m->used = 0;
        m->retry_us = clock_us(m) + QUARANTINE_US;
    }
    return result;
}

static modbus_rtu_result_t wait_idle(modbus_rtu_t *m)
{
    /* Discard stale input, including replies queued during quarantine.
     * Always observe an empty queue before allowing the next TX. */
    for (unsigned i = 0; i < RX_BUDGET; ++i)
    {
        uart_bus_sample_t sample;
        const uart_bus_rx_t rx = uart_bus_receive(&m->bus, &sample);
        const uint64_t now = clock_us(m);
        if (rx == UART_BUS_RX_EMPTY)
        {
            if (now - m->phase_us > IDLE_LIMIT_US)
                return finish(m, RTU_BUS_BUSY);
            if (now - m->last_us < m->silence_us)
                break;
            const modbus_rtu_request_t *r = &m->request;
            uint8_t tx[8] = {r->slave, r->function, (uint8_t)(r->address >> 8),
                             (uint8_t)r->address, 0, (uint8_t)r->count};
            const uint16_t crc = crc16(tx, 6);
            tx[6] = (uint8_t)crc;
            tx[7] = (uint8_t)(crc >> 8);
            m->phase_us = now;
            if (!uart_bus_start(&m->bus, tx, sizeof(tx)))
                return finish(m, RTU_TRANSPORT_ERROR);
            m->phase = RTU_SEND;
            return RTU_PENDING;
        }
        if (rx != UART_BUS_RX_BYTE || sample.completed_us > now)
        {
            m->last_us = now;
            break;
        }
        if (sample.completed_us > m->last_us)
            m->last_us = sample.completed_us;
    }
    return clock_us(m) - m->phase_us >= IDLE_LIMIT_US ? finish(m, RTU_BUS_BUSY) : RTU_PENDING;
}

static modbus_rtu_result_t validate_reply(modbus_rtu_t *m)
{
    const uint8_t *p = m->frame;
    const unsigned n = m->used;
    if (n < 5u)
        return finish(m, RTU_LENGTH);
    const bool exception = (p[1] & 0x80u) != 0;
    if (exception ? n != 5u : (p[2] != 2u * m->request.count || n != 5u + p[2]))
        return finish(m, RTU_LENGTH);
    if (crc16(p, n - 2u) != (uint16_t)(p[n - 2u] | ((uint16_t)p[n - 1u] << 8)))
        return finish(m, RTU_CRC);
    if (p[0] != m->request.slave || (p[1] & 0x7fu) != m->request.function)
        return finish(m, RTU_FOREIGN);
    if (exception)
    {
        m->exception_code = p[2];
        return finish(m, RTU_EXCEPTION);
    }
    return finish(m, RTU_OK);
}

static modbus_rtu_result_t collect(modbus_rtu_t *m)
{
    /* A delayed poll can still consume a complete on-time frame. Only
     * byte completion times and the trailing silence determine its age. */
    for (unsigned i = 0; i < RX_BUDGET; ++i)
    {
        uart_bus_sample_t sample;
        const uart_bus_rx_t rx = uart_bus_receive(&m->bus, &sample);
        const uint64_t now = clock_us(m);
        if (rx == UART_BUS_RX_EMPTY)
        {
            if (m->used && now - m->last_us >= m->silence_us)
                return validate_reply(m);
            if (now - m->phase_us >= RESPONSE_LIMIT_US)
                return finish(m, RTU_TIMEOUT);
            return RTU_PENDING;
        }
        if (rx != UART_BUS_RX_BYTE || sample.completed_us > now || sample.completed_us <= m->last_us)
            return finish(m, RTU_TRANSPORT_ERROR);

        const uint64_t delta = sample.completed_us - m->last_us;
        const uint64_t quiet = delta > m->character_us ? delta - m->character_us : 0;
        m->last_us = sample.completed_us;
        /* A second frame can already be queued when the task wakes up.
         * Its first byte proves the preceding frame ended. Remember its
         * time for the next idle check, but never append it to the reply. */
        if (m->used && quiet >= m->silence_us)
            return validate_reply(m);
        if (sample.completed_us - m->phase_us > RESPONSE_LIMIT_US - m->silence_us)
            return finish(m, RTU_TIMEOUT);
        if (m->used ? quiet > m->gap_us : quiet < m->silence_us)
            return finish(m, RTU_GAP);
        if (m->used == sizeof(m->frame))
            return finish(m, RTU_LENGTH);
        m->reply_us = sample.completed_us;
        m->frame[m->used++] = sample.byte;
    }
    return finish(m, RTU_LENGTH);
}

modbus_rtu_result_t modbus_rtu_poll(modbus_rtu_t *m)
{
    if (!m || !uart_bus_has_timing(&m->bus))
        return RTU_INVALID;
    if (m->phase == RTU_REST)
        return m->result;
    if (m->phase == RTU_WAIT_IDLE)
        return wait_idle(m);
    if (m->phase == RTU_SEND)
    {
        uint64_t done = 0;
        const uart_bus_tx_t tx = uart_bus_status(&m->bus, &done);
        const uint64_t now = clock_us(m);
        if (tx == UART_BUS_TX_ACTIVE && now - m->phase_us < TX_LIMIT_US)
            return RTU_PENDING;
        if (tx != UART_BUS_TX_COMPLETE || done > now || done - m->phase_us > TX_LIMIT_US)
        {
            uart_bus_abort(&m->bus);
            return finish(m, RTU_TRANSPORT_ERROR);
        }
        m->last_us = done;
        m->phase_us = done;
        m->phase = RTU_RECEIVE;
    }
    return collect(m);
}

static bool point_fits_reply(const modbus_rtu_t *m, const modbus_rtu_point_t *p)
{
    return p->type <= RTU_F32 && p->width == (p->type <= RTU_I16 ? 1u : 2u) &&
           p->byte_order <= 1u && p->word_order < p->width &&
           p->address >= m->request.address &&
           (uint32_t)p->address + p->width <= (uint32_t)m->request.address + m->request.count &&
           isfinite(p->scale) && p->scale != 0.0 && isfinite(p->offset);
}

static uint32_t point_bits(const modbus_rtu_t *m, const modbus_rtu_point_t *p)
{
    const uint8_t *data = m->frame + 3u + 2u * (p->address - m->request.address);
    uint32_t bits = 0;
    for (unsigned i = 0; i < p->width; ++i)
    {
        const uint8_t *word = data + 2u * (i ^ p->word_order);
        bits = (bits << 16) | ((uint32_t)word[p->byte_order] << 8) | word[1u - p->byte_order];
    }
    return bits;
}

modbus_rtu_result_t modbus_rtu_decode(const modbus_rtu_t *m, const modbus_rtu_point_t *p, double *value)
{
    if (!m || !p || !value || m->result != RTU_OK ||
        m->request.count > MODBUS_RTU_MAX_REGISTERS || m->used != 5u + 2u * m->request.count ||
        !point_fits_reply(m, p))
        return RTU_INVALID;

    const uint32_t bits = point_bits(m, p);
    double raw;
    if (p->type == RTU_F32)
    {
        if ((bits & 0x7f800000u) == 0x7f800000u)
            return RTU_NONFINITE;
        float f;
        memcpy(&f, &bits, sizeof(f));
        raw = f;
    }
    else
    {
        raw = (double)bits;
        if (p->type == RTU_I16 && bits >= 0x8000u)
            raw -= 65536.0;
        if (p->type == RTU_I32 && bits >= 0x80000000u)
            raw -= 4294967296.0;
    }
    const double scaled = raw * p->scale + p->offset;
    if (!isfinite(scaled))
        return RTU_NONFINITE;
    *value = scaled;
    return RTU_OK;
}
