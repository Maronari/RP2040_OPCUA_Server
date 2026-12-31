#!/usr/bin/env python3
"""Build the same RTU codec as the industrial pack against scripted UART events."""
import argparse
import pathlib
import subprocess
import tempfile


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = pathlib.Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="modbus-rtu-") as directory:
        exe = pathlib.Path(directory) / "rtu_test.exe"
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *flags,
            f"-I{root / 'drivers' / 'include'}",
            str(root / "drivers/src/uart_transport.c"),
            str(root / "drivers/src/modbus_registers.c"),
            str(root / "drivers/src/modbus_rtu.c"),
            str(root / "static/tests/modbus_rtu/modbus_rtu_test.c"),
            "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=15)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
