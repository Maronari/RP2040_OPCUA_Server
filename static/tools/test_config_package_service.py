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
import os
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


def build(work: pathlib.Path) -> dict[str, pathlib.Path]:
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
    services = ROOT / "services" / "src"
    command = [
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
        f"-I{work}", f"-I{ROOT / 'static' / 'tests' / 'config_validate'}", f"-I{ROOT / 'services' / 'include'}",
        f"-I{services}", f"-I{ROOT / 'ota' / 'include'}", f"-I{ROOT / 'ota' / 'src'}",
        f"-I{ROOT / 'drivers' / 'include'}",
        "-DFIRMWARE_ENABLE_MODBUS_TCP=1", f"-I{ROOT / 'port' / 'lwip'}",
        str(ROOT / "static/tests/modbus_tcp/no_io.c"),
        "-DFIRMWARE_ENABLE_MODBUS_RTU=1", '-DCONFIG_RTU_HW_REVISION="rp2350_industrial_mvp_v1/W5500"',
        *(f"-DFIRMWARE_ENABLE_NATIVE_{driver}_DRIVER=0" for driver in
          ("ADC_VOLTAGE", "GPIO_INPUT", "GPIO_OUTPUT", "ADS8688", "AD5422",
           "MAX22190", "IPS2050", "UIC", "SYNTHETIC")),
        str(services / "driver_catalog.c"),
        "-DFIRMWARE_ENABLE_COMPUTED_CHANNELS=1", "-fshort-enums", "-ffp-contract=off",
        f"-I{ROOT / 'port' / 'psram'}",
        str(services / "computed_profile.c"), str(services / "computed_graph.c"),
        str(ROOT / "drivers/src/computed_channel.c"),
        *(str(ROOT / "drivers" / "src" / name) for name in
          ("modbus_tcp_channel_driver.c", "modbus_tcp.c", "modbus_rtu_channel_driver.c", "modbus_rtu.c", "modbus_registers.c", "uart_transport.c")),
        str(services / "config_package_service.c"), str(services / "config_package_format.c"),
        str(services / "config_validate_service.c"), str(services / "config_export_service.c"),
        str(services / "config_import_service.c"), str(services / "config_compat.c"),
        str(ROOT / "ota" / "src" / "ota_state.c"), str(ROOT / "static" / "tests" / "ota_boot_window_stub.c"),
        str(ROOT / "static" / "tests" / "config_package" / "config_package_service_test.c"),
        *crypto_objects, "-lm",
    ]
    builds = {}
    for name, rtu, tcp, computed in (("both", 1, 1, 1), ("rtu", 1, 0, 1), ("tcp", 0, 1, 1),
                                     ("local", 0, 0, 1), ("disabled", 1, 1, 0)):
        builds[name] = work / f"package-{name}.exe"
        args = [arg.replace("MODBUS_RTU=1", f"MODBUS_RTU={rtu}")
                .replace("MODBUS_TCP=1", f"MODBUS_TCP={tcp}")
                .replace("COMPUTED_CHANNELS=1", f"COMPUTED_CHANNELS={computed}") for arg in command
                if (computed or not pathlib.Path(arg).name.startswith("computed_"))
                and (tcp or pathlib.Path(arg).name not in ("modbus_tcp_channel_driver.c", "modbus_tcp.c", "no_io.c"))
                and (rtu or pathlib.Path(arg).name not in ("modbus_rtu_channel_driver.c", "modbus_rtu.c", "uart_transport.c"))]
        subprocess.run([*args, "-o", str(builds[name])], check=True)
    return builds


def json_keys(value, path=""):
    if isinstance(value, dict):
        for key, child in value.items():
            yield key, f"{path}.{key}"
            yield from json_keys(child, f"{path}.{key}")
    elif isinstance(value, list):
        for index, child in enumerate(value):
            yield from json_keys(child, f"{path}[{index}]")


