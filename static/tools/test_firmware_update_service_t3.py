#!/usr/bin/env python3
"""Compile and run the T3 signed firmware-update service transaction test."""
from __future__ import annotations

import pathlib
import subprocess
import tempfile


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    test_dir = root / "static" / "tests" / "firmware_update_service_t3"
    with tempfile.TemporaryDirectory(prefix="firmware-update-service-t3-") as temporary:
        executable = pathlib.Path(temporary) / "firmware_update_service_t3_test.exe"
        subprocess.run([
            "gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            f"-I{test_dir}", f"-I{root / 'services' / 'include'}",
            f"-I{root / 'ota' / 'include'}", f"-I{root / 'bootloader'}",
            str(root / "services" / "src" / "firmware_update_service.c"),
            str(test_dir / "firmware_update_service_t3_test.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)
    print("T3 firmware update service host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
