#!/usr/bin/env python3
"""Focused host checks for the v0.6.0 signed OTA client sequence."""

import asyncio
import hashlib
import json
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "static" / "tools"))

import stage_ota  # noqa: E402


class FakeNodeId:
    @staticmethod
    def from_string(value):
        return value


class FakeVariant:
    def __init__(self, value, variant_type):
        self.value = value
        self.variant_type = variant_type


class FakeUa:
    NodeId = FakeNodeId
    Variant = FakeVariant
    VariantType = SimpleNamespace(UInt32="UInt32", ByteString="ByteString")


class FakeFirmware:
    def __init__(self, status, rejected_method=None):
        self.status = status
        self.rejected_method = rejected_method
        self.calls = []

    async def call_method(self, method_id, *args):
        self.calls.append((method_id, args))
        if method_id == stage_ota.METHOD_GET_STATUS:
            return json.dumps(self.status)
        if method_id == self.rejected_method:
            return False
        return True


class FakeClient:
    def __init__(self, firmware):
        self.firmware = firmware

    def get_node(self, node_id):
        assert node_id == stage_ota.FIRMWARE_NODE_ID
        return self.firmware


class FakeConnectedClient(FakeClient):
    def __init__(self, firmware):
        super().__init__(firmware)
        self.connected = False
        self.disconnected = False

    async def connect(self):
        self.connected = True

    async def disconnect(self):
        self.disconnected = True


def make_signed_manifest(payload, version_number):
    manifest = bytearray(stage_ota.SIGNED_MANIFEST_BYTES)
    manifest[:8] = stage_ota.SIGNED_MANIFEST_MAGIC
    manifest[8:10] = (1).to_bytes(2, byteorder="little")
    manifest[10:12] = (256).to_bytes(2, byteorder="little")
    manifest[12:16] = stage_ota.SIGNED_MANIFEST_BYTES.to_bytes(4, byteorder="little")
    manifest[24:28] = len(payload).to_bytes(4, byteorder="little")
    manifest[28:32] = version_number.to_bytes(4, byteorder="little")
    manifest[144:176] = hashlib.sha256(payload).digest()
    return bytes(manifest)


def payload_info(payload_path, payload, version_number):
    return {
        "payload_path": payload_path,
        "image_size": len(payload),
        "image_crc32": 0x12345678,
        "version_number": version_number,
        "payload_sha256": hashlib.sha256(payload).hexdigest(),
    }


def args_for(signed_manifest, *, resume_active=False):
    return SimpleNamespace(
        signed_manifest=str(signed_manifest),
        skip_pre_status=False,
        skip_post_status=False,
        resume_active=resume_active,
        chunk_size=4,
    )


def status_for(*, active=False, offset=0):
    return {
        "sessionActive": active,
        "expectedImageSize": 8,
        "expectedImageCrc32": "0x12345678",
        "versionNumber": 0x00060000,
        "bytesWritten": offset,
        "remainingBytes": 8 - offset,
        "maxChunkBytes": 4,
        "otaState": "STAGED_IN_BANK_B",
    }


