#!/usr/bin/env python3
"""Compile and run TPS3851 external-supervisor driver host tests and dual-watchdog runtime checks."""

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
    test_dir = root / "static" / "tests" / "tps3851_watchdog_driver"
    with tempfile.TemporaryDirectory(prefix="tps3851-watchdog-driver-") as directory:
        executable = pathlib.Path(directory) / "tps3851_watchdog_driver_test.exe"
        command = [
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{test_dir}",
            f"-I{root / 'drivers' / 'include'}",
            str(root / "drivers" / "src" / "tps3851_watchdog_driver.c"),
            str(test_dir / "hardware_gpio_stub.c"),
        ]
        subprocess.run(command + [str(test_dir / "tps3851_watchdog_driver_test.c"),
                                  "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)

        app = (root / "app/basic_profile/main.c").read_text(encoding="utf-8")
        start = app.index("static void watchdog_task(void *argument)")
        end = app.index("\n}", app.index("static void app_start_watchdog_task(void)", start))
        (pathlib.Path(directory) / "watchdog_task.inc").write_text(app[start:end+2], encoding="utf-8")
        runtime = test_dir.parent / "supervision_service"
        command += [
            "-DFIRMWARE_INDUSTRIAL_SUPERVISION=1", f"-I{runtime}", f"-I{directory}",
            f"-I{root / 'services/include'}", str(root / "services/src/supervision_service.c"),
            str(runtime / "runtime_test.c"), "-o", str(executable)]
        subprocess.run(command, check=True)
        for case in ("ota", "confirmed", "startup", "veto", "restart", *map(str, range(7))):
            subprocess.run([str(executable), case], check=True, timeout=10)

    print("native TPS3851 watchdog driver host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
