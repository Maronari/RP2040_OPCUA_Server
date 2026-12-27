#!/usr/bin/env python3
"""Host suite for signed configuration import (services/src/config_package_service.c).

Builds the real package service, format parser, validation/export/import
services and the OTA verifier (private mbedTLS namespace) against stubs for the
configuration store, security-store floor, signing policy, commissioning window
and verifier arena (static/tests/config_package/config_package_service_test.c).
Packages are signed by sign_config.py with ephemeral P-256 keys.

Also checks the secret-free export: the exported key set is the documented
allow-list, no key name suggests secret material, credentials in
mqtt.brokerUrl are never exported, and config_export_service.c cannot reach
the security store. Exits nonzero on any failure.
"""
from __future__ import annotations

import importlib.util
import json
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
P256_ORDER = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
MARKER = 0x80000001
URI = "urn:rp2:test-device-17"
MBEDTLS_SOURCES = (
    "bignum.c", "bignum_core.c", "bignum_mod.c", "bignum_mod_raw.c", "constant_time.c",
    "ecp.c", "ecp_curves.c", "ecp_curves_new.c", "ecdsa.c", "sha256.c", "platform_util.c",
    "asn1parse.c", "asn1write.c",
)
# Every key the export may contain (v0.6.1 secret-free export allow-list).
EXPORT_KEY_ALLOW_LIST = {
    "schemaVersion", "device", "network", "opcua", "time", "mqtt", "diagnostics", "channels",
}
# Public build identifiers that match SECRET_KEY_PATTERN by name only.
SECRET_PATTERN_EXEMPT = {"gitHash"}
SECRET_KEY_PATTERN = re.compile(r"pass|secret|salt|private|token|credential|cert|trust|hash|pin", re.I)
SECURITY_HEADERS = ("security_service.h", "security_state_service.h", "security_store_format.h",
                    "security_identity_import_service.h", "security_trust_import_service.h")


def load_signer():
    spec = importlib.util.spec_from_file_location("sign_config_under_test", ROOT / "static" / "tools" / "sign_config.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build(work: pathlib.Path) -> pathlib.Path:
    mbedtls = ROOT / "libraries" / "pico-sdk" / "lib" / "mbedtls"
    namespace = work / "ota_crypto_namespace.h"
    subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "generate_ota_crypto_namespace.py"),
                    "--mbedtls-root", str(mbedtls), "--output", str(namespace)], check=True)
    crypto_objects = []
    for source in [ROOT / "ota" / "src" / "ota_verifier.c", *(mbedtls / "library" / name for name in MBEDTLS_SOURCES)]:
        obj = work / (source.stem + ".o")
        subprocess.run(["gcc", "-std=c11", "-O1", "-c", "-DNDEBUG", "-w" if source.parent.name == "library" else "-Wall",
                        "-Werror" if source.parent.name != "library" else "-w",
                        f"-I{ROOT / 'ota' / 'include'}", f"-I{ROOT / 'ota' / 'src'}", f"-I{mbedtls / 'include'}",
                        "-DMBEDTLS_CONFIG_FILE=\"ota/ota_verifier_mbedtls_config.h\"", "-include", str(namespace),
                        str(source), "-o", str(obj)], check=True)
        crypto_objects.append(str(obj))
    adapter = (ROOT / "opcua_model/src/model_ota.c").read_text(encoding="utf-8")
    start = adapter.index("UA_StatusCode model_apply_imported_config(")
    end = adapter.index("\n}", start) + 2
    (work / "apply_adapter.inc").write_text(adapter[start:end], encoding="utf-8")
    executable = work / "config_package_service_test.exe"
    services = ROOT / "services" / "src"
    subprocess.run([
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
        f"-I{work}", f"-I{ROOT / 'static' / 'tests' / 'config_validate'}", f"-I{ROOT / 'services' / 'include'}",
        f"-I{services}", f"-I{ROOT / 'ota' / 'include'}", f"-I{ROOT / 'ota' / 'src'}",
        f"-I{ROOT / 'drivers' / 'include'}",
        str(services / "config_package_service.c"), str(services / "config_package_format.c"),
        str(services / "config_validate_service.c"), str(services / "config_export_service.c"),
        str(services / "config_import_service.c"), str(services / "config_compat.c"),
        str(ROOT / "ota" / "src" / "ota_state.c"), str(ROOT / "static" / "tests" / "ota_boot_window_stub.c"),
        str(ROOT / "static" / "tests" / "config_package" / "config_package_service_test.c"),
        *crypto_objects, "-lm", "-o", str(executable),
    ], check=True)
    return executable


