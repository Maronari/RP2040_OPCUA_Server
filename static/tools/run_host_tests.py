#!/usr/bin/env python3
"""Run the repository's deterministic host and static contract suites.

``--inject-failure`` is intentionally not part of normal coverage. It runs
before the normal list so CI can prove that this runner propagates a failed
suite without running any later suite.
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys


SUITES = (
    "test_load_test_opcua.py",
    "test_benchmark_timing.py",
    "test_orchestrate_benchmark_capture.py",
    "test_freertos_stack_hwm.py",
    "test_benchmark_profiles.py",
    "test_benchmark_cmake.py",
    "test_benchmark_profile.py",
    "test_resource_exhaustion_test.py",
    "test_capture_resource_exhaustion.py",
    "test_validate_resource_exhaustion_evidence.py",
    "test_validate_v052_opcua_resource_evidence.py",
"test_validate_v052_diag_budget_evidence.py",
    "test_v052_benchmark_adapter_sources.py",
    "test_validate_benchmark_contract.py",
    "test_validate_benchmark_baseline.py",
    "test_generate_static_size_report.py",
    "test_check_build_artifacts.py",
    "test_v052_resource_instrumentation_sources.py",
    "test_diag_service.py",
    "test_supervision_service.py",
    "test_runtime_recovery.py",
    "test_psram_allocator.py",
    "test_opcua_resource_service.py",
    "test_channel_manager.py",
    "test_gpio_output_driver.py",
    "test_synthetic_driver.py",
    "test_spi_transport.py",
    "test_ads8688_driver.py",
    "test_ad5422_driver.py",
    "test_max22190_driver.py",
    "test_ips2050_driver.py",
    "test_uic_driver.py",
    "test_i2c_transport.py",
    "test_uart_transport.py",
    "test_modbus_rtu.py",
    "test_modbus_tcp.py",
    "test_modbus_loopback.py",
    "test_modbus_benchmark.py",
    "test_modbus_schedule.py",
    "test_computed_math.py",
    "test_computed_graph.py",
    "test_computed_benchmark.py",
    "test_tps3851_watchdog_driver.py",
    "test_board_diagnostics_service.py",
    "test_adc_voltage_driver.py",
    "test_channel_runtime.py",
    "test_history_service.py",
    "test_history_flash_backend.py",
    "test_sensor_manager_rollback.py",
    "test_config_transaction.py",
    "test_config_transaction_backend.py",
    "test_config_transaction_reboot_recovery.py",
    "test_config_compat.py",
    "test_config_service_identity.py",
    "test_config_service_rollback.py",
    "test_config_validate.py",
    "test_config_package_format.py",
    "test_config_package_service.py",
    "test_stage_config_roundtrip.py",
    "test_verify_v050_helpers.py",
    "test_v052_opcua_adapter_sources.py",
    "test_v052_browse_target_filter.py",
    "test_v052_secure_channel_lifecycle.py",
    "test_verify_v052_opcua_resources.py",
    "test_driver_catalog_opcua_contract.py",
    "test_v051_public_contract.py",
    "test_driver_descriptors_contract.py",
    "test_label_driver_qualification_status.py",
    "test_check_board_profile.py",
    "test_check_driver_pack_symbols.py",
    "test_verify_live_capabilities.py",
    "test_probe_boot_clock.py",
    "test_channel_model_contract.py",
    "test_verify_channel_model.py",
    "test_verify_channel_model_e2e.py",
    "test_opcua_logging_source.py",
    "test_temperature_adc_source.py",
    "test_export_nodeset.py",
    "test_opcua_network_parse.py",
    "test_opcua_offline_startup.py",
    "test_v060_startup_contract.py",
    "test_v061_authorization.py",
    "test_security_commissioning_window.py",
    "test_security_store_rotation.py",
    "test_trust_list_apply.py",
    "test_security_rotation_tools.py",
    "test_audit_journal.py",
    "test_certificate_validity.py",
    "test_build_provisioning_policy.py",
    "test_identity_application_uri.py",
    "test_verify_security_policy.py",
    "test_verify_signed_config_import.py",
    "test_compare_security_store_dumps.py",
    "test_measure_security_load.py",
    "test_verify_access_matrix.py",
    "test_flash_prerequisites.py",
    "test_maintenance_condition_active_state_contract.py",
    "test_maintenance_journal_backend.py",
    "test_maintenance_journal_codec.py",
    "test_maintenance_service_atomic.py",
    "test_opcua_event_field_key_contract.py",
    "test_ota_state.py",
    "test_ota_flash_copy.py",
    "test_ota_state_v2.py",
    "test_bootloader_recovery.py",
    "test_watchdog_recovery.py",
    "test_ota_state_v2_design.py",
    "test_ota_boot_handoff_probe.py",
    "test_ota_boot_window.py",
    "test_firmware_update_service_t3.py",
    "test_ota_verifier.py",
    "test_collect_ota_measurements.py",
    "test_ota_measurement_profile.py",
    "test_verify_ota_recovery_design.py",
    "test_verify_ota_boot_policy_design.py",
    "test_alarm_service.py",
    "test_channel_alarm_condition_contract.py",
    "test_condition_method_arguments_contract.py",
    "test_rp2_ua_datetime_clock.py",
    "test_login_backoff.py",
    "test_rtc_driver.py",
    "test_time_service.py",
    "test_w5x00_transport.py",
    "test_open62541_lwip_listener.py",
    "test_open62541_ns0_stack_bound.py",
    "test_bootloader_handoff.py",
    "test_ota_restore_recovery.py",
    "test_stage_ota_resume.py",
    "test_stage_ota_signed.py",
    "test_ota_status_formatter.py",
    "test_ota_release_gates.py",
    "test_version_integrity.py",
    "test_package_signed_ota.py",
)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inject-failure", action="store_true",
                        help="Run a deliberate failing sentinel before the normal suite list")
    args = parser.parse_args()
    tool_dir = pathlib.Path(__file__).resolve().parent

    print("host suites:")
    if args.inject_failure:
        print("[RUN ] injected-failure", flush=True)
        result = subprocess.run(
            [sys.executable, "-c", "raise SystemExit(1)"], check=False
        )
        if result.returncode != 0:
            print(
                f"[FAIL] injected-failure: child exit {result.returncode}",
                file=sys.stderr,
            )
            return result.returncode if result.returncode > 0 else 1
        print("[FAIL] injected-failure unexpectedly passed", file=sys.stderr)
        return 3

    for name in SUITES:
        print(f"  {name}")
    for name in SUITES:
        path = tool_dir / name
        if not path.is_file():
            print(f"[FAIL] missing suite: {path}", file=sys.stderr)
            return 2
        print(f"[RUN ] {name}", flush=True)
        # A Windows NUL handle can look like a terminal to isatty(). Give
        # every unattended suite an empty pipe so prompts cannot block CI.
        result = subprocess.run([sys.executable, str(path)], input=b"", check=False)
        if result.returncode != 0:
            print(f"[FAIL] {name}: exit {result.returncode}", file=sys.stderr)
            return result.returncode if result.returncode > 0 else 1
        print(f"[PASS] {name}")

    print(f"host test runner: PASS ({len(SUITES)} suites)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
