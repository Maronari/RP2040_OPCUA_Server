#!/usr/bin/env python3
"""Compile and run the production v0.6.0 persistent boot-state codec."""
from __future__ import annotations

import pathlib
import subprocess
import tempfile


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="ota-state-v2-production-") as temporary:
        executable = pathlib.Path(temporary) / "ota_state_v2_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DNDEBUG",
            f"-I{root / 'ota' / 'include'}",
            str(root / "ota" / "src" / "ota_state_v2.c"),
            str(root / "static" / "tests" / "ota_state_v2" / "ota_state_v2_test.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)
    print("Production OTA state v2 host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