def json_keys(value, path=""):
    if isinstance(value, dict):
        for key, child in value.items():
            yield key, f"{path}.{key}"
            yield from json_keys(child, f"{path}.{key}")
    elif isinstance(value, list):
        for index, child in enumerate(value):
            yield from json_keys(child, f"{path}[{index}]")


def main() -> int:
    from cryptography.hazmat.primitives.asymmetric import ec

    signer = load_signer()
    failures: list[str] = []

    export_source = (ROOT / "services" / "src" / "config_export_service.c").read_text(encoding="utf-8")
    for header in SECURITY_HEADERS:
        if header in export_source:
            failures.append(f"config_export_service.c includes {header}: export could reach secrets")

    with tempfile.TemporaryDirectory(prefix="config-package-service-") as directory:
        work = pathlib.Path(directory)
        executable = build(work)

        exported = work / "export.json"
        result = subprocess.run([str(executable), "export", str(exported)], capture_output=True, text=True)
        if result.returncode != 0:
            failures.append(f"export harness exit {result.returncode} (6 = credentials exported)")
            payload = b'{}'
        else:
            payload = exported.read_bytes()
            document = json.loads(payload)
            if set(document) != EXPORT_KEY_ALLOW_LIST:
                failures.append(f"export top-level keys {sorted(document)} != allow-list")
            for key, path in json_keys(document):
                if key not in SECRET_PATTERN_EXEMPT and SECRET_KEY_PATTERN.search(key):
                    failures.append(f"export contains secret-looking key {path}")

        key = ec.generate_private_key(ec.SECP256R1())
        other = ec.generate_private_key(ec.SECP256R1())
        public = work / "public.bin"
        public.write_bytes(signer.public_key_sec1(key))
        base = dict(key_id=7, sequence=6, payload_schema_version=1, target_device=URI)

        def package(signing_key=key, body=payload, **changes) -> bytes:
            return signer.build_package(body, signing_key, **{**base, **changes})

        def patched(data: bytes, offset: int, value: bytes) -> bytes:
            mutable = bytearray(data)
            mutable[offset:offset + len(value)] = value
            return bytes(mutable)

        def run(name, data, expected, *, schema=MARKER, key_id=7, floor=5, commissioning=0, busy=0,
                apply=0, fail_floor=0, fail_config=0):
            path = work / (re.sub(r"[^a-z0-9]+", "-", name.lower()) + ".bin")
            path.write_bytes(data)
            completed = subprocess.run([str(executable), "run", str(public), str(key_id), str(path), str(schema),
                                        str(floor), str(commissioning), str(busy), str(apply),
                                        str(fail_floor), str(fail_config)], capture_output=True, text=True)
            output = completed.stdout.strip()
            if completed.returncode != 0:
                failures.append(f"{name}: harness exit {completed.returncode} {output}")
                return
            for token in expected.split():
                if token not in output.split():
                    failures.append(f"{name}: expected {token!r} in {output!r}")

        good = package()
        r = int.from_bytes(good[224:256], "big")
        s = int.from_bytes(good[256:288], "big")
        credentials = payload.replace(b'"opc.mqtt://127.0.0.1:1883"', b'"mqtt://user:pw@127.0.0.1:1883"')
        if credentials == payload:
            failures.append("could not build the credentials fixture")

        cases = [
            ("valid", good, "validate=OK seq=6 commit=- floor=5 saved=0"),
            ("valid apply", good, "validate=OK seq=6 commit=0 order=1 floor=6 saved=1", dict(apply=1)),
            ("AMB refresh failure", good, "applied=1 active=0 restart=1 floor=6 saved=1", dict(apply=2)),
            ("AMB refresh success", good, "applied=1 active=0 restart=0 floor=6 saved=1", dict(apply=3)),
            ("adapter commit failure", good, "applied=0 active=1 restart=0 floor=6 saved=0",
             dict(apply=2, fail_config=1)),
            ("floor commit fails", good, "validate=OK commit=2 floor=5 saved=0", dict(apply=1, fail_floor=1)),
            ("config commit fails after floor", good, "validate=OK commit=3 floor=6 saved=0",
             dict(apply=1, fail_config=1)),
            ("replay same sequence", good, "validate=REPLAYED seq=0 floor=6 saved=0", dict(floor=6)),
            ("older sequence", package(sequence=4), "validate=REPLAYED"),
            ("unknown key id", package(key_id=8), "validate=UNKNOWN_KEY"),
            ("no policy", good, "validate=NO_CONFIG_KEYS", dict(key_id=0)),
            ("other signer same key id", package(signing_key=other), "validate=SIGNATURE_INVALID"),
            ("header tampered after signing", patched(good, 32, (7).to_bytes(4, "little")), "validate=SIGNATURE_INVALID"),
            ("target tampered after signing", patched(good, 104, b"urn:rp2:test-device-18"), "validate=SIGNATURE_INVALID"),
            ("payload tampered", patched(good, 288 + 2, b"X"), "validate=PAYLOAD_HASH_MISMATCH"),
            ("r flipped", patched(good, 224, bytes([good[224] ^ 1])), "validate=SIGNATURE_INVALID"),
            ("high-S", patched(good, 256, (P256_ORDER - s).to_bytes(32, "big")), "validate=SIGNATURE_INVALID"),
            ("zero r", patched(good, 224, b"\0" * 32), "validate=SIGNATURE_INVALID"),
            ("wrong target", package(target_device="urn:rp2:other-device"), "validate=WRONG_TARGET"),
            ("wrong hardware", package(hardware_profile="other_board"), "validate=INCOMPATIBLE_PROFILE"),
            ("wrong firmware", package(firmware_profile="other_firmware"), "validate=INCOMPATIBLE_PROFILE"),
            ("bad magic", patched(good, 0, b"RP2CFGXX"), "validate=PACKAGE_INVALID"),
            ("truncated", good[:-1], "validate=PACKAGE_INVALID"),
            ("verifier busy", good, "validate=VERIFIER_BUSY floor=5 saved=0", dict(busy=1)),
            ("non-JSON signed payload", package(body=b"[1]"), "validate=PACKAGE_INVALID"),
            ("credentials in broker URL", package(body=credentials), "validate=CREDENTIALS_IN_URL"),
            ("unsupported inner schema", package(payload_schema_version=999), "validate=UNSUPPORTED_SCHEMA"),
            ("unsigned outside commissioning", payload, "validate=UNSIGNED_REJECTED", dict(schema=1)),
            ("unsigned in commissioning", payload, "validate=OK seq=0", dict(schema=1, commissioning=1)),
            ("unsigned apply keeps floor", payload, "validate=OK seq=0 commit=0 floor=5 saved=1",
             dict(schema=1, commissioning=1, apply=1)),
            ("package under unsigned schema", good, "validate=UNSIGNED_REJECTED", dict(schema=1)),
            ("credentials unsigned in commissioning", credentials, "validate=CREDENTIALS_IN_URL",
             dict(schema=1, commissioning=1)),
        ]
        for case in cases:
            name, data, expected, *options = case
            run(name, data, expected, **(options[0] if options else {}))

        # Round trip: export -> sign -> import/apply -> export must be identical.
        for applied in ("valid-apply", "unsigned-apply-keeps-floor"):
            round_trip = work / f"{applied}.bin.after.json"
            if not round_trip.exists():
                failures.append(f"round trip {applied}: no export after apply")
            elif round_trip.read_bytes() != payload:
                failures.append(f"round trip {applied}: export after apply differs from the imported document")

        # stage_config.py import --package uploads the file unchanged under the marker.
        sys.path.insert(0, str(ROOT / "static" / "tools"))
        import stage_config
        packaged = work / "upload.rp2cfg"
        packaged.write_bytes(good)
        info = stage_config.load_signed_package(packaged)
        if (info["payload_bytes"] != good or info["schema_version"] != MARKER or info["sequence"] != 6
                or info["target_device"] != URI):
            failures.append(f"stage_config.load_signed_package mismatch: { {k: info[k] for k in ('schema_version', 'sequence', 'target_device')} }")
        try:
            stage_config.load_signed_package(exported)
            failures.append("stage_config.load_signed_package accepted plain JSON")
        except ValueError:
            pass

    for failure in failures:
        print(f"config package service: FAIL: {failure}", file=sys.stderr)
    if failures:
        return 1
    print(f"config package service host suite: PASS ({len(cases)} import cases, export allow-list)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
