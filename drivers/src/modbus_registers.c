/* Transport-independent register validation and conversion. */
#include "drivers/modbus_registers.h"

#include <float.h>
#include <math.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 &&
               FLT_MAX_EXP == 128, "Modbus float requires binary32");

static bool valid_span(uint16_t address, size_t count)
{
    return count && count <= MODBUS_MAX_REGISTERS && (uint32_t)address + count <= 65536u;
}

bool modbus_read_valid(uint8_t function, uint16_t address, uint16_t count)
{
    return (function == 3u || function == 4u) && valid_span(address, count);
}

bool modbus_period_valid(uint32_t period_ms)
{
    return period_ms >= 2000u && period_ms <= 60000u && period_ms % 10u == 0;
}

bool modbus_point_valid(const modbus_register_point_t *p)
{
    return p && p->type <= MODBUS_F32 && p->width == (p->type <= MODBUS_I16 ? 1u : 2u) &&
           p->byte_order <= 1u && p->word_order < p->width &&
           valid_span(p->address, p->width) &&
           isfinite(p->scale) && p->scale != 0.0 && isfinite(p->offset);
}

static uint32_t point_bits(const uint8_t *data, const modbus_register_point_t *p)
{
    uint32_t bits = 0;
    for (unsigned i = 0; i < p->width; ++i)
    {
        const uint8_t *word = data + 2u * (i ^ p->word_order);
        bits = (bits << 16) | ((uint32_t)word[p->byte_order] << 8) | word[1u - p->byte_order];
    }
    return bits;
}

modbus_register_result_t modbus_register_decode(const uint8_t *data, size_t bytes, uint16_t start,
                                               const modbus_register_point_t *p, double *value)
{
    if (!data || !value || !modbus_point_valid(p) || bytes % 2u ||
        !valid_span(start, bytes / 2u) || p->address < start ||
        (uint32_t)p->address + p->width > start + bytes / 2u)
        return MODBUS_REGISTER_INVALID;

    const uint32_t bits = point_bits(data + 2u * (p->address - start), p);
    double raw;
    if (p->type == MODBUS_F32)
    {
        if ((bits & 0x7f800000u) == 0x7f800000u)
            return MODBUS_REGISTER_NONFINITE;
        float f;
        memcpy(&f, &bits, sizeof(f));
        raw = f;
    }
    else
    {
        raw = (double)bits;
        if (p->type == MODBUS_I16 && bits >= 0x8000u)
            raw -= 65536.0;
        if (p->type == MODBUS_I32 && bits >= 0x80000000u)
            raw -= 4294967296.0;
    }
    const double scaled = raw * p->scale + p->offset;
    if (!isfinite(scaled))
        return MODBUS_REGISTER_NONFINITE;
    *value = scaled;
    return MODBUS_REGISTER_OK;
}
