"""Each invocation of the C fixture is a fresh boot with retained device media."""
from pathlib import Path
import subprocess
import tempfile

from test_bootloader_recovery import ROOT, between, write_loader_fixture


def build(path: Path) -> Path:
    write_loader_fixture(path)
    loader = (ROOT / "bootloader/main.c").read_text(encoding="utf-8")
    app = (ROOT / "app/basic_profile/main.c").read_text(encoding="utf-8")
    flash = (ROOT / "ota/src/ota_flash.c").read_text(encoding="utf-8")
    handoff = between(loader[loader.index("\nint main(void)"):],
                      "if (boot_state.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED)",
                      "if (bootable)\n        {\n            bootloader_jump_to_bank_a")
    (path / "handoff.inc").write_text(handoff, encoding="utf-8")
    (path / "commit.inc").write_text(between(
        flash, "static bool ota_flash_boot_state_matches_current(",
        "ota_flash_status_t ota_flash_write_boot_state_v2(\n"), encoding="utf-8")
    parts = [
        between(app, "static uint32_t g_watchdog_timeout_ms_resolved", "/** Gate for"),
        between(app, "static void app_ota_trace(", "/**\n * @brief Creates a FreeRTOS task"),
        between(app, "static void watchdog_task(void *argument)",
                '/**\n * @brief FreeRTOS task entry point `"InitTask"`'),
    ]
    (path / "application.inc").write_text("\n".join(parts), encoding="utf-8")
    tests = ROOT / "static/tests"
    exe = path / "boot.exe"
    subprocess.run([
        "gcc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
        f"-I{path}", f"-I{tests / 'supervision_service'}", f"-I{tests / 'ota_boot_window'}",
        f"-I{ROOT / 'services/include'}", f"-I{ROOT / 'drivers/include'}", f"-I{ROOT / 'ota/include'}",
        str(ROOT / "ota/src/ota_state_v2.c"), str(ROOT / "drivers/src/watchdog_driver.c"),
        str(ROOT / "services/src/ota_boot_window.c"), str(ROOT / "services/src/supervision_service.c"),
        str(tests / "watchdog_recovery/boot.c"), "-o", str(exe),
    ], check=True, timeout=60)
    return exe


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="watchdog-recovery-") as directory:
        path = Path(directory)
        exe = build(path)

        def boot(case: str, expected: str) -> None:
            result = subprocess.run([str(exe), case], cwd=path, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10, check=True)
            if case == "recover":
                reason, mask = map(int, result.stderr.split())
                if fault.startswith("stall-") or fault == "restart":
                    owner = 6 if fault == "restart" else int(fault[-1])
                    if (reason, mask) != (2, 1 << owner):
                        raise AssertionError((fault, reason, mask))
                elif (reason, mask) != (4 if fault == "requested" else 1, 0):
                    raise AssertionError((fault, reason, mask))
            if result.stdout.strip() != expected:
                raise AssertionError(f"{case}: expected {expected}, got {result.stdout!r}")

        for case in ("missing", "generation", "late", "stale", "never-ready",
                     "candidate-hang", "erase", "page0", "page1", "page2", "page3",
                     "torn-commit", "commit-error", "durable-hang", "durable-error",
                     "runtime-hang", "clamped", "restart", "requested", "restore-hang",
                     *(f"stall-{i}" for i in range(7))):
            fault = case
            confirmed = case in ("durable-hang", "durable-error", "runtime-hang",
                                 "clamped", "restart", "requested") or case.startswith("stall-")
            forced = case in ("missing", "generation", "late", "stale", "never-ready",
                              "commit-error", "durable-error")
            cause = "trigger" if forced else "timeout"
            boot(case, f"{cause} {'confirmed' if confirmed else 'consumed'}")
            if case == "restore-hang":
                boot("interrupt-restore", "timeout restore")
                boot("stop", "recovery-required")
                boot("stopped", "recovery-required")
            else:
                version = "new" if confirmed else "old"
                boot("recover", f"healthy {version}")
                boot("cold", f"healthy {version}")
            print(f"watchdog recovery {case}: PASS")


if __name__ == "__main__":
    main()
