#!/usr/bin/env python3
"""Compile the production v2-codec RESTORE failure flow regression."""

from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
def main() -> int:
    fixture = ROOT / "static" / "tests" / "ota_restore_recovery"
    with tempfile.TemporaryDirectory(prefix="ota-restore-recovery-") as temporary:
        executable = Path(temporary) / "ota_restore_recovery_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'ota' / 'include'}",
            str(ROOT / "ota" / "src" / "ota_state_v2.c"),
            str(fixture / "ota_restore_recovery_test.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
