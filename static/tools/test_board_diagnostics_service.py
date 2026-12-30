#!/usr/bin/env python3
"""Compile and run board-diagnostics-service host tests and industrial health checks."""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import tempfile


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default="gcc", help="Host C compiler")
    args = parser.parse_args()

    root = pathlib.Path(__file__).resolve().parents[2]
    test_dir = root / "static" / "tests" / "board_diagnostics_service"
    with tempfile.TemporaryDirectory(prefix="board-diagnostics-service-") as directory:
        executable = pathlib.Path(directory) / "board_diagnostics_service_test.exe"
        command = [
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-DFIRMWARE_INDUSTRIAL_SUPERVISION=1", "-DFIRMWARE_ENABLE_MODBUS_RTU=1",
            f"-I{test_dir}",
            f"-I{test_dir.parent / 'diag_service'}",
            f"-I{root / 'ota/include'}",
            f"-I{root / 'port/FreeRTOS-Kernel/inc/ua_port_alloc'}",
            str(root / "services/src/device_health_service.c"),
            str(root / "services/src/supervision_service.c"),
            f"-I{root / 'drivers' / 'include'}",
            f"-I{root / 'services' / 'include'}",
            str(root / "services" / "src" / "board_diagnostics_service.c"),
            str(root / "drivers" / "src" / "board_fault_inputs.c"),
            str(test_dir / "hardware_gpio_stub.c"),
            str(test_dir / "board_diagnostics_service_test.c"),
            "-lm",
            "-o", str(executable),
        ]
        subprocess.run(command, check=True)
        subprocess.run([str(executable)], check=True, timeout=10)
        adc = test_dir.parent / "adc_voltage_driver"
        gpio = test_dir.parent / "gpio_output_driver"
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-DFIRMWARE_INDUSTRIAL_SUPERVISION=1", f"-I{adc}", f"-I{gpio}",
            f"-I{root / 'drivers/include'}", f"-I{root / 'services/include'}",
            str(root / "drivers/src/adc_voltage_channel_driver.c"),
            str(root / "drivers/src/gpio_input_channel_driver.c"),
            str(root / "drivers/src/gpio_output_channel_driver.c"),
            str(adc / "hardware_adc_stub.c"), str(gpio / "hardware_gpio_stub.c"),
            str(test_dir / "monitor_test.c"), "-o", str(executable)
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=10)

    print("board-diagnostics-service host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
