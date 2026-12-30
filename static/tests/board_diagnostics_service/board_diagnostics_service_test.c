/**
 * @file
 * @brief Host tests for the real
 *        services/src/board_diagnostics_service.c against a stateful GPIO
 *        stub plus a fake native_ips2050_read_fault() implementation --
 *        proves the exact GPIO polarity/pin mapping and that a failing
 *        underlying read leaves its field false rather than aborting the
 *        whole collection.
 */
#include "services/board_diagnostics_service.h"

#include "drivers/ips2050_driver.h"
#include "drivers/native_channel_driver.h"
#include "hardware/gpio.h"

#include <assert.h>
#include <math.h>
#include <string.h>
#include "services/device_health_service.h"
#include "services/supervision_service.h"
#include "services/diag_service.h"
#include "services/config_import_service.h"
#include "services/firmware_update_service.h"
#include "ua_port_alloc.h"

static bool locked, updating, runtime_fault, rtu_fault;
bool sensor_manager_rtu_degraded(void) { return rtu_fault; }
static TickType_t now = UINT32_MAX - 1000u;
void diag_test_enter_critical(void) { assert(!locked); locked = true; }
void diag_test_exit_critical(void) { assert(locked); locked = false; }
TickType_t xTaskGetTickCount(void) { assert(locked); return now; }
void diag_service_get_heap_stats(diag_service_heap_stats_t *out)
{
    out->available_heap_bytes = 50000;
    out->largest_free_block_bytes = 20000;
}
void diag_service_get_system_stats(diag_service_system_stats_t *out)
{
    out->last_fault_code = runtime_fault ? DIAG_FAULT_CODE_STACK_OVERFLOW : DIAG_FAULT_CODE_NONE;
}
void firmware_update_service_get_status(firmware_update_service_status_t *out) { out->session_active = updating; }
void config_import_service_get_status(config_import_service_status_t *out) { out->session_active = false; }
void ua_port_alloc_get_stats(ua_port_alloc_stats_t *out) { out->psram_ready = false; }

#define PWR_IN_FAULT_N_GPIO 11u
#define BOARD_FAULT_N_GPIO 19u
#define PWR_3V3_PGOOD_N_GPIO 34u
#define PWR_5V_PGOOD_N_GPIO 35u

static bool g_do_fault[2];
static bool g_do_fault_read_ok[2] = {true, true};
static double g_adc_volts[8];
static bool g_adc_read_ok[8] = {true, true, true, true, true, true, true, true};

bool native_ips2050_read_fault(uint8_t source_index, bool *out_fault_active)
{
    if (source_index > 1u || out_fault_active == NULL || !g_do_fault_read_ok[source_index])
    {
        return false;
    }
    *out_fault_active = g_do_fault[source_index];
    return true;
}

bool native_adc_voltage_read_raw(uint8_t adc_index, double *out_volts)
{
    if (adc_index > 7u || out_volts == NULL || !g_adc_read_ok[adc_index])
    {
        return false;
    }
    *out_volts = g_adc_volts[adc_index];
    return true;
}

static void reset_fakes(void)
{
    size_t index;

    gpio_stub_reset();
    for (index = 0u; index < 2u; ++index)
    {
        g_do_fault[index] = false;
        g_do_fault_read_ok[index] = true;
    }
    for (index = 0u; index < 8u; ++index)
    {
        g_adc_volts[index] = 0.0;
        g_adc_read_ok[index] = true;
    }
}

static void assert_close(double a, double b)
{
    assert(fabs(a - b) < 0.001);
}

static void test_direct_gpio_polarity_and_mapping(void)
{
    board_diagnostics_snapshot_t snapshot;

    reset_fakes();
    board_diagnostics_service_init();
    assert(g_gpio_stub_pulls_disabled[PWR_IN_FAULT_N_GPIO]);
    assert(g_gpio_stub_pulls_disabled[BOARD_FAULT_N_GPIO]);
    assert(g_gpio_stub_pulls_disabled[PWR_3V3_PGOOD_N_GPIO]);
    assert(g_gpio_stub_pulls_disabled[PWR_5V_PGOOD_N_GPIO]);

    assert(board_diagnostics_collect(&snapshot));
    assert(!snapshot.power_input_fault && !snapshot.board_fault && !snapshot.rail_3v3_fault &&
           !snapshot.rail_5v_fault);

    g_gpio_stub_external_level[PWR_3V3_PGOOD_N_GPIO] = false; /* PGOOD deasserted -> fault */
    assert(board_diagnostics_collect(&snapshot));
    assert(snapshot.rail_3v3_fault == true);
    /* Unrelated fields unaffected. */
    assert(snapshot.power_input_fault == false && snapshot.rail_5v_fault == false &&
           snapshot.board_fault == false);
}

static void test_do_fields_pass_through(void)
{
    board_diagnostics_snapshot_t snapshot;

    reset_fakes();
    board_diagnostics_service_init();
    g_do_fault[1] = true;

    assert(board_diagnostics_collect(&snapshot));
    assert(snapshot.do_fault[0] == false && snapshot.do_fault[1] == true);
}

static void test_failing_underlying_read_leaves_field_false(void)
{
    board_diagnostics_snapshot_t snapshot;

    reset_fakes();
    board_diagnostics_service_init();
    g_do_fault[0] = true;
    g_do_fault_read_ok[0] = false; /* simulate the read itself failing */

    assert(board_diagnostics_collect(&snapshot));
    assert(snapshot.do_fault[0] == false); /* not the true value -- the read never succeeded */
    /* Every other field still collected normally. */
    assert(snapshot.do_fault[1] == false);
}

static void test_null_rejected(void)
{
    reset_fakes();
    board_diagnostics_service_init();
    assert(!board_diagnostics_collect(NULL));
}

