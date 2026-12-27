#!/usr/bin/env python3
"""Host suite for the RP2CFG01 structural parser (services/src/config_package_format.c).

Packages are built with sign_config.py (the operator tool) and an ephemeral
P-256 key, then every header field is mutated and the C parser's verdict is
checked. Exits nonzero on any compile or test failure.
"""
from __future__ import annotations

import importlib.util
import pathlib
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]


def load_signer():
    spec = importlib.util.spec_from_file_location("sign_config_under_test", ROOT / "static" / "tools" / "sign_config.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main() -> int:
    from cryptography.hazmat.primitives.asymmetric import ec

    signer = load_signer()
    key = ec.generate_private_key(ec.SECP256R1())
    payload = b'{"schemaVersion":1,"device":{}}'
    fields = dict(key_id=7, sequence=42, payload_schema_version=1, target_device="urn:rp2:test-device-17")
    good = signer.build_package(payload, key, **fields)

    failures: list[str] = []
    with tempfile.TemporaryDirectory(prefix="config-package-format-") as directory:
        work = pathlib.Path(directory)
        executable = work / "config_package_format_test.exe"
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-fsanitize=address,undefined",
            f"-I{ROOT / 'services' / 'include'}",
            str(ROOT / "services" / "src" / "config_package_format.c"),
            str(ROOT / "static" / "tests" / "config_package" / "config_package_format_test.c"),
            "-o", str(executable),
        ], check=True)

        def parse(data: bytes) -> str:
            path = work / "package.bin"
            path.write_bytes(data)
            result = subprocess.run([str(executable), str(path)], capture_output=True, text=True, check=False)
            if result.returncode != 0:
                return f"EXIT{result.returncode}:{result.stdout}{result.stderr}"
            return result.stdout.strip()

        def expect(name: str, data: bytes, verdict: str) -> None:
            actual = parse(data)
            if actual.split(" ")[0] != verdict:
                failures.append(f"{name}: expected {verdict}, got {actual}")

        def patched(offset: int, value: bytes) -> bytes:
            data = bytearray(good)
            data[offset:offset + len(value)] = value
            return bytes(data)

        verdict = parse(good)
        expected_fields = (f"OK key=7 size={len(payload)} schema=1 format=1 seq=42 scope=1 "
                           "hw=waveshare_core2350b_16m8m fw=device_profile_basic target=urn:rp2:test-device-17 "
                           "payload_offset=288 sig_r_offset=224")
        if verdict != expected_fields:
            failures.append(f"valid package: got {verdict!r}")

        u16 = lambda value: struct.pack("<H", value)
        u32 = lambda value: struct.pack("<I", value)
        cases = [
            ("empty", b"", "TRUNCATED"),
            ("header only", good[:288], "TRUNCATED"),
            ("magic", patched(0, b"RP2CFG02"), "BAD_LAYOUT"),
            ("format", patched(8, u16(2)), "BAD_LAYOUT"),
            ("signed bytes", patched(10, u16(256)), "BAD_LAYOUT"),
            ("header bytes", patched(12, u32(320)), "BAD_LAYOUT"),
            ("reserved first", patched(200, b"\x01"), "BAD_LAYOUT"),
            ("reserved last", patched(223, b"\x01"), "BAD_LAYOUT"),
            ("payload longer than declared", good + b" ", "SIZE_MISMATCH"),
            ("payload shorter than declared", good[:-1], "SIZE_MISMATCH"),
            ("declared size huge", patched(20, u32(0xFFFFFFFF)), "SIZE_MISMATCH"),
            ("key id zero", patched(16, u32(0)), "BAD_FIELD"),
            ("schema zero", patched(24, u32(0)), "BAD_FIELD"),
            ("schema is package marker", patched(24, u32(0x80000001)), "BAD_FIELD"),
            ("payload format binary", patched(28, u32(2)), "BAD_FIELD"),
            ("sequence zero", patched(32, u32(0)), "BAD_FIELD"),
            ("scope fleet", patched(36, u32(2)), "BAD_FIELD"),
            ("hardware id empty", patched(40, b"\0"), "BAD_FIELD"),
            ("hardware id bad char", patched(40, b"w/"), "BAD_FIELD"),
            ("hardware id unterminated", patched(40, b"A" * 32), "BAD_FIELD"),
            ("hardware id padding garbage", patched(70, b"x"), "BAD_FIELD"),
            ("firmware id bad char", patched(72, b" "), "BAD_FIELD"),
            ("target empty", patched(104, b"\0"), "BAD_FIELD"),
            ("target space", patched(104, b"urn rp2"), "BAD_FIELD"),
            ("target quote", patched(104, b'"'), "BAD_FIELD"),
            ("target unterminated", patched(104, b"u" * 64), "BAD_FIELD"),
            ("target padding garbage", patched(167, b"x"), "BAD_FIELD"),
            # Signature and hash bytes are not structural: the parser must accept them as-is.
            ("signature bytes changed", patched(224, b"\xff" * 64), "OK"),
            ("hash bytes changed", patched(168, b"\0" * 32), "OK"),
            ("max length target", patched(104, b"u" * 63 + b"\0"), "OK"),
        ]
        for name, data, expected in cases:
            expect(name, data, expected)

        # The operator tool refuses what the device would refuse.
        for name, change in (("tool key id", dict(key_id=0)), ("tool sequence", dict(sequence=0)),
                             ("tool marker schema", dict(payload_schema_version=0x80000001)),
                             ("tool target space", dict(target_device="a b")),
                             ("tool target long", dict(target_device="u" * 64))):
            try:
                signer.build_package(payload, key, **{**fields, **change})
                failures.append(f"{name}: sign_config accepted an invalid field")
            except ValueError:
                pass
        try:
            signer.build_package(b"x" * (signer.MAX_PAYLOAD_BYTES + 1), key, **fields)
            failures.append("tool oversize payload accepted")
        except ValueError:
            pass

    for failure in failures:
        print(f"config package format: FAIL: {failure}", file=sys.stderr)
    if failures:
        return 1
    print(f"config package format host suite: PASS ({len(cases) + 1} parser vectors)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
