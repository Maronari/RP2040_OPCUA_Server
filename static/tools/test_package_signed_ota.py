#!/usr/bin/env python3
"""Verify signed artifact serialization and reject mixed release inputs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "ota" / "tools"))
import package_signed_ota as ota


VERSION = 393216
COMMIT = "12ab34cd56ef" * 3 + "78ab"


def json_bytes(value):
    return json.dumps(value).encode()


def elf(payload, origin):
    ident = b"\x7fELF\x01\x01\x01" + bytes(9)
    header = struct.pack("<16sHHIIIIIHHHHHH", ident, 2, 40, 1, origin + 9,
                         52, 0, 0, 52, 32, 1, 0, 0, 0)
    segment = struct.pack("<8I", 1, 84, origin, origin, len(payload), len(payload), 5, 1)
    return header + segment + payload


def uf2_block(address, data, family=ota.UF2_ARM_S, flags=0x2000, count=1):
    return struct.pack("<8I", *ota.UF2_MAGIC, flags, address, ota.PAGE, 0, count, family
                       ) + data.ljust(476, b"\0") + struct.pack("<I", ota.UF2_END)


class PackageTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.args = argparse.Namespace(build_dir=root / "build", output_dir=root / "out",
                                       provenance=root / "provenance.json", policy=root / "policy.json",
                                       tag="v0.6.0", commit=COMMIT)
        self.key = ec.generate_private_key(ec.SECP256R1())
        self.point = self.key.public_key().public_bytes(serialization.Encoding.X962,
                                                       serialization.PublicFormat.UncompressedPoint)
        self.secret = self.key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                             serialization.NoEncryption()).decode("ascii")
        policy = dict(zip(("hardware_profile_id", "firmware_profile_id", "driver_pack_id",
                           "driver_pack_contract_version"), ota.IDENTITY))
        policy.update(board_revision=2, key_id=7, public_key_sec1=self.point.hex())
        self.args.policy.write_bytes(json_bytes(policy))
        regions = {name: {"origin": hex(ota.BASE + offset), "offset_bytes": offset, "size_bytes": size}
                   for name, offset, size in (("bootloader", 0, ota.APP_OFFSET),
                                              ("bank_a", ota.APP_OFFSET, ota.PAYLOAD_CAP + ota.SECTOR),
                                              ("bank_c", ota.SLOT_C_OFFSET, ota.PAYLOAD_CAP + ota.SECTOR),
                                              ("state", ota.STATE_OFFSET, 65536))}
        self.files = {
            ota.LAYOUT: json_bytes({"board": ota.BOARD, "platform": "rp2350-arm-s", "regions": regions,
                                    "firmware": {"version": "0.6.0", "version_number": VERSION}}),
            ota.POLICY: json_bytes(policy),
            ota.CONFIG: json_bytes({"device": {"fwRevision": "0.6.0", "gitHash": COMMIT[:12]}}),
        }
        for stem, origin in ((ota.APP, ota.BASE + ota.APP_OFFSET), (ota.LOADER, ota.BASE)):
            payload = struct.pack("<2I", 0x20082000, origin + 9) + self.point
            absolute = (uf2_block(ota.BASE + 0xFFFF00, b"\xef" * 256 + struct.pack("<I", ota.UF2_IGNORE),
                                  ota.UF2_ABSOLUTE, 0xA000, 2)
                        if stem == ota.LOADER else b"")
            self.files.update({stem + ".bin": payload, stem + ".elf": elf(payload, origin),
                               stem + ".uf2": absolute + uf2_block(origin, payload)})
        self.write_inputs()

    def write_inputs(self):
        for name, data in self.files.items():
            path = self.args.build_dir / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        self.args.provenance.write_bytes(json_bytes({"commit": COMMIT, "firmware_version": "0.6.0",
            "driver_pack": "base", "toolchain": "fixture arm-none-eabi compiler",
            "files": {name: ota.digest(data) for name, data in self.files.items()}}))

    def package(self, secret=None):
        with patch.dict(os.environ, {ota.SECRET: self.secret if secret is None else secret}):
            ota.package(self.args)

    def test_signed_manifest_and_sparse_factory_image(self):
        self.package()
        read = lambda name: (self.args.output_dir / name).read_bytes()
        manifest = read("ota_manifest.bin")
        payload = read("ota_payload.bin")
        self.assertEqual(len(manifest), 320)
        self.assertEqual(struct.unpack_from("<8sHH9I", manifest),
                         (b"RP2OTA06", 1, 256, 320, 1, 7, len(payload), VERSION,
                          ota.BASE + ota.APP_OFFSET, 2, 2, 1))
        self.assertEqual(manifest[144:176], hashlib.sha256(payload).digest())
        self.assertEqual(manifest[176:256], bytes(80))
        r, s = int.from_bytes(manifest[256:288], "big"), int.from_bytes(manifest[288:], "big")
        self.assertLessEqual(s, ota.P256_ORDER // 2)
        self.key.public_key().verify(utils.encode_dss_signature(r, s), manifest[:256],
                                     ec.ECDSA(hashes.SHA256()))
        state = read("factory_state.bin")
        self.assertEqual(state[64:384], manifest)
        crc = zlib.crc32(state[:60] + bytes(4) + state[64:1024])
        self.assertEqual(struct.unpack_from("<8sQI", state, 3840), (b"RP2COM06", 1, crc))
        self.assertEqual(state[4096:], b"\xff" * 4096)
        factory = read("factory_full.uf2")
        addressed = [struct.unpack_from("<I", factory, offset + 12)[0]
                     for offset in range(512, len(factory), 512)]
        self.assertEqual(addressed, list(range(ota.BASE, ota.BASE + len(read("factory_boot_app.bin")), 256))
                         + list(range(ota.BASE + ota.STATE_OFFSET, ota.BASE + ota.STATE_OFFSET + len(state), 256)))
        self.assertEqual(json.loads(read("ota_payload.json"))["payload_sha256"], ota.digest(payload))

    def test_missing_and_modified_build_artifact(self):
        path = self.args.build_dir / (ota.APP + ".bin")
        path.unlink()
        with self.assertRaises(FileNotFoundError):
            self.package()
        path.write_bytes(bytes(128))
        with self.assertRaisesRegex(ValueError, "provenance hash mismatch"):
            self.package()
        self.assertFalse(self.args.output_dir.exists())

    def test_rejects_wrong_key_and_version(self):
        other = ec.generate_private_key(ec.SECP256R1()).private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption()).decode("ascii")
        with self.assertRaisesRegex(ValueError, "does not match"):
            self.package(other)
        self.args.tag = "v0.6.1"
        with self.assertRaisesRegex(ValueError, "provenance"):
            self.package()

    def test_rejects_malformed_uf2_even_with_matching_hash(self):
        self.files[ota.APP + ".uf2"] = bytes(512)
        self.write_inputs()
        with self.assertRaisesRegex(ValueError, "UF2"):
            self.package()

    def test_rejects_stale_configuration_export(self):
        config = json.loads(self.files[ota.CONFIG])
        config["device"]["gitHash"] = "ee0000000000"
        self.files[ota.CONFIG] = json_bytes(config)
        self.write_inputs()
        with self.assertRaisesRegex(ValueError, "configuration export commit"):
            self.package()


if __name__ == "__main__":
    unittest.main()
