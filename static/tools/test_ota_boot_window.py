#!/usr/bin/env python3
"""Build and exercise the firmware OTA boot-window decision code."""
from __future__ import annotations

import pathlib
import subprocess
import tempfile


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    tests = root / "static" / "tests"
    with tempfile.TemporaryDirectory(prefix="ota-boot-window-") as temporary:
        executable = pathlib.Path(temporary) / "ota_boot_window_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{root / 'services' / 'include'}",
            f"-I{tests / 'channel_runtime'}",
            f"-I{tests / 'ota_boot_window'}",
            str(root / "services" / "src" / "ota_boot_window.c"),
            str(tests / "ota_boot_window" / "ota_boot_window_test.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)
        port = (root / "port/open62541/open62541.c").read_text(encoding="utf-8")
        start = port.index("static volatile struct", port.index("/* Debugger diagnostics only."))
        end = port.index("/**** amalgamated original file", start)
        (pathlib.Path(temporary) / "port_checkpoints.inc").write_text(
            port[start:end], encoding="utf-8")
        ownership = pathlib.Path(temporary) / "watchdog_ownership_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{temporary}", f"-I{tests / 'ota_boot_window'}",
            f"-I{tests / 'channel_runtime'}", f"-I{root / 'services/include'}",
            f"-I{root / 'drivers/include'}",
            str(root / "drivers/src/watchdog_driver.c"),
            str(root / "services/src/ota_boot_window.c"),
            str(tests / "ota_boot_window/watchdog_ownership_test.c"),
            "-o", str(ownership),
        ], check=True)
        for case in ("confirm", "stalled"):
            subprocess.run([str(ownership), case], check=True, timeout=10)
        reset = pathlib.Path(temporary) / "config_reset_guard_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{root / 'services' / 'include'}",
            f"-I{root / 'drivers' / 'include'}",
            str(root / "services" / "src" / "config_reset_service.c"),
            str(tests / "ota_boot_window" / "config_reset_guard_test.c"),
            "-o", str(reset),
        ], check=True)
        subprocess.run([str(reset)], check=True)
    print("OTA boot-window host test passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
