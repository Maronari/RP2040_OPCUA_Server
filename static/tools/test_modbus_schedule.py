"""Exercise the real sensor loop, registry, catalog and RTU driver on a virtual bus."""
import argparse
import pathlib
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(__file__).resolve().parents[2]
    off = ("ADC_VOLTAGE", "GPIO_INPUT", "GPIO_OUTPUT", "ADS8688", "AD5422",
           "MAX22190", "IPS2050", "UIC", "SYNTHETIC")
    with tempfile.TemporaryDirectory(prefix="rtu-schedule-") as directory:
        exe = pathlib.Path(directory) / "schedule.exe"
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
        common = [
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *flags,
            *(f"-DFIRMWARE_ENABLE_NATIVE_{name}_DRIVER=0" for name in off),
            "-Istatic/tests/sensor_manager", "-Iservices/include", "-Iservices/src",
            "-Idrivers/include", "-Iport/psram",
            "services/src/channel_manager.c", "services/src/sensor_manager.c",
            "services/src/driver_catalog.c", "drivers/src/modbus_registers.c",
        ]
        rtu = ["-DFIRMWARE_ENABLE_MODBUS_RTU=1", "drivers/src/uart_transport.c",
               "drivers/src/modbus_rtu.c", "drivers/src/modbus_rtu_channel_driver.c"]
        transaction = [
            "-UFIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER", "-DFIRMWARE_ENABLE_NATIVE_GPIO_INPUT_DRIVER=1",
            "-Istatic/tests/config_transaction", "-Iota/include", "-Iota/src",
            '-DCONFIG_RTU_HW_REVISION="rp2350_industrial_mvp_v1/W5500"',
            "drivers/src/config_transaction_backend.c", "ota/src/ota_state.c",
            *(f"services/src/config_{unit}.c" for unit in
              ("service", "compat", "store_service", "validate_service", "export_service", "import_service")),
            "static/tests/config_transaction/rtu_transaction_test.c",
        ]
        if args.cc == "gcc":
            transaction.extend(["-Og", "-Wno-format-truncation"])
        schedule = [
            "-Istatic/tests/board_diagnostics_service", "-Iota/include",
            "-Iport/FreeRTOS-Kernel/inc/ua_port_alloc",
            "services/src/alarm_service.c", "services/src/device_health_service.c",
            "static/tests/modbus_rtu/schedule_test.c",
        ]
        tcp_sources = ["-DFIRMWARE_ENABLE_MODBUS_TCP=1", "-Iport/lwip",
                       "drivers/src/modbus_tcp.c", "drivers/src/modbus_tcp_channel_driver.c"]
        tcp = [*schedule[:-1], *tcp_sources, "static/tests/modbus_tcp/schedule_test.c"]
        tcp_only = [s.replace("config_transaction/rtu_transaction_test.c", "modbus_tcp/tcp_only_test.c").replace("DRIVER=1", "DRIVER=0")
                    for s in transaction]
        for sources in ([*rtu, *schedule], [*rtu, *tcp], [*rtu, *transaction],
                        [*rtu, *transaction, *tcp_sources],
                        ["-DFIRMWARE_ENABLE_MODBUS_RTU=0", *tcp_only, *tcp_sources]):
            subprocess.run([*common, *sources, "-o", str(exe)], cwd=root, check=True)
            subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
