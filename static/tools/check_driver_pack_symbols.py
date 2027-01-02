#!/usr/bin/env python3
"""Verify a linked firmware ELF carries exactly its driver pack's industrial drivers.

ROADMAP.md's v0.5.1 acceptance asks to build at least two firmware profiles
and verify that a disabled driver's code/symbols are absent from the smaller
ELF. This reads the ELF's symbol table (`arm-none-eabi-nm`) and checks,
per FIRMWARE_DRIVER_PACK:

- base:       no symbol of any industrial-only driver or board binding
              backing is linked;
- industrial: every driver the industrial board actually binds is linked.

The empty `industrial_board_bindings_apply()` stub is deliberately linked in
every pack (main.c calls it unconditionally) and is not a driver symbol.
The industrial image also requires runtime supervision and diagnostics.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import subprocess
import sys


RTU_ONLY_PREFIXES = (
    "modbus_rtu_",
    "sensor_manager_rtu_",
    "sensor_manager_activate_mapped_config",
    "g_rtu",
    "industrial_rs485_",
)

# Symbol-name prefixes of code that exists only for RP2350_INDUSTRIAL_MVP_V1.
INDUSTRIAL_ONLY_PREFIXES = (
    "native_ads8688_",
    "native_ad5422_",
    "native_max22190_",
    "native_ips2050_",
    "native_uic_",
    "tps3851_watchdog_driver_",
    "board_fault_inputs_",
    "rp2350_pio_edge_counter_",
    "rp2350_rs485_",
    *RTU_ONLY_PREFIXES,
    "board_diagnostics_",
    "g_industrial_profile",
)

# Drivers the industrial image must link: every one the industrial seed and
# board bindings reference (ADS8688, AD5422, MAX22190, IPS2050, UIC).
INDUSTRIAL_REQUIRED_SYMBOLS = (
    "tps3851_watchdog_driver_enable",
    "tps3851_watchdog_driver_kick",
    "board_diagnostics_sample",
    "board_diagnostics_health",
    "native_ads8688_start",
    "native_ad5422_start",
    "native_max22190_start",
    "native_ips2050_start",
    "native_uic_start",
    "rp2350_pio_edge_counter_start",
    "g_industrial_profile",
)


def fail(message: str) -> None:
    raise SystemExit(f"driver-pack-symbols: FAIL: {message}")


def parse_nm(text: str) -> set[str]:
    # An undefined reference (e.g. "U symbol") cannot prove linkage.
    symbols: set[str] = set()
    for line in text.splitlines():
        match = re.match(r"^\s*[0-9A-Fa-f]+\s+[A-Za-z]\s+(\S+)$", line)
        if match:
            symbols.add(match.group(1))
    return symbols


TCP_SYMBOLS = {"modbus_tcp_channel_driver", "mb_pump", "mb_transport_post", "mb_transport_take",
               "mb_transport_stop", "mb_client_step", "modbus_tcp_feed", "sensor_manager_tcp_degraded"}


def check_tcp(enabled: bool, symbols: set[str]) -> None:
    if enabled and TCP_SYMBOLS - symbols:
        fail(f"missing TCP symbols: {sorted(TCP_SYMBOLS - symbols)}")
    if not enabled and any(s.startswith(("modbus_tcp_", "mb_", "sensor_manager_tcp_", "g_tcp")) for s in symbols):
        fail("disabled TCP linked into ELF")


def check_rtu(enabled: bool, symbols: set[str]) -> None:
    if enabled:
        missing = {
            "modbus_rtu_channel_driver", "modbus_rtu_pump", "modbus_rtu_poll",
            "modbus_rtu_finish_tick", "sensor_manager_rtu_degraded",
            "industrial_rs485_open", "industrial_rs485_close",
        } - symbols
        if missing:
            fail(f"missing RTU symbols: {sorted(missing)}")
    elif any(name.startswith(RTU_ONLY_PREFIXES) for name in symbols):
        fail("disabled RTU linked into ELF")


def check(pack: str, symbols: set[str]) -> str:
    if pack == "base":
        leaked = sorted(name for name in symbols if name.startswith(INDUSTRIAL_ONLY_PREFIXES))
        if leaked:
            fail(f"base ELF links industrial-only symbols: {', '.join(leaked[:10])}")
        return f"driver-pack-symbols: PASS (base, no industrial-only symbol among {len(symbols)})"
    if pack == "industrial":
        missing = [name for name in INDUSTRIAL_REQUIRED_SYMBOLS if name not in symbols]
        if missing:
            fail(f"industrial ELF is missing {', '.join(missing)}")
        return f"driver-pack-symbols: PASS (industrial, all {len(INDUSTRIAL_REQUIRED_SYMBOLS)} required symbols linked)"
    fail(f"unknown driver pack {pack!r}")
    raise AssertionError("unreachable")


COMPUTED_SYMBOLS = {
    "computed_driver", "computed_evaluate", "computed_evaluate_frame",
    "computed_graph_compile", "computed_bank_create", "computed_profile_decode",
    "computed_profile_encode", "config_service_apply_computed", "channel_manager_commit_computed",
}


def check_computed(enabled: bool, symbols: set[str]) -> None:
    if enabled:
        missing = COMPUTED_SYMBOLS - symbols
        if missing:
            fail(f"missing computed symbols {sorted(missing)}")
    else:
        leaked = sorted(name for name in symbols if "computed" in name.split(".")[0].split("_"))
        if leaked:
            fail(f"computed code present in disabled image {leaked}")


def read_elf(path: pathlib.Path, nm: str) -> set[str]:
    if not path.is_file():
        fail(f"missing ELF {path}")
    output = subprocess.run([nm, "--defined-only", str(path)], check=True,
                            capture_output=True, text=True, timeout=60).stdout
    return parse_nm(output)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver-pack", required=True)
    parser.add_argument("--cmake-cache", type=pathlib.Path)
    parser.add_argument("--bootloader", type=pathlib.Path, help="Require a separate computed-free boot ELF")
    parser.add_argument("--expect-computed", choices=("ON", "OFF"))
    parser.add_argument("--expect-tcp", choices=("ON", "OFF"))
    parser.add_argument("--expect-rtu", choices=("ON", "OFF"),
                        help="Require a matching CMake option and linked image")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--elf", type=pathlib.Path, help="ELF to read with --nm")
    source.add_argument("--nm-output", type=pathlib.Path, help="Pre-captured nm output (host tests)")
    parser.add_argument("--nm", default="arm-none-eabi-nm")
    args = parser.parse_args()

    if args.bootloader:
        boot = read_elf(args.bootloader, args.nm)
        if "main" not in boot:
            fail("bootloader missing main")
        check_computed(False, boot)
    symbols = (read_elf(args.elf, args.nm) if args.elf is not None
               else parse_nm(args.nm_output.read_text(encoding="utf-8")))
    if not symbols:
        fail("no symbols read")
    if args.expect_computed and not args.cmake_cache:
        fail("--expect-computed requires --cmake-cache")
    if args.expect_tcp and not args.cmake_cache:
        fail("--expect-tcp requires --cmake-cache")
    if args.expect_rtu and not args.cmake_cache:
        fail("--expect-rtu requires --cmake-cache")
    if args.cmake_cache:
        cache = args.cmake_cache.read_text(encoding="utf-8")
        option = re.search(r"^FIRMWARE_ENABLE_MODBUS_RTU:BOOL=(ON|OFF)$", cache, re.M)
        if not option:
            fail("expected ON or OFF for FIRMWARE_ENABLE_MODBUS_RTU")
        if args.expect_rtu and option[1] != args.expect_rtu:
            fail(f"expected RTU {args.expect_rtu}, configured {option[1]}")
        check_rtu(option[1] == "ON", symbols)
        tcp = re.search(r"^FIRMWARE_ENABLE_MODBUS_TCP:BOOL=(ON|OFF)$", cache, re.M)
        if not tcp or (args.expect_tcp and tcp[1] != args.expect_tcp):
            fail("unexpected TCP setting")
        check_tcp(tcp[1] == "ON", symbols)
        computed = re.search(r"^FIRMWARE_ENABLE_COMPUTED_CHANNELS:BOOL=(ON|OFF)$", cache, re.M)
        if args.expect_computed and (not computed or computed[1] != args.expect_computed):
            fail("unexpected computed setting")
        if computed:
            check_computed(computed[1] == "ON", symbols)
    elif args.driver_pack == "base":
        check_tcp(False, symbols)
    print(check(args.driver_pack, symbols))
    return 0


if __name__ == "__main__":
    sys.exit(main())
