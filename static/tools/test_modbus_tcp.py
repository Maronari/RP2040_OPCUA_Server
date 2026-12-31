#!/usr/bin/env python3
"""Exercise the hardware-independent MBAP codec and both register decoders."""
import argparse
import pathlib
import subprocess
import tempfile


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(__file__).resolve().parents[2]
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="modbus-tcp-") as directory:
        exe = pathlib.Path(directory) / "tcp_test.exe"
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *flags,
            "-Idrivers/include", "drivers/src/uart_transport.c", "drivers/src/modbus_rtu.c",
            "drivers/src/modbus_registers.c", "drivers/src/modbus_tcp.c",
            "static/tests/modbus_tcp/modbus_tcp_test.c", "-o", str(exe),
        ], cwd=root, check=True)
        subprocess.run([str(exe)], check=True, timeout=15)
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *flags,
            "-DFIRMWARE_ENABLE_MODBUS_TCP=1", "-Istatic/tests/modbus_tcp",
            "-Idrivers/include", "-Iport/lwip", "-Ilibraries/pico-sdk/lib/lwip/src/include",
            "drivers/src/modbus_registers.c", "drivers/src/modbus_tcp.c",
            "drivers/src/modbus_tcp_client.c", "port/lwip/modbus_tcp_transport.c",
            "static/tests/modbus_tcp/transport_test.c", "-o", str(exe),
        ], cwd=root, check=True)
        subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
