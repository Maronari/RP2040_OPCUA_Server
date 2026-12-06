"""Source-contract regression for the Debug-only T2 watchdog handoff probe."""
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
PROBE = ROOT / "static" / "tests" / "ota_boot_handoff_probe" / "probe.c"
CMAKE = ROOT / "static" / "tests" / "ota_boot_handoff_probe" / "CMakeLists.txt"


def require(text: str, item: str) -> None:
    if item not in text:
        raise AssertionError(f"missing {item!r}")


def main() -> None:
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
