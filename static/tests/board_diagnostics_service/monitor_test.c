#include "drivers/native_channel_driver.h"
#include "hardware/adc.h"
#include <assert.h>

static mock_adc_t adc;
mock_adc_t *adc_hw = &adc;
static bool stall;

/* Link both GPIO validators with the existing output stub. */
void gpio_pull_down(unsigned pin) { (void)pin; assert(false); }

void hw_set_bits(volatile uint32_t *reg, uint32_t bits)
{
    *reg |= bits;
    if (bits == ADC_CS_START_ONCE_BITS && stall)
        *reg &= ~ADC_CS_READY_BITS;
}

int main(void)
{
    const unsigned reserved[] = {2, 3, 11, 19, 22, 23, 34, 35, 44, 45, 46};
    for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i)
    {
        assert(!native_gpio_input_source_is_valid(reserved[i], 0));
        assert(!native_gpio_output_source_is_valid(reserved[i], 0));
    }
    assert(native_gpio_input_source_is_valid(47, 0));
    assert(native_gpio_output_source_is_valid(47, 0));
    double volts = -1;
    assert(!native_adc_voltage_read_raw(4, &volts)); /* never ready */
    adc.cs = ADC_CS_READY_BITS;
    stall = true;
    assert(!native_adc_voltage_read_raw(5, &volts)); /* conversion stuck */
    stall = false;
    adc.cs = ADC_CS_READY_BITS | ADC_CS_ERR_BITS;
    assert(!native_adc_voltage_read_raw(6, &volts) && volts == -1);
    adc.cs = ADC_CS_READY_BITS;
    adc.result = 2048;
    for (unsigned i = 4; i <= 6; ++i)
    {
        assert(native_adc_voltage_read_raw(i, &volts));
        assert(g_adc_stub_gpio_init_called[40 + i] && g_adc_stub_selected_input == i);
        assert(volts > 1.64 && volts < 1.66);
    }
    assert(!g_adc_stub_init_called);
    return 0;
}
