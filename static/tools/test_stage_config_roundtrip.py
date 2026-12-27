#!/usr/bin/env python3
"""Exercise the 16-slot ExportConfig JSON shape through stage_config's canonicalizer."""

from __future__ import annotations

import importlib.util
import json
import pathlib
import sys


ROOT = pathlib.Path(__file__).resolve().parents[2]
STAGE_CONFIG = ROOT / "static" / "tools" / "stage_config.py"


def load_stage_config():
    spec = importlib.util.spec_from_file_location("stage_config", STAGE_CONFIG)
    if spec is None or spec.loader is None:
        raise RuntimeError("could not load stage_config.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def channel(slot: int) -> dict:
    return {
        "slot": slot, "inUse": slot < 3, "kind": 1, "valueType": 1,
        "driverId": 1, "sourceIndex": slot, "sourceFlags": 0,
        "id": f"channel_{slot}", "name": f"Channel {slot}",
        "description": "export round-trip", "unit": "C", "flags": 1,
        "minimum": -100.0, "maximum": 250.0, "hasMinimum": True,
        "hasMaximum": True, "enabled": True, "samplePeriodMs": 1000,
        "publishPeriodMs": 1000, "historyIntervalMs": 1000, "scale": 1.0,
        "offset": 0.0, "warningThreshold": 80.0, "criticalThreshold": 90.0,
        "lowThreshold": -10.0 - slot, "lowLowThreshold": -20.0 - slot,
        "alarmHysteresis": 0.25 + slot, "alarmDebounceMs": 50 + slot,
    }


def export_shaped_document() -> dict:
    return {
        "schemaVersion": 1,
        "device": {
            "manufacturer": "RP2", "model": "Reference", "deviceName": "node",
            "opcuaHostname": "node", "serialNumber": "test", "productInstanceUri": "urn:test",
            "assetId": "asset", "hwRevision": "A", "fwRevision": "0.4.3",
            "buildTime": "now", "gitHash": "deadbeef", "location": "lab",
            "assetClass": "test", "manufactureDateUtc": 0, "calibrationDateUtc": 0,
            "hierarchicalLocationPath": "lab", "operationalLocationPath": "line",
        },
        "network": {"mode": "dhcp", "mac": "00:00:00:00:00:00", "staticIp": "0.0.0.0",
                    "staticNetmask": "0.0.0.0", "staticGateway": "0.0.0.0", "staticDns": "0.0.0.0"},
        "time": {"ntpServer": "pool.ntp.org", "timezoneOffsetMinutes": 0},
        "mqtt": {"enabled": False, "useJson": True, "brokerUrl": "", "topicRoot": ""},
        "diagnostics": {"enableHeapDiagnostics": False, "enableTaskDiagnostics": False, "watchdogTimeoutMs": 1000},
        "opcua": {"port": 4840, "enableAlarmAckMethod": True},
        "channels": [channel(slot) for slot in range(16)],
    }


def check_explicit_certificate_uri(stage_config) -> None:
    """An explicit --client-cert supplies the session ApplicationUri (v0.6.1 match rule)."""
    import asyncio
    import datetime
    import tempfile
    import types

    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID

    def certificate(uri):
        key = ec.generate_private_key(ec.SECP256R1())
        name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "stage-config test")])
        now = datetime.datetime.now(datetime.timezone.utc)
        builder = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
                   .public_key(key.public_key()).serial_number(1)
                   .not_valid_before(now).not_valid_after(now + datetime.timedelta(days=1)))
        if uri is not None:
            builder = builder.add_extension(
                x509.SubjectAlternativeName([x509.UniformResourceIdentifier(uri)]), critical=False)
        return builder.sign(key, hashes.SHA256()).public_bytes(serialization.Encoding.DER)

    class FakeClient:
        application_uri = "unset"

        async def set_security(self, *args, **kwargs):
            self.security = (args, kwargs)

    stage_config.load_asyncua()
    with tempfile.TemporaryDirectory() as directory:
        base = pathlib.Path(directory)
        key_path = base / "client_key.pem"
        key_path.write_bytes(b"not read by the fake client")
        for uri in ("urn:example.org:FreeOpcUa:opcua-asyncio", None):
            cert_path = base / "client_cert.der"
            cert_path.write_bytes(certificate(uri))
            args = types.SimpleNamespace(
                username="admin", client_cert=str(cert_path), client_key=str(key_path),
                server_cert=str(cert_path), no_auto_client_cert=True,
                security_policy="Basic256Sha256", security_mode="SignAndEncrypt")
            client = FakeClient()
            try:
                asyncio.run(stage_config.configure_client_security(client, args))
            except ValueError as exc:
                assert uri is None and "URI subjectAltName" in str(exc), exc
                continue
            assert uri is not None, "a certificate without a URI SAN must be refused"
            assert client.application_uri == uri, client.application_uri


def main() -> int:
    stage_config = load_stage_config()
    exported = export_shaped_document()
    canonical = stage_config.canonicalize_config_document(exported)
    reparsed = json.loads(stage_config.serialize_canonical_document(canonical))
    validated = stage_config.canonicalize_config_document(reparsed)

    assert len(validated["channels"]) == 16
    for slot, item in enumerate(validated["channels"]):
        assert item["slot"] == slot
        assert item["lowThreshold"] == -10.0 - slot
        assert item["lowLowThreshold"] == -20.0 - slot
        assert item["alarmHysteresis"] == 0.25 + slot
        assert item["alarmDebounceMs"] == 50 + slot

    check_explicit_certificate_uri(stage_config)
    print("stage-config-roundtrip: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
