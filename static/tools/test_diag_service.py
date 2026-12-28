#!/usr/bin/env python3
"""Compile and run deterministic native diagnostic-service tests."""

from __future__ import annotations

import json
import sys
import pathlib
import subprocess
import tempfile


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    test_dir = root / "static" / "tests" / "diag_service"
    source = (root / "services" / "src" / "diag_service.c").read_text(encoding="utf-8")
    assert '#define DIAG_SAMPLING_SCRATCH_SECTION __scratch_y("diag_sampling")' in source
    assert "g_sampling_scratch DIAG_SAMPLING_SCRATCH_SECTION" in source
    assert "sizeof(diag_sampling_scratch_t) <= 2048u" in source
    with tempfile.TemporaryDirectory(prefix="diag-service-") as directory:
        executable = pathlib.Path(directory) / "diag_service_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{test_dir}", f"-I{root / 'services' / 'include'}",
            f"-I{root / 'drivers' / 'include'}",
            str(root / "services" / "src" / "diag_service.c"),
            f"-I{test_dir.parent / 'ota_boot_window'}",
            str(root / "drivers/src/watchdog_driver.c"),
            str(root / "drivers/src/diag_journal.c"),
            str(test_dir / "diag_service_test.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], cwd=directory, check=True, timeout=30)
        dump = pathlib.Path(directory) / "journal.bin"
        command = [sys.executable, str(root / "static/tools/dump_diag_journal.py"), str(dump)]
        records = json.loads(subprocess.check_output(command))["records"]
        assert [r["boot"] for r in records] == list(range(1, 10))
        assert records[1]["expired"] == ["network", "opcua"] and records[1]["fault"] == 3
        assert records[0]["fault"] is None and records[7]["reason"] == "unknown"
        damaged = bytearray(dump.read_bytes())
        damaged[10] ^= 1
        dump.write_bytes(damaged)
        result = subprocess.run(command, capture_output=True)
        assert result.returncode == 1 and json.loads(result.stdout)["invalid_pages"] == [0]
    print("v0.6.2 diagnostic service host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
