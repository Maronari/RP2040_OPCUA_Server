/**
 * @file
 * @brief Board-diagnostics-service implementation. See
 *        services/include/services/board_diagnostics_service.h for the
 *        sampling contract and raw-voltage semantics. DeviceHealth
 *        consumes a coherent copy of the latest signal masks.
 */
#include "services/board_diagnostics_service.h"

#include "drivers/ips2050_driver.h"
#include "drivers/native_channel_driver.h"
#include "drivers/board_fault_inputs.h"

#include <string.h>
#include <math.h>
#include <FreeRTOS.h>
#include <task.h>

#define ALL_SIGNALS ((1u << BOARD_SIGNAL_COUNT) - 1u)
static board_health_t latest;
static TickType_t sampled_at;
static bool sampled;

#define ADC_VIN_PROTECTED_MON 4u
#define ADC_AO_15V_MON 5u
#define ADC_ANA_5V_MON 6u

void board_diagnostics_service_init(void)
{
    board_fault_inputs_init();
}

bool board_diagnostics_collect(board_diagnostics_snapshot_t *out_snapshot)
{
    uint8_t index;

    if (out_snapshot == NULL)
    {
        return false;
    }
    memset(out_snapshot, 0, sizeof(*out_snapshot));

    const board_fault_inputs_t inputs = board_fault_inputs_read();
    out_snapshot->power_input_fault = inputs.power_input_fault;
    out_snapshot->board_fault = inputs.board_fault;
    out_snapshot->rail_3v3_fault = inputs.rail_3v3_fault;
    out_snapshot->rail_5v_fault = inputs.rail_5v_fault;

    for (index = 0u; index < 2u; ++index)
    {
        bool fault_active = false;

        if (native_ips2050_read_fault(index, &fault_active))
        {
            out_snapshot->do_read_ok[index] = true;
            out_snapshot->do_fault[index] = fault_active;
        }
    }

    out_snapshot->rail_read_ok[0] =
        native_adc_voltage_read_raw(ADC_VIN_PROTECTED_MON, &out_snapshot->rail_vin_protected_volts);
    out_snapshot->rail_read_ok[1] = native_adc_voltage_read_raw(ADC_AO_15V_MON, &out_snapshot->rail_ao_15v_volts);
    out_snapshot->rail_read_ok[2] = native_adc_voltage_read_raw(ADC_ANA_5V_MON, &out_snapshot->rail_ana_5v_volts);
    return true;
}

static void include_signal(board_health_t *health, unsigned signal, bool available, bool fault)
{
    if (!available)
        health->unavailable |= 1u << signal;
    else if (fault)
        health->faults |= 1u << signal;
}

void board_diagnostics_sample(void)
{
    board_diagnostics_snapshot_t s;
    board_health_t health = {0};
    if (!board_diagnostics_collect(&s))
        return;

    include_signal(&health, BOARD_POWER_INPUT, true, s.power_input_fault);
    include_signal(&health, BOARD_3V3, true, s.rail_3v3_fault);
    include_signal(&health, BOARD_5V, true, s.rail_5v_fault);
    include_signal(&health, BOARD_FAULT, true, s.board_fault);
    for (unsigned i = 0; i < 2; ++i)
        include_signal(&health, BOARD_DO0 + i, s.do_read_ok[i], s.do_fault[i]);

    /* Pin volts, diagnostic only. VIN 9..36 V through 30k/2.2k.
     * AO and analog rails use provisional +/-10% around nominal. */
    const double volts[] = {s.rail_vin_protected_volts, s.rail_ao_15v_volts, s.rail_ana_5v_volts};
    static const double low[] = {9 * 2.2 / 32.2, 13.5 * 2.2 / 12.2, 4.5 * 3.3 / 6};
    static const double high[] = {36 * 2.2 / 32.2, 16.5 * 2.2 / 12.2, 5.5 * 3.3 / 6};
    for (unsigned i = 0; i < 3; ++i)
        include_signal(&health, BOARD_VIN + i,
                       s.rail_read_ok[i] && isfinite(volts[i]) && volts[i] >= 0 && volts[i] <= 3.3,
                       volts[i] < low[i] || volts[i] > high[i]);

    taskENTER_CRITICAL();
    latest = health;
    sampled_at = xTaskGetTickCount();
    sampled = true;
    taskEXIT_CRITICAL();
}

board_health_t board_diagnostics_health(void)
{
    board_health_t health = {.unavailable = ALL_SIGNALS};
    taskENTER_CRITICAL();
    if (sampled && (TickType_t)(xTaskGetTickCount() - sampled_at) < 3u * configTICK_RATE_HZ)
        health = latest;
    taskEXIT_CRITICAL();
    return health;
}