async def verify_sequences(directory):
    payload = b"signed!!"
    version_number = 0x00060000
    payload_path = directory / "payload.bin"
    payload_path.write_bytes(payload)
    signed_manifest_path = directory / "payload.manifest.bin"
    signed_manifest_path.write_bytes(make_signed_manifest(payload, version_number))
    info = payload_info(payload_path, payload, version_number)

    previous_ua = stage_ota.ua
    stage_ota.ua = FakeUa
    try:
        invalid_manifest_path = directory / "invalid.manifest.bin"
        invalid_manifest_path.write_bytes(b"short")
        invalid_firmware = FakeFirmware(status_for())
        try:
            await stage_ota.stage_payload(
                FakeClient(invalid_firmware), args_for(invalid_manifest_path), info
            )
        except ValueError as exc:
            assert "exactly" in str(exc)
        else:
            raise AssertionError("invalid signed manifest began an upload")
        assert not invalid_firmware.calls

        firmware = FakeFirmware(status_for())
        await stage_ota.stage_payload(
            FakeClient(firmware), args_for(signed_manifest_path), info
        )
        methods = [method for method, _args in firmware.calls]
        assert methods == [
            stage_ota.METHOD_GET_STATUS,
            stage_ota.METHOD_BEGIN,
            stage_ota.METHOD_SET_MANIFEST,
            stage_ota.METHOD_WRITE,
            stage_ota.METHOD_WRITE,
            stage_ota.METHOD_FINALIZE,
            stage_ota.METHOD_GET_STATUS,
        ]
        assert stage_ota.METHOD_ACTIVATE not in methods
        attached = firmware.calls[2][1][0]
        assert attached.value == signed_manifest_path.read_bytes()

        # A disconnected client may resume a matching session only by
        # retransmitting its identical signed-manifest bytes before chunks.
        resumed_firmware = FakeFirmware(status_for(active=True, offset=4))
        await stage_ota.stage_payload(
            FakeClient(resumed_firmware), args_for(signed_manifest_path, resume_active=True), info
        )
        resumed_methods = [method for method, _args in resumed_firmware.calls]
        assert resumed_methods == [
            stage_ota.METHOD_GET_STATUS,
            stage_ota.METHOD_SET_MANIFEST,
            stage_ota.METHOD_WRITE,
            stage_ota.METHOD_FINALIZE,
            stage_ota.METHOD_GET_STATUS,
        ]

        # A service rejection of an attachment (including a changed reattach)
        # writes no image data and never reaches Finalize.
        rejected_firmware = FakeFirmware(
            status_for(), rejected_method=stage_ota.METHOD_SET_MANIFEST
        )
        try:
            await stage_ota.stage_payload(
                FakeClient(rejected_firmware), args_for(signed_manifest_path), info
            )
        except RuntimeError as exc:
            assert "SetFirmwareManifest returned false" in str(exc)
        else:
            raise AssertionError("rejected signed-manifest attachment was accepted")
        rejected_methods = [method for method, _args in rejected_firmware.calls]
        assert stage_ota.METHOD_WRITE not in rejected_methods
        assert stage_ota.METHOD_FINALIZE not in rejected_methods
        assert rejected_methods[-1] == stage_ota.METHOD_ABORT

        # The CLI's standalone activation path uses a new client/session and
        # never replays Begin, manifest attachment, writes, or Finalize.
        fresh_firmware = FakeFirmware(status_for())
        fresh_client = FakeConnectedClient(fresh_firmware)
        previous_client = stage_ota.Client
        previous_parse_args = stage_ota.parse_args
        previous_require_asyncua = stage_ota.require_asyncua
        previous_configure_security = stage_ota.configure_client_security
        stage_ota.Client = lambda **_kwargs: fresh_client
        stage_ota.parse_args = lambda: SimpleNamespace(
            chunk_size=4,
            reboot_after_finalize=False,
            status_only=False,
            reboot_only=False,
            activate=True,
            signed_manifest=None,
            username=None,
            password=None,
            server_url="opc.tcp://test:4840",
            timeout=1.0,
        )
        stage_ota.require_asyncua = lambda: None

        async def no_security(*_args):
            return None

        stage_ota.configure_client_security = no_security
        try:
            await stage_ota.main_async()
        finally:
            stage_ota.Client = previous_client
            stage_ota.parse_args = previous_parse_args
            stage_ota.require_asyncua = previous_require_asyncua
            stage_ota.configure_client_security = previous_configure_security
        assert fresh_client.connected and fresh_client.disconnected
        assert [method for method, _args in fresh_firmware.calls] == [stage_ota.METHOD_ACTIVATE]
    finally:
        stage_ota.ua = previous_ua


def main():
    with tempfile.TemporaryDirectory() as temporary_directory:
        directory = Path(temporary_directory)
        payload = b"signed!!"
        version_number = 0x00060000
        payload_path = directory / "payload.bin"
        payload_path.write_bytes(payload)
        signed_manifest_path = directory / "payload.manifest.bin"
        signed_manifest_path.write_bytes(make_signed_manifest(payload, version_number))
        info = payload_info(payload_path, payload, version_number)

        loaded = stage_ota.load_signed_manifest(signed_manifest_path, info)
        assert loaded["manifest_bytes"] == signed_manifest_path.read_bytes()

        for mutation, expected in (
            (b"short", "exactly"),
            (b"BADMAGIC" + signed_manifest_path.read_bytes()[8:], "magic"),
        ):
            signed_manifest_path.write_bytes(mutation)
            try:
                stage_ota.load_signed_manifest(signed_manifest_path, info)
            except ValueError as exc:
                assert expected in str(exc)
            else:
                raise AssertionError(f"unsafe signed manifest was accepted: {expected}")

        signed_manifest_path.write_bytes(make_signed_manifest(payload, version_number + 1))
        try:
            stage_ota.load_signed_manifest(signed_manifest_path, info)
        except ValueError as exc:
            assert "version mismatch" in str(exc)
        else:
            raise AssertionError("signed manifest for another version was accepted")

        changed_hash = bytearray(make_signed_manifest(payload, version_number))
        changed_hash[144] ^= 0x01
        signed_manifest_path.write_bytes(changed_hash)
        try:
            stage_ota.load_signed_manifest(signed_manifest_path, info)
        except ValueError as exc:
            assert "image hash" in str(exc)
        else:
            raise AssertionError("signed manifest for different payload content was accepted")

        signed_manifest_path.write_bytes(make_signed_manifest(payload, version_number))
        asyncio.run(verify_sequences(directory))

    print("Signed OTA client host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
