#!/usr/bin/env python3
"""Host suite for check_driver_pack_symbols.py, on captured-nm-style fixtures (no toolchain)."""

from __future__ import annotations

import importlib.util
import pathlib
import sys
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOLS = ROOT / "static" / "tools"

GENERIC = """\
10000a34 T industrial_board_bindings_apply
10001000 T main
10002000 T native_gpio_output_start
20000000 B g_basic_profile
         U memcpy
"""

INDUSTRIAL = GENERIC + """\
10031000 T tps3851_watchdog_driver_enable
10032000 T tps3851_watchdog_driver_kick
10033000 T board_diagnostics_sample
10034000 T board_diagnostics_health
10030000 T native_ads8688_start
10030100 T native_ad5422_start
10030200 T native_max22190_start
10030300 T native_ips2050_start
10030c50 T native_uic_start
10030fd0 t rp2350_pio_edge_counter_start
10342688 R g_industrial_profile
"""


def load():
    spec = importlib.util.spec_from_file_location("check_driver_pack_symbols", TOOLS / "check_driver_pack_symbols.py")
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules["check_driver_pack_symbols"] = module
    spec.loader.exec_module(module)
    return module


def expect_fail(module, pack: str, text: str, fragment: str) -> None:
    try:
        module.check(pack, module.parse_nm(text))
    except SystemExit as error:
        assert fragment in str(error), f"expected {fragment!r} in {error}"
        return
    raise AssertionError(f"{pack}: expected failure containing {fragment!r}")


def main() -> int:
    module = load()

    symbols = module.parse_nm(INDUSTRIAL)
    assert "memcpy" not in symbols and "g_industrial_profile" in symbols

    # The no-op bindings stub is linked in every pack and is not a driver.
    assert "PASS" in module.check("base", module.parse_nm(GENERIC))
    assert "PASS" in module.check("industrial", module.parse_nm(INDUSTRIAL))

    # A base ELF with any industrial driver leaked in fails, whichever one.
    for leaked in ("10000000 T tps3851_watchdog_driver_kick", "10000000 T native_max22190_read", "10000000 t rp2350_pio_edge_counter_start",
                   "10000000 T board_diagnostics_collect", "10000000 R g_industrial_profile",
                   "10000000 T modbus_rtu_pump", "10000000 T industrial_rs485_open"):
        expect_fail(module, "base", GENERIC + leaked + "\n", "base ELF links industrial-only symbols")

    # An industrial ELF missing a bound driver fails and names it.
    without_uic = "\n".join(line for line in INDUSTRIAL.splitlines() if "native_uic_start" not in line)
    expect_fail(module, "industrial", without_uic, "native_uic_start")
    # The swapped case: industrial expectations against a base image.
    expect_fail(module, "industrial", GENERIC, "native_ads8688_start")

    expect_fail(module, "motion", GENERIC, "unknown driver pack")

    rtu = {"modbus_rtu_channel_driver", "modbus_rtu_pump", "modbus_rtu_poll",
           "modbus_rtu_finish_tick", "sensor_manager_rtu_degraded",
           "industrial_rs485_open", "industrial_rs485_close"}
    assert not module.parse_nm("       U modbus_rtu_poll\n       w modbus_rtu_channel_driver")
    module.check_rtu(True, symbols | rtu)
    module.check_rtu(False, symbols)
    failures = [(True, symbols | (rtu - {name})) for name in rtu]
    failures.extend((False, symbols | {name}) for name in rtu | {"g_rtu", "g_rtu_degraded",
                                                               "sensor_manager_activate_mapped_config"})
    for enabled, image in failures:
        try:
            module.check_rtu(enabled, image)
        except SystemExit as error:
            assert "RTU" in str(error)
        else:
            raise AssertionError("RTU option and ELF disagree")

    module.check_tcp(True, symbols | module.TCP_SYMBOLS)
    for name in module.TCP_SYMBOLS:
        for enabled, image in ((True, module.TCP_SYMBOLS - {name}), (False, {name})):
            try:
                module.check_tcp(enabled, image)
            except SystemExit as error:
                assert "TCP" in str(error)
            else:
                raise AssertionError("TCP option and ELF disagree")

    with tempfile.TemporaryDirectory() as work:
        cache = pathlib.Path(work) / "CMakeCache.txt"
        nm = pathlib.Path(work) / "nm.txt"
        nm.write_text(INDUSTRIAL, encoding="utf-8")
        cache.write_text("FIRMWARE_ENABLE_MODBUS_RTU:BOOL=OFF\nFIRMWARE_ENABLE_MODBUS_TCP:BOOL=OFF\n", encoding="utf-8")
        command = [sys.executable, str(TOOLS / "check_driver_pack_symbols.py"),
                   "--driver-pack", "industrial", "--nm-output", str(nm),
                   "--cmake-cache", str(cache), "--expect-rtu"]
        subprocess.run([*command, "OFF"], check=True)
        mismatch = subprocess.run([*command, "ON"], capture_output=True, text=True)
        assert mismatch.returncode and "expected RTU ON" in mismatch.stderr
        cache.write_text(cache.read_text() + "FIRMWARE_ENABLE_COMPUTED_CHANNELS:BOOL=ON\n")
        feature = [*command, "OFF", "--expect-computed", "ON"]
        assert subprocess.run(feature, capture_output=True).returncode
        for name in module.COMPUTED_SYMBOLS:
            try:
                module.check_computed(True, module.COMPUTED_SYMBOLS - {name})
            except SystemExit as exc:
                assert name in str(exc)
            else:
                raise AssertionError(f"missing {name} accepted")
        for name in ("g_computed", "computed_pass.constprop.0", "channel_manager_commit_computed"):
            try:
                module.check_computed(False, {"main", name})
            except SystemExit as exc:
                assert name in str(exc)
            else:
                raise AssertionError(f"leaked {name} accepted")
        nm.write_text(INDUSTRIAL + "".join(f"10032001 T {name}\n" for name in module.COMPUTED_SYMBOLS))
        subprocess.run(feature, check=True)
        cache.write_text(cache.read_text().replace("CHANNELS:BOOL=ON", "CHANNELS:BOOL=OFF"))
        assert subprocess.run([*command, "OFF", "--expect-computed", "OFF"], capture_output=True).returncode

    print("check-driver-pack-symbols: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
