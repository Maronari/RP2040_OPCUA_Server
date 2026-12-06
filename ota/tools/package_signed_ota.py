#!/usr/bin/env python3
"""Package a checked RP2350 reference build using the CI signing secret."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys
import zlib

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils


APP = "app/basic_profile/device_profile_basic_bank_a"
LOADER = "bootloader/ota_bootloader"
LAYOUT = "generated/ota_layout/ota_layout.json"
POLICY = "generated/ota_layout/ota_policy.json"
CONFIG = "config_export.json"
INPUTS = (LAYOUT, POLICY, CONFIG, *(stem + ext for stem in (APP, LOADER)
                                    for ext in (".bin", ".elf", ".uf2")))
BOARD = "waveshare_core2350b_16mb_psram8mb"
IDENTITY = ("waveshare_core2350b_16m8m", "device_profile_basic", "base", 1)
BASE = 0x10000000
APP_OFFSET = 0x40000
SLOT_C_OFFSET = 0xA50000
STATE_OFFSET = 0xFF0000
PAYLOAD_CAP = 5271552
SECTOR = 4096
PAGE = 256
P256_ORDER = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
UF2_MAGIC = (0x0A324655, 0x9E5D5157)
UF2_END = 0x0AB16F30
UF2_ARM_S = 0xE48BFF59
UF2_ABSOLUTE = 0xE48BFF57
UF2_IGNORE = 0x9957E304
SECRET = "OTA_SIGNING_PRIVATE_KEY_PEM"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_bounded(path, limit):
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    require(0 < len(data) <= limit, f"invalid length for {path.name}")
    return data


def digest(data):
    return hashlib.sha256(data).hexdigest()


def pad(data, size):
    require(len(data) <= size, "artifact exceeds its region")
    return data.ljust(size, b"\xff")


def check_elf(elf, payload, origin):
    header = struct.unpack_from("<16sHHIIIIIHHHHHH", elf)
    ident, kind, machine, _, entry, phoff, _, _, _, phsize, phnum, *_ = header
    require(ident[:7] == b"\x7fELF\x01\x01\x01" and (kind, machine) == (2, 40),
            "expected executable little-endian ARM ELF")
    require(phsize == 32 and 0 < phnum <= 64 and phoff + phsize * phnum <= len(elf),
            "invalid ELF program headers")
    require(entry & 1 and origin <= (entry & ~1) < origin + len(payload),
            "ELF entry is outside the expected Flash region")
    reconstructed = bytearray(len(payload))
    ranges = []
    for index in range(phnum):
        kind, offset, _, physical, size, *_ = struct.unpack_from("<8I", elf, phoff + index * phsize)
        if kind != 1 or not size:
            continue
        start = physical - origin
        require(0 <= start <= len(payload) - size and offset + size <= len(elf),
                "ELF load segment outside corresponding BIN")
        reconstructed[start:start + size] = elf[offset:offset + size]
        ranges.append((start, start + size))
    ranges.sort()
    require(ranges and ranges[0][0] == 0 and ranges[-1][1] == len(payload) and
            all(before[1] <= after[0] for before, after in zip(ranges, ranges[1:])) and
            reconstructed == payload, "ELF load segments do not reproduce the BIN")


def check_uf2(uf2, payload, origin):
    require(len(uf2) % 512 == 0, "truncated UF2 block")
    absolute = None
    data_count = (len(payload) + PAGE - 1) // PAGE
    index = 0
    for offset in range(0, len(uf2), 512):
        block = uf2[offset:offset + 512]
        first, second, flags, address, size, number, count, family = struct.unpack_from("<8I", block)
        require((first, second) == UF2_MAGIC and struct.unpack_from("<I", block, 508)[0] == UF2_END
                and size == PAGE, "invalid UF2 header")
        if family == UF2_ABSOLUTE and flags == 0xA000 and offset == 0:
            require(address == BASE + 0xFFFF00 and number == 0 and count == 2 and
                    block[32:288] == b"\xef" * PAGE and
                    struct.unpack_from("<I", block, 288)[0] == UF2_IGNORE,
                    "invalid RP2350 absolute ignore block")
            absolute = block
            continue
        require(family == UF2_ARM_S and flags == 0x2000 and number == index and
                count == data_count and address == origin + index * PAGE and index < data_count,
                "unexpected UF2 block address, flags, family, or sequence")
        chunk = payload[index * PAGE:(index + 1) * PAGE]
        require(block[32:32 + len(chunk)] == chunk and
                not any(block[32 + len(chunk):288]), "UF2 data does not match BIN")
        index += 1
    require(index == data_count, "UF2 does not cover the full BIN")
    return absolute


def sign_manifest(payload, version, policy, key):
    point = key.public_key().public_bytes(serialization.Encoding.X962,
                                         serialization.PublicFormat.UncompressedPoint)
    require(point.hex() == policy["public_key_sec1"].lower(),
            "signing key does not match the compiled public policy")
    revision = policy["board_revision"]
    prefix = struct.pack("<8sHH9I", b"RP2OTA06", 1, 256, 320, 1, policy["key_id"],
                         len(payload), version, BASE + APP_OFFSET, revision, revision, IDENTITY[3])
    prefix += b"".join(field.encode("ascii").ljust(32, b"\0") for field in IDENTITY[:3])
    prefix += hashlib.sha256(payload).digest() + bytes(80)
    signature = key.sign(prefix, ec.ECDSA(hashes.SHA256()))
    r, s = utils.decode_dss_signature(signature)
    return prefix + r.to_bytes(32, "big") + min(s, P256_ORDER - s).to_bytes(32, "big")


def initial_state(manifest, version):
    record = bytearray(1024)
    struct.pack_into("<8sHHIQ4I", record, 0, b"RP2OST06", 2, 1024, 0, 1,
                     version, 0, 0x06000001, 1)
    record[64:384] = manifest
    crc = zlib.crc32(record)
    struct.pack_into("<I", record, 60, crc)
    return pad(record, 3840) + struct.pack("<8sQI", b"RP2COM06", 1, crc) + bytes(236) + b"\xff" * SECTOR


def factory_uf2(boot_app, state, absolute):
    regions = ((BASE, boot_app), (BASE + STATE_OFFSET, state))
    count = sum(len(data) // PAGE for _, data in regions)
    blocks = [absolute]
    for address, data in regions:
        for offset in range(0, len(data), PAGE):
            blocks.append(struct.pack("<8I", *UF2_MAGIC, 0x2000, address + offset,
                                      PAGE, len(blocks) - 1, count, UF2_ARM_S)
                          + data[offset:offset + PAGE] + bytes(220) + struct.pack("<I", UF2_END))
    return b"".join(blocks)


def package(args):
    require(re.fullmatch(r"[0-9a-f]{40}", args.commit), "expected a full source commit SHA")
    match = re.fullmatch(r"v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)", args.tag)
    require(match, "expected a canonical firmware release tag")
    major, minor, patch = map(int, match.groups())
    require(major <= 255 and minor <= 255 and patch <= 65535, "version exceeds manifest limits")
    version = (major << 24) | (minor << 16) | patch
    require(version != 0, "release version must be nonzero")
    evidence = json.loads(read_bounded(args.provenance, 65536))
    require(evidence["commit"] == args.commit and evidence["firmware_version"] == args.tag[1:] and
            evidence["driver_pack"] == "base" and isinstance(evidence["toolchain"], str) and
            evidence["toolchain"].strip(), "build provenance does not match the release")
    files = {}
    for name in INPUTS:
        limit = (32 << 20) if name.endswith(".elf") else (12 << 20) if name.endswith((".bin", ".uf2")) else 65536
        files[name] = read_bounded(args.build_dir / name, limit)
        require(digest(files[name]) == evidence["files"].get(name), f"provenance hash mismatch for {name}")
    layout, policy, config = (json.loads(files[name].decode("utf-8-sig"))
                              for name in (LAYOUT, POLICY, CONFIG))
    require(json.loads(read_bounded(args.policy, 65536).decode("utf-8-sig")) == policy,
            "packaging policy differs from the checked build policy")
    require(tuple(policy[field] for field in ("hardware_profile_id", "firmware_profile_id",
                                              "driver_pack_id", "driver_pack_contract_version"))
            == IDENTITY, "unsupported production build identity")
    require(all(type(policy[field]) is int and 0 < policy[field] <= 0xFFFFFFFF
                for field in ("board_revision", "key_id")), "invalid production revision or key ID")
    require(re.fullmatch(r"04[0-9a-fA-F]{128}", policy["public_key_sec1"]),
            "invalid policy SEC1 public point")
    require(layout["board"] == BOARD and layout["platform"] == "rp2350-arm-s" and
            layout["firmware"] == {"version": args.tag[1:], "version_number": version} and
            config["device"]["fwRevision"] == args.tag[1:], "build identity/version mismatch")
    config_commit = config["device"]["gitHash"]
    require(re.fullmatch(r"[0-9a-f]{7,40}", config_commit) and args.commit.startswith(config_commit),
            "configuration export commit does not match the release")
    regions = layout["regions"]
    for name, offset, size in (("bootloader", 0, APP_OFFSET),
                               ("bank_a", APP_OFFSET, PAYLOAD_CAP + SECTOR),
                               ("bank_c", SLOT_C_OFFSET, PAYLOAD_CAP + SECTOR),
                               ("state", STATE_OFFSET, 65536)):
        region = regions[name]
        require((region["offset_bytes"], int(region["origin"], 16), region["size_bytes"]) ==
                (offset, BASE + offset, size), f"incompatible {name} Flash layout")
    payload, loader = files[APP + ".bin"], files[LOADER + ".bin"]
    require(8 <= len(payload) <= PAYLOAD_CAP and 8 <= len(loader) <= APP_OFFSET,
            "BIN does not fit its Flash region")
    public_point = bytes.fromhex(policy["public_key_sec1"])
    require(public_point in payload and public_point in loader,
            "compiled application and loader must contain the pinned public key")
    for stem, data, origin in ((APP, payload, BASE + APP_OFFSET), (LOADER, loader, BASE)):
        check_elf(files[stem + ".elf"], data, origin)
    stack, reset = struct.unpack_from("<2I", payload)
    require(0x20000000 <= stack <= 0x20082000 and stack % 8 == 0 and reset & 1 and
            BASE + APP_OFFSET <= (reset & ~1) < BASE + APP_OFFSET + len(payload),
            "invalid A-linked application vectors")
    check_uf2(files[APP + ".uf2"], payload, BASE + APP_OFFSET)
    absolute = check_uf2(files[LOADER + ".uf2"], loader, BASE)
    require(absolute is not None, "RP2350 loader UF2 lacks the absolute boot block")
    pem = os.environ.get(SECRET, "")
    require(0 < len(pem) <= 8192, "signing secret missing or out of bounds")
    try:
        key = serialization.load_pem_private_key(pem.encode("ascii"), password=None)
    except (ValueError, TypeError, UnicodeError):
        raise ValueError("invalid signing key PEM") from None
    require(isinstance(key, ec.EllipticCurvePrivateKey) and isinstance(key.curve, ec.SECP256R1),
            "signing key must be ECDSA P-256")
    manifest = sign_manifest(payload, version, policy, key)
    boot_app = pad(loader, APP_OFFSET) + pad(payload, PAYLOAD_CAP) + pad(manifest, SECTOR)
    state = initial_state(manifest, version)
    meta = {"format_version": 1, "board": BOARD, "platform": layout["platform"],
            "payload_file": "ota_payload.bin", "payload_size_bytes": len(payload),
            "payload_sha256": digest(payload), "payload_crc32": f"0x{zlib.crc32(payload):08x}",
            "execution_origin": f"0x{BASE + APP_OFFSET:08x}",
            "staging_offset": f"0x{SLOT_C_OFFSET:08x}", "firmware_version": args.tag[1:],
            "version_number": version, "git_hash": args.commit}
    outputs = {"ota_payload.bin": payload, "ota_manifest.bin": manifest,
               "factory_boot_app.bin": boot_app, "factory_state.bin": state,
               "factory_full.uf2": factory_uf2(boot_app, state, absolute),
               "ota_payload.json": (json.dumps(meta, indent=2) + "\n").encode()}
    release = {"build": evidence, "tag": args.tag, "policy": policy,
               "files": {name: {"size_bytes": len(data), "sha256": digest(data)}
                         for name, data in outputs.items()}}
    outputs["release_provenance.json"] = (json.dumps(release, indent=2) + "\n").encode()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    require(not any(args.output_dir.iterdir()), "output directory must be empty")
    for name, data in outputs.items():
        (args.output_dir / name).write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("build-dir", "provenance", "policy", "output-dir"):
        parser.add_argument("--" + field, type=Path, required=True)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--commit", required=True)
    try:
        package(parser.parse_args())
    except (ValueError, KeyError, TypeError, OSError, struct.error) as error:
        print(f"OTA packaging failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
