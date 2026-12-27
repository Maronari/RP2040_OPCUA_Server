#!/usr/bin/env python3
"""Build signed RP2CFG01 configuration packages (v0.6.1, owner decisions D1-D8).

The package wraps the canonical JSON that stage_config.py would send:

    stage_config.py export ... --output device.json        # optional starting point
    sign_config.py sign device.json --key signer.pem --key-id 1 \\
        --sequence 7 --target-device urn:example:device-17 --output device.rp2cfg
    stage_config.py import device.rp2cfg --package ...

The private key is read from --key (PEM file) or from the environment variable
named by --key-env (default CONFIG_SIGNING_PRIVATE_KEY_PEM). It is never
printed, logged or written. `public-key` prints the SEC1 public key for the
build-time CONFIG_SIGNING_POLICY file; it needs only the private key or a
public-key PEM.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import pathlib
import struct
import sys

MAGIC = b"RP2CFG01"
FORMAT_VERSION = 1
SIGNED_BYTES = 224
HEADER_BYTES = 288
PAYLOAD_FORMAT_JSON = 1
TARGET_SCOPE_DEVICE = 1
IMPORT_SCHEMA_VERSION = 0x80000001
# CONFIG_STORE_MAX_PAYLOAD_SIZE_BYTES (40 448) bounds the whole uploaded package.
MAX_PACKAGE_BYTES = 40448
MAX_PAYLOAD_BYTES = MAX_PACKAGE_BYTES - HEADER_BYTES
P256_ORDER = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
DEFAULT_HARDWARE_PROFILE = "waveshare_core2350b_16m8m"
DEFAULT_FIRMWARE_PROFILE = "device_profile_basic"
DEFAULT_KEY_ENV = "CONFIG_SIGNING_PRIVATE_KEY_PEM"
ID_CHARACTERS = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-")


def padded_id(value: str, size: int = 32) -> bytes:
    encoded = value.encode("ascii")
    if not 0 < len(encoded) < size or any(byte not in ID_CHARACTERS for byte in encoded):
        raise ValueError(f"identifier {value!r} must be 1..{size - 1} characters of [A-Za-z0-9_.-]")
    return encoded + b"\0" * (size - len(encoded))


def padded_target(value: str) -> bytes:
    encoded = value.encode("ascii")
    if not 0 < len(encoded) < 64 or any(byte <= 0x20 or byte >= 0x7F or byte in b'"\\' for byte in encoded):
        raise ValueError("target device must be 1..63 printable ASCII characters without space, quote or backslash")
    return encoded + b"\0" * (64 - len(encoded))


def build_signed_header(payload: bytes, *, key_id: int, sequence: int, payload_schema_version: int,
                        target_device: str, hardware_profile: str = DEFAULT_HARDWARE_PROFILE,
                        firmware_profile: str = DEFAULT_FIRMWARE_PROFILE) -> bytearray:
    """Bytes [0, 224): every field the signature covers."""
    if not 0 < len(payload) <= MAX_PAYLOAD_BYTES:
        raise ValueError(f"payload must be 1..{MAX_PAYLOAD_BYTES} bytes")
    for name, value in (("key id", key_id), ("sequence", sequence), ("schema version", payload_schema_version)):
        if not 0 < value <= 0xFFFFFFFF:
            raise ValueError(f"{name} must be 1..4294967295")
    if payload_schema_version == IMPORT_SCHEMA_VERSION:
        raise ValueError("payload schema version may not be the package marker")
    header = bytearray(SIGNED_BYTES)
    header[0:8] = MAGIC
    struct.pack_into("<HHIIIIIII", header, 8, FORMAT_VERSION, SIGNED_BYTES, HEADER_BYTES, key_id,
                     len(payload), payload_schema_version, PAYLOAD_FORMAT_JSON, sequence, TARGET_SCOPE_DEVICE)
    header[40:72] = padded_id(hardware_profile)
    header[72:104] = padded_id(firmware_profile)
    header[104:168] = padded_target(target_device)
    header[168:200] = hashlib.sha256(payload).digest()
    return header


def low_s_signature(private_key, signed: bytes) -> bytes:
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

    r, s = decode_dss_signature(private_key.sign(bytes(signed), ec.ECDSA(hashes.SHA256())))
    if s > P256_ORDER // 2:
        s = P256_ORDER - s
    return r.to_bytes(32, "big") + s.to_bytes(32, "big")


def build_package(payload: bytes, private_key, **fields) -> bytes:
    header = build_signed_header(payload, **fields)
    return bytes(header) + low_s_signature(private_key, header) + payload


def public_key_sec1(key) -> bytes:
    public = key.public_key() if hasattr(key, "private_numbers") else key
    numbers = public.public_numbers()
    return b"\x04" + numbers.x.to_bytes(32, "big") + numbers.y.to_bytes(32, "big")


def load_private_key(path: str | None, env_name: str):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    if path:
        data = pathlib.Path(path).read_bytes()
    else:
        text = os.environ.get(env_name)
        if not text:
            raise ValueError(f"no signing key: pass --key or set {env_name}")
        data = text.encode("ascii")
    key = serialization.load_pem_private_key(data, password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise ValueError("signing key must be an unencrypted P-256 (secp256r1) private key")
    return key


def load_stage_config():
    spec = importlib.util.spec_from_file_location(
        "stage_config_for_signing", pathlib.Path(__file__).resolve().parent / "stage_config.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def canonical_payload(config_path: str) -> tuple[bytes, int]:
    """The exact bytes stage_config.py would upload unsigned, and their schemaVersion."""
    info = load_stage_config().load_and_prepare_config(config_path)
    return info["payload_bytes"], int(info["schema_version"])


def run_sign(args) -> int:
    payload, schema_version = canonical_payload(args.config_path)
    key = load_private_key(args.key, args.key_env)
    package = build_package(payload, key, key_id=args.key_id, sequence=args.sequence,
                            payload_schema_version=schema_version, target_device=args.target_device,
                            hardware_profile=args.hardware_profile, firmware_profile=args.firmware_profile)
    output = pathlib.Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(package)
    print(f"Wrote {output} ({len(package)} bytes): key_id={args.key_id} sequence={args.sequence} "
          f"target={args.target_device} schema={schema_version} "
          f"payload_sha256={hashlib.sha256(payload).hexdigest()}")
    return 0


def run_public_key(args) -> int:
    if args.public_pem:
        from cryptography.hazmat.primitives import serialization
        key = serialization.load_pem_public_key(pathlib.Path(args.public_pem).read_bytes())
    else:
        key = load_private_key(args.key, args.key_env)
    print(json.dumps({"key_id": args.key_id, "public_key_sec1": public_key_sec1(key).hex()}))
    return 0


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    sign = sub.add_parser("sign", help="Sign a configuration JSON for one device")
    sign.add_argument("config_path")
    sign.add_argument("--output", required=True)
    sign.add_argument("--key", help="P-256 private key PEM file")
    sign.add_argument("--key-env", default=DEFAULT_KEY_ENV, help="Environment variable holding the key PEM")
    sign.add_argument("--key-id", type=int, required=True)
    sign.add_argument("--sequence", type=int, required=True,
                      help="Must exceed the highest sequence the device has accepted")
    sign.add_argument("--target-device", required=True,
                      help="productInstanceUri of the device's RUNNING configuration")
    sign.add_argument("--hardware-profile", default=DEFAULT_HARDWARE_PROFILE)
    sign.add_argument("--firmware-profile", default=DEFAULT_FIRMWARE_PROFILE)
    sign.set_defaults(handler=run_sign)

    public = sub.add_parser("public-key", help="Print the policy entry for a key")
    public.add_argument("--key-id", type=int, required=True)
    public.add_argument("--key", help="P-256 private key PEM file")
    public.add_argument("--key-env", default=DEFAULT_KEY_ENV)
    public.add_argument("--public-pem", help="Public key PEM instead of the private key")
    public.set_defaults(handler=run_public_key)
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    try:
        return args.handler(args)
    except (ValueError, OSError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
