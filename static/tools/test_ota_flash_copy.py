#!/usr/bin/env python3
"""Run Flash copy fault injection against the firmware sector-copy function."""

import argparse
import pathlib
import subprocess
import tempfile


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default="gcc")
    args = parser.parse_args()
    root = pathlib.Path(__file__).resolve().parents[2]
    test_dir = root / "static" / "tests" / "ota_flash_copy"
    ota = root / "ota"
    with tempfile.TemporaryDirectory(prefix="ota-flash-copy-") as directory:
        executable = pathlib.Path(directory) / "ota_flash_copy_test.exe"
        subprocess.run([
            args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{test_dir}", f"-I{ota / 'include'}", f"-I{ota / 'src'}",
            str(ota / "src" / "ota_flash.c"), str(ota / "src" / "ota_state.c"),
            str(ota / "src" / "ota_state_v2.c"),
            str(test_dir / "ota_flash_copy_test.c"), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)
    print("OTA Flash sector copy fault injection: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