static void test_rail_voltages_pass_through_correct_adc_index(void)
{
    board_diagnostics_snapshot_t snapshot;

    reset_fakes();
    board_diagnostics_service_init();
    g_adc_volts[4] = 3.1;  /* VIN_PROTECTED_MON */
    g_adc_volts[5] = 1.65; /* AO_15V_MON */
    g_adc_volts[6] = 0.9;  /* ANA_5V_MON */
    g_adc_volts[0] = 2.5;  /* unrelated ADC index -- must not leak into any rail field */

    assert(board_diagnostics_collect(&snapshot));
    assert(snapshot.rail_read_ok[0] && snapshot.rail_read_ok[1] && snapshot.rail_read_ok[2]);
    assert_close(snapshot.rail_vin_protected_volts, 3.1);
    assert_close(snapshot.rail_ao_15v_volts, 1.65);
    assert_close(snapshot.rail_ana_5v_volts, 0.9);
}

static void test_rail_read_failure_leaves_field_false_and_zero(void)
{
    board_diagnostics_snapshot_t snapshot;

    reset_fakes();
    board_diagnostics_service_init();
    g_adc_volts[5] = 1.65;
    g_adc_read_ok[5] = false; /* simulate the read itself failing */

    assert(board_diagnostics_collect(&snapshot));
    assert(snapshot.rail_read_ok[0] == true);
    assert(snapshot.rail_read_ok[1] == false);
    assert(snapshot.rail_ao_15v_volts == 0.0); /* not the true value -- the read never succeeded */
    assert(snapshot.rail_read_ok[2] == true);
}

static void test_health(void)
{
    reset_fakes();
    board_diagnostics_service_init();
    assert(g_gpio_stub_pulls_disabled[22] && g_gpio_stub_pulls_disabled[23]);
    assert(!g_gpio_stub_pulls_disabled[10]);
    device_health_report_t report;
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_MAINTENANCE_REQUIRED);
    assert(board_diagnostics_health().unavailable == 511);
    const unsigned pins[] = {11, 34, 35, 19};
    const double nominal[] = {1.64, 2.70, 2.75};
    assert(supervision_start_runtime(true));
    for (unsigned faults = 0; faults < 512; ++faults)
    {
        for (unsigned i = 0; i < 4; ++i)
            g_gpio_stub_external_level[pins[i]] = !(faults & (1u << i));
        for (unsigned i = 0; i < 2; ++i)
            g_do_fault[i] = faults & (16u << i);
        for (unsigned i = 0; i < 3; ++i)
            g_adc_volts[4+i] = (faults & (64u << i)) ? 0.1 : nominal[i];
        board_diagnostics_sample();
        board_health_t health = board_diagnostics_health();
        assert(health.faults == faults && health.unavailable == 0);
        for (unsigned owner = 0; owner < SUPERVISION_COUNT; ++owner)
            assert(supervision_report((supervision_owner_t)owner,
                                      owner == SUPERVISION_ACQUISITION && health.faults));
        assert(supervision_evaluate().feed_permitted);
        device_health_service_get_report(&report);
        assert(report.state == (faults ? DEVICE_HEALTH_OFF_SPEC : DEVICE_HEALTH_NORMAL));
        assert(report.reasons == faults << DEVICE_HEALTH_BOARD_FAULT_SHIFT);
    }
    g_do_fault_read_ok[1] = false;
    g_adc_read_ok[4] = false;
    g_adc_volts[5] = NAN;
    g_adc_volts[6] = 3.3;
    board_diagnostics_sample();
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_OFF_SPEC);
    assert(report.maintenance_required_reasons == (224u << DEVICE_HEALTH_BOARD_UNAVAILABLE_SHIFT));
    assert(report.off_spec_reasons == (287u << DEVICE_HEALTH_BOARD_FAULT_SHIFT));
    char text[256];
    device_health_service_format_summary(&report, text, sizeof(text));
    assert(strstr(text, "DO1 unavailable") && strstr(text, "ANA_5V fault"));
    rtu_fault = true;
    device_health_service_get_report(&report);
    assert(report.off_spec_reasons == ((287u << DEVICE_HEALTH_BOARD_FAULT_SHIFT) | (1u << 26)));
    device_health_service_format_summary(&report, text, sizeof(text));
    assert(strstr(text, "Modbus RTU degraded") && strstr(text, "ANA_5V fault"));
    updating = true;
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_CHECK_FUNCTION);
    runtime_fault = true;
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_FAILURE);
    assert(report.off_spec_reasons & DEVICE_HEALTH_REASON_RTU_DEGRADED);
    updating = runtime_fault = rtu_fault = false;
    now += 2999;
    assert(board_diagnostics_health().faults == 287);
    ++now;
    assert(board_diagnostics_health().unavailable == 511 && !board_diagnostics_health().faults);
    reset_fakes();
    for (unsigned i = 0; i < 3; ++i) g_adc_volts[4+i] = nominal[i];
    g_adc_read_ok[5] = false;
    board_diagnostics_sample();
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_MAINTENANCE_REQUIRED);
    g_adc_read_ok[5] = true;
    board_diagnostics_sample();
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_NORMAL && !report.reasons);
    rtu_fault = true;
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_OFF_SPEC && report.reasons == (1u << 26));
    rtu_fault = false;
    device_health_service_get_report(&report);
    assert(report.state == DEVICE_HEALTH_NORMAL && !report.reasons);
}

int main(void)
{
    test_direct_gpio_polarity_and_mapping();
    test_do_fields_pass_through();
    test_failing_underlying_read_leaves_field_false();
    test_health();
    test_null_rejected();
    test_rail_voltages_pass_through_correct_adc_index();
    test_rail_read_failure_leaves_field_false_and_zero();
    return 0;
}