def check_invalid_rtu_fields(raw, package, run):
    for before, after, reason in (
            (b'"driverId":11', b'"driverId":99', 'UNKNOWN_DRIVER'),
            (b'"valueType":1', b'"valueType":0', 'UNSUPPORTED_VALUE_TYPE'),
            (b'"wordOrder":1', b'"wordOrder":256', 'INVALID_CHANNEL'),
            (b'"parity":1', b'"parity":0', 'INVALID_CHANNEL'),
            (b'"baud":19200', b'"baud":1200', 'INVALID_CHANNEL'),
            (b'"sourceIndex":1', b'"sourceIndex":0', 'RESOURCE_CONFLICT'),
            (b'"samplePeriodMs":2000', b'"samplePeriodMs":1999', 'INVALID_CHANNEL'),
            (b'"scale":1.0', b'"scale":0.0', 'INVALID_CHANNEL'),
            (b'"flags":1', b'"flags":9', 'INVALID_CHANNEL'),
            (b'"flags":1', b'"flags":6', 'INVALID_CHANNEL'),
            (b'"flags":1', b'"flags":0', 'INVALID_CHANNEL'),
            (b'"index":1', b'"index":0', 'RESOURCE_CONFLICT'),
            (b'"wordOrder":1', b'"wordOrder":1,"extra":2', 'INVALID_JSON'),
            (b'rp2350_industrial_mvp_v1', b'other_board', 'INVALID_CHANNEL')):
        assert before in raw
        run(f"RTU {before}", package(body=raw.replace(before, after, 1), payload_schema_version=2),
            f"validate={reason} floor=5 saved=0", apply=1)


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
        builds = build(work)
        executable = builds["both"]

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
                apply=0, fail_floor=0, fail_config=0, image="both", fail_nth=0):
            path = work / (re.sub(r"[^a-z0-9]+", "-", name.lower()) + ".bin")
            path.write_bytes(data)
            completed = subprocess.run([str(builds[image]), "run", str(public), str(key_id), str(path), str(schema),
                                        str(floor), str(commissioning), str(busy), str(apply),
                                        str(fail_floor), str(fail_config)], capture_output=True, text=True,
                                       env=dict(os.environ, TEST_PACKAGE_FAIL_NTH=str(fail_nth)))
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
        rtu = json.loads(payload)
        rtu["schemaVersion"] = 2
        rtu["device"]["hwRevision"] = "rp2350_industrial_mvp_v1/W5500"
        points = []
        for i in range(8):
            rtu["channels"][i].update(inUse=True, enabled=True, flags=1, driverId=11, kind=0, valueType=1,
                                      id=f"p{i}", name=f"Point{i}", sourceIndex=i, samplePeriodMs=2000, scale=1)
            points.append(dict(index=i, slave=i+1, function=3, address=i, type=4, width=2, byteOrder=0, wordOrder=1))
        rtu["modbusRtu"] = dict(baud=19200, parity=1, stopBits=1, mappings=list(reversed(points)))
        canonical = stage_config.canonicalize_config_document(rtu)
        raw = stage_config.serialize_canonical_document(canonical).encode()
        source_json = work / "industrial.json"
        source_json.write_text(json.dumps(rtu), encoding="utf-8")
        assert signer.canonical_payload(source_json) == (raw, 2)
        signed = package(body=raw, payload_schema_version=2)
        run("rtu apply", signed, "validate=OK seq=6 commit=0 floor=6 saved=1", apply=1)
        if json.loads((work / "rtu-apply.bin.after.json").read_bytes()) != canonical:
            failures.append("schema 2 export changed after signed import")
        derived = json.loads(raw)
        derived["schemaVersion"] = 4
        derived["channels"][8].update(inUse=True, enabled=True, flags=1, driverId=13, kind=4, valueType=1,
                                       id="L", name="Linear", sourceIndex=0, samplePeriodMs=100, scale=1,
                                       publishPeriodMs=1000, historyIntervalMs=1000)
        derived["computed"] = [dict(index=0, op=1, x="p0", y="", n=0, a=2, b=1)]
        local = json.loads(payload)
        local["schemaVersion"] = 4
        local["channels"][0].update(inUse=True, enabled=True, flags=1, driverId=1, kind=0, valueType=0,
                                    id="p0", name="Local", sourceIndex=0, samplePeriodMs=100, scale=1)
        local["channels"][8] = derived["channels"][8]
        local["computed"] = derived["computed"]
        local_raw = stage_config.serialize_canonical_document(stage_config.canonicalize_config_document(local)).encode()
        local_signed = package(body=local_raw, payload_schema_version=4)
        for image in builds:
            expected = ("validate=UNSUPPORTED_SCHEMA floor=5 saved=0" if image == "disabled"
                        else "validate=OK commit=0 floor=6 saved=1")
            run(f"local {image}", local_signed, expected, apply=1, image=image)
            if image != "disabled" and json.loads((work / f"local-{image}.bin.after.json").read_bytes()) != json.loads(local_raw):
                failures.append(f"local computed export changed on {image}")

        # Follow the documented merge into a complete local profile.
        example = json.loads((ROOT / "docs/examples/computed_channels.json").read_text(encoding="utf-8"))
        merged = json.loads(payload)
        merged["channels"][0] = dict(local["channels"][0], id="A", samplePeriodMs=1000)
        merged["schemaVersion"] = example["schemaVersion"]
        for slot in example["channels"]:
            assert not merged["channels"][slot["slot"]]["inUse"]
            merged["channels"][slot["slot"]] = slot
        merged["computed"] = example["computed"]
        source_json.write_text(json.dumps(merged), encoding="utf-8")
        example_body, version = signer.canonical_payload(source_json)
        assert version == 4
        run("docs example", package(body=example_body, payload_schema_version=version),
            "validate=OK commit=0 floor=6 saved=1", apply=1, image="local")
        assert json.loads((work / "docs-example.bin.after.json").read_bytes()) == json.loads(example_body)

        source_json.write_text(json.dumps(derived), encoding="utf-8")
        graph_body, version = signer.canonical_payload(source_json)
        assert version == 4
        graph_packet = package(body=graph_body, payload_schema_version=4)
        run("RTU only derived", graph_packet, "validate=OK commit=0 floor=6 saved=1", apply=1, image="rtu")
        run("derived apply", graph_packet, "validate=OK seq=6 commit=0 floor=6 saved=1", apply=1)
        if json.loads((work / "derived-apply.bin.after.json").read_bytes()) != json.loads(graph_body):
            failures.append("schema 4 export changed after signed import")
        for op in range(2, 11):
            other_graph = json.loads(graph_body)
            other_graph["computed"][0].update(op=op, y="p1" if op <= 6 else "",
                                              n=32 if op in (7, 8) else 0, a=0, b=0)
            encoded = stage_config.serialize_canonical_document(
                stage_config.canonicalize_config_document(other_graph)).encode()
            run(f"computed op {op}", package(body=encoded, payload_schema_version=4),
                "validate=OK seq=6 commit=0 floor=6 saved=1", apply=1)
            if json.loads((work / f"computed-op-{op}.bin.after.json").read_bytes()) != other_graph:
                failures.append(f"computed op {op} changed on export")
        for fault in (1, 2, 3):
            expected = "validate=INTERNAL_ERROR" if fault == 1 else "validate=OK commit=3"
            run(f"computed allocation {fault}", graph_packet, expected + " floor=5 saved=0",
                apply=1, fail_nth=fault)
        run("derived signature", package(signing_key=other, body=graph_body, payload_schema_version=4),
            "validate=SIGNATURE_INVALID floor=5 saved=0", apply=1)
        run("derived target", package(body=graph_body, payload_schema_version=4, target_device="urn:rp2:other-device"),
            "validate=WRONG_TARGET floor=5 saved=0", apply=1)
        run("derived trailing", graph_packet + b"x", "validate=PACKAGE_INVALID floor=5 saved=0", apply=1)
        run("derived adapter", graph_packet, "validate=OK applied=1 floor=6 saved=1", apply=3)
        run("derived replay", graph_packet, "validate=REPLAYED", floor=6)
        run("derived unsigned", graph_body, "validate=UNSIGNED_REJECTED", schema=4, commissioning=1)
        for field in ("publishPeriodMs", "historyIntervalMs"):
            bad = json.loads(graph_body)
            bad["channels"][8][field] = 0
            try:
                stage_config.canonicalize_config_document(bad)
            except ValueError as exc:
                assert str(exc) == "zero publish or history interval"
            else:
                failures.append(f"Canonicalization accepted zero {field}.")
            run(f"derived zero {field}", package(body=json.dumps(bad).encode(), payload_schema_version=4),
                "validate=INVALID_CHANNEL floor=5 saved=0", apply=1)
        for reason, before, after in (("cycle", b'"x":"p0"', b'"x":"L"'),
                                      ("missing input", b'"x":"p0"', b'"x":"missing"'),
                                      ("unexpected window", b'"n":0', b'"n":1')):
            invalid = graph_body.replace(before, after)
            assert invalid != graph_body
            run(f"derived {reason}", package(body=invalid, payload_schema_version=4),
                "validate=INVALID_CHANNEL floor=5 saved=0", apply=1)
        run("unsigned RTU", raw, "validate=UNSIGNED_REJECTED floor=5 saved=0", schema=2, commissioning=1)
        run("RTU verifier busy", signed, "validate=VERIFIER_BUSY floor=5 saved=0", busy=1)
        run("RTU replay", signed, "validate=REPLAYED floor=6 saved=0", floor=6)
        run("RTU failed commit", signed, "commit=3 floor=6 saved=0", apply=1, fail_config=1)
        run("RTU mismatch", package(body=raw), "validate=UNSUPPORTED_SCHEMA floor=5 saved=0")
        run("RTU tampered", signed[:-2] + b"  ", "validate=PAYLOAD_HASH_MISMATCH floor=5 saved=0")
        for field, value in (("address", 65535), ("slave", 248), ("function", 6), ("width", 1),
                             ("byteOrder", 2), ("wordOrder", 2), ("type", 5), ("slave", 0)):
            bad = json.loads(raw)
            bad["modbusRtu"]["mappings"][0][field] = value
            run(f"RTU {field} {value}", package(body=json.dumps(bad).encode(), payload_schema_version=2),
                "validate=INVALID_CHANNEL floor=5 saved=0", apply=1)
        check_invalid_rtu_fields(raw, package, run)
        for name, count in (("tcp", 8), ("mixed", 4)):
            doc = json.loads(raw)
            doc["schemaVersion"] = 3
            mappings = doc["modbusRtu"]["mappings"]
            tcp_points = mappings[:count]
            del mappings[:count]
            if not mappings:
                del doc["modbusRtu"]
            for m in tcp_points:
                m["endpoint"] = m.pop("slave") % 2
                doc["channels"][m["index"]]["driverId"] = 12
            doc["channels"][0].update(enabled=False, flags=0)
            doc["modbusTcp"] = dict(endpoints=[dict(index=i, ipv4=f"192.168.10.{20+i}", port=502, unit=255)
                                                for i in range(2)], mappings=tcp_points)
            source_json.write_text(json.dumps(doc), encoding="utf-8")
            body, schema = signer.canonical_payload(source_json)
            assert schema == 3
            packet = package(body=body, payload_schema_version=schema)
            run(name, packet, "validate=OK seq=6 commit=0 floor=6 saved=1", apply=1)
            assert json.loads((work / f"{name}.bin.after.json").read_bytes()) == json.loads(body)
            graph = json.loads(body)
            graph["schemaVersion"] = 4
            graph["channels"][8] = derived["channels"][8]
            graph["computed"] = [dict(index=0, op=2, x="p1", y="p7", n=0, a=0, b=0)]
            encoded = stage_config.serialize_canonical_document(stage_config.canonicalize_config_document(graph)).encode()
            image = "tcp" if name == "tcp" else "both"
            run(name+" derived", package(body=encoded, payload_schema_version=4),
                "validate=OK commit=0 floor=6 saved=1", apply=1, image=image)
            assert json.loads((work / f"{name}-derived.bin.after.json").read_bytes()) == json.loads(encoded)
            oversized = json.loads(body)
            oversized["channels"][1].update(
                id='"'*31, name='"'*31, unit='"'*15, scale=-1.7976931348623157e308,
                offset=-1.7976931348623157e308, warningThreshold=-1.7976931348623157e308,
                criticalThreshold=1.7976931348623157e308, publishPeriodMs=4294967295,
                historyIntervalMs=4294967295)
            run(name+" oversized slot", package(body=json.dumps(oversized).encode(), payload_schema_version=3),
                "validate=INVALID_SIZE floor=5 saved=0", apply=1)
            run(name+" unsigned", body, "validate=UNSIGNED_REJECTED floor=5 saved=0", schema=3, commissioning=1)
            run(name+" replay", packet, "validate=REPLAYED floor=6 saved=0", floor=6)
            run(name+" rollback", packet, "commit=3 floor=6 saved=0", apply=1, fail_config=1)
            for field, value in (("unit", 248), ("port", 65536), ("ipv4", "127.0.0.1"), ("ipv4", "01.2.3.4"),
                                 ("function", 6), ("address", 65535), ("endpoint", 2)):
                bad = json.loads(body)
                table = "endpoints" if field in ("unit", "port", "ipv4") else "mappings"
                bad["modbusTcp"][table][0][field] = value
                try:
                    stage_config.canonicalize_config_document(bad)
                except ValueError:
                    pass
                else:
                    raise AssertionError(field)
                run(name+field+str(value), package(body=json.dumps(bad).encode(), payload_schema_version=3),
                    "validate=INVALID_CHANNEL floor=5 saved=0", apply=1)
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
    print(f"config package service host suite: PASS ({len(cases)} legacy cases, signed RTU/TCP and all ten computed operations, export allow-list)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
