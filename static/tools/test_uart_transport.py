#!/usr/bin/env python3
"""Run the raw bus contract and real industrial UART binding with a fake SDK."""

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
    test_dir = root / "static" / "tests" / "uart_transport"
    with tempfile.TemporaryDirectory(prefix="uart-transport-") as directory:
        executable = pathlib.Path(directory) / "uart_transport_test.exe"
        command = [
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{root / 'drivers' / 'include'}",
            str(root / "drivers" / "src" / "uart_transport.c"),
            str(test_dir / "uart_transport_test.c"),
            "-o", str(executable),
        ]
        subprocess.run(command, check=True)
        subprocess.run([str(executable)], check=True)

        binding = pathlib.Path(directory) / "rs485_binding_test.exe"
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
            "-DFIRMWARE_INDUSTRIAL_SUPERVISION=1", "-DFIRMWARE_ENABLE_NATIVE_RS485_TRANSPORT=1",
            f"-I{test_dir}", f"-I{root / 'drivers' / 'include'}",
            f"-I{root / 'app' / 'basic_profile'}",
            str(root / "drivers" / "src" / "uart_transport.c"),
            str(root / "drivers" / "src" / "rp2350_rs485_uart.c"),
            str(root / "app" / "basic_profile" / "industrial_board_bindings.c"),
            str(test_dir / "rs485_binding_test.c"), "-o", str(binding),
        ], check=True)
        subprocess.run([str(binding)], check=True, timeout=15)

    print("UART/RS-485 transport framing host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
