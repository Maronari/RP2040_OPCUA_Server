#!/usr/bin/env python3
"""Compile and run bounded history ownership and microsecond-timestamp tests."""

from __future__ import annotations

import pathlib
import subprocess
import tempfile


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    test_dir = root / "static" / "tests" / "history_service"
    with tempfile.TemporaryDirectory(prefix="history-service-") as directory:
        backend = pathlib.Path(directory) / "backend.o"
        includes = [f"-I{test_dir}", f"-I{root / 'services/include'}", f"-I{root / 'drivers/include'}"]
        rtu = "-DFIRMWARE_ENABLE_MODBUS_RTU=1"
        subprocess.run(["gcc", "-std=c11", *includes, rtu,
                        "-Dhistory_flash_backend_init_flash=unused_host_flash_init",
                        "-c", str(root / "drivers/src/history_flash_backend.c"), "-o", str(backend)], check=True)
        for name, defines in (("host", []), ("device-allocation", ["-DPICO_ON_DEVICE=1"]),
                              ("rtu-nor", ["-DPICO_ON_DEVICE=1", rtu, str(backend),
                                           str(root / "services/src/maintenance_journal_codec.c")])):
            executable = pathlib.Path(directory) / f"history_service_{name}.exe"
            subprocess.run([
                "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-DHISTORY_SERVICE_TEST_HOOKS=1", *defines,
                f"-I{test_dir}", f"-I{root / 'services' / 'include'}", f"-I{root / 'port' / 'psram'}",
                f"-I{root / 'drivers' / 'include'}",
                str(root / "services" / "src" / "history_service.c"),
                str(root / "services" / "src" / "channel_manager.c"),
                str(root / "static" / "tests" / "ota_boot_window_stub.c"),
                str(test_dir / "history_service_test.c"), "-o", str(executable),
            ], check=True)
            subprocess.run([str(executable)], check=True)
    print("history service ownership/timestamp host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
