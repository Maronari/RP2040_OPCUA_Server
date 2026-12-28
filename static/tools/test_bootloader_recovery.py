#!/usr/bin/env python3
"""Fault injection over the production loader state machine (bootloader/main.c)."""
from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "static/tests/bootloader_recovery/bootloader_recovery_test.c"


def between(source: str, start: str, end: str) -> str:
    begin = source.find(start)
    finish = source.find(end, begin)
    if begin < 0 or finish < 0:
        raise AssertionError(f"loader markers missing: {start!r} .. {end!r}")
    return source[begin:finish]


def write_loader_fixture(path: Path) -> None:
    source = (ROOT / "bootloader/main.c").read_text(encoding="utf-8")
    entry = source[source.index("\nint main(void)"):]
    for call in ("bootloader_run_boot_state(&boot_state, &boot_policy, watchdog_reboot)",
                 "if (state_loaded && bootloader_reset_can_recover(generation_at_boot))"):
        if call not in entry:
            raise AssertionError(f"main() does not use the tested decision: {call}")
    extracted = "".join((
        between(source, "static uint8_t g_bootloader_copy_page[", "/** Function-pointer type for an application's"),
        between(source, "typedef struct {\n    uintptr_t slot_origin;", "/**\n * @brief Bootloader entry point."),
    ))
    (path / "bootloader_state_machine.inc").write_text(extracted, encoding="utf-8")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="bootloader-recovery-") as directory:
        path = Path(directory)
        write_loader_fixture(path)
        executable = path / "bootloader_recovery_test.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                        f"-I{path}", f"-I{ROOT / 'ota' / 'include'}",
                        str(ROOT / "ota/src/ota_state_v2.c"), str(FIXTURE), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
