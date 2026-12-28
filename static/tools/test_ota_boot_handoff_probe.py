"""Source-contract regression for the Debug-only T2 watchdog handoff probe."""
from pathlib import Path
import argparse
import re
import subprocess


ROOT = Path(__file__).resolve().parents[2]
PROBE = ROOT / "static" / "tests" / "ota_boot_handoff_probe" / "probe.c"
CMAKE = ROOT / "static" / "tests" / "ota_boot_handoff_probe" / "CMakeLists.txt"


def require(text: str, item: str) -> None:
    if item not in text:
        raise AssertionError(f"missing {item!r}")


def check_application() -> None:
    port = (ROOT / "port/open62541/open62541.c").read_text(encoding="utf-8")
    if re.search(r"\b(?:watchdog_\w+|ota_boot_window_publish|supervision_report)\b", port):
        raise AssertionError("UA construction must not service timers or report readiness")
    for label in ("UA_Server_init: begin", "initNS0: generated namespace begin",
                  "namespace0_generated: begin", "namespace0_generated: end",
                  "initNS0: generated namespace end", "UA_Server_init: complete"):
        require(port, f'rp2_open62541_init_checkpoint("{label}")')
    for kind in ("b", "f"):
        require(port, f"rp2_open62541_ns0_tick(0u, 0u, '{kind}')")
    app = (ROOT / "app/basic_profile/main.c").read_text(encoding="utf-8")
    app = re.sub(r"/\*.*?\*/|//[^\n]*", "", app, flags=re.S)
    window = app[app.index("static bool app_confirm_ota("):app.index("static void app_init_task(")]
    if app.count("watchdog_driver_feed_ota(") != 2 or window.count("watchdog_driver_feed_ota(") != 2:
        raise AssertionError("only the boot window and confirmation may reload the candidate timer")
    runtime = app[app.index("static void watchdog_task(void *argument)"):app.index("struct app_ota_commit_checkpoint")]
    for name in ("watchdog_driver_kick", "tps3851_watchdog_driver_kick", "tps3851_watchdog_driver_enable"):
        call = rf"\b{name}\s*\("
        if len(re.findall(call, app)) != 1 or not re.search(call, runtime):
            raise AssertionError(f"{name} must be exclusive to runtime supervision")
    if app.count("watchdog_driver_clear_ota_handoff(") != 1:
        raise AssertionError("unexpected runtime feed or handoff release")
    pos = 0
    for step in ("ota_flash_write_boot_state_v2_checked(", "return status == OTA_FLASH_STATUS_OK",
                 "decision == OTA_BOOT_WINDOW_CONFIRM && app_confirm_ota(&current)",
                 "watchdog_driver_clear_ota_handoff();", "watchdog_driver_init(",
                 "if (!watchdog_driver_is_enabled())", "ota_boot_window_release();",
                 "app_start_watchdog_task();"):
        pos = window.index(step, pos) + len(step)


def check_archive(archive: Path) -> None:
    # The archive also contains SDK objects. Inspect the UA object itself.
    symbols = subprocess.check_output(
        ["arm-none-eabi-nm", "-A", "-u", str(archive)], text=True)
    dependencies = [line.split()[-1] for line in symbols.splitlines()
                    if re.search(r":open62541\.c\.(?:obj|o):", line)]
    if not dependencies:
        raise AssertionError("missing open62541 object or unrecognized nm output")
    for symbol in dependencies:
        if re.search(r"watchdog|ota_boot_window|supervision_", symbol):
            raise AssertionError(f"unexpected open62541 dependency: {symbol.strip()}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path)
    args = parser.parse_args()
    check_application()
    if args.archive:
        check_archive(args.archive)
    source = PROBE.read_text(encoding="utf-8")
    cmake = CMAKE.read_text(encoding="utf-8")
    for item in (
        "PICO_RUNTIME_INIT_FUNC(capture_watchdog_before_sdk_startup, \"00001\")",
        "watchdog_get_time_remaining_us()",
        "watchdog_hw->scratch[0]",
        "enable_interrupts()",
        "wait_for_usb_bounded()",
        "USB_CONNECT_WAIT_MS = 500u",
        "TRACE_PAGE_FLASH_OFFSET",
        "TRACE_MANIFEST_SIGNED_BYTES = 320u",
        "flash_range_program(TRACE_PAGE_FLASH_OFFSET, g_trace_page, sizeof(g_trace_page))",
        "trace_page_is_erased()",
        "g_remaining_after_sdk_startup_us",
        "counter_decreased=1 adoption=without_rearm starving=1 expected_next=loader_rollback",
    ):
        require(source, item)
    if "watchdog_enable(" in source or "watchdog_update(" in source:
        raise AssertionError("candidate must neither rearm nor reload the inherited watchdog")
    if "watchdog_caused_reboot(" in source or "watchdog_enable_caused_reboot(" in source:
        raise AssertionError("candidate must not infer its own restart from the loader reset cause")
    if "flash_range_erase(" in source:
        raise AssertionError("candidate trace page must never erase Bank-C manifest storage")
    require(cmake, "OTA_BUILD_BOOTLOADER=ON")
    require(cmake, "OTA_BOOT_POLICY_TEST_PROVIDER")
    require(cmake, "ota_layout_set_app_bank_a_linker_script")
    require(cmake, "Debug-only")
    print("ota boot handoff probe contract: PASS")


if __name__ == "__main__":
    main()
