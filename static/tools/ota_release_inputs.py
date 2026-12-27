#!/usr/bin/env python3
"""Validate regular CI build outputs and record exact signing inputs."""
import argparse
import hashlib
import json
import pathlib
import re
import subprocess

LAYOUT = "generated/ota_layout/ota_layout.json"
POLICY = "generated/ota_layout/ota_policy.json"
CONFIG_POLICY = "generated/config_signing/config_signing_policy.json"
APP = "app/basic_profile/device_profile_basic_bank_a"
LOADER = "bootloader/ota_bootloader"
REQUIRED = (LAYOUT, "config_export.json", *(
    f"{target}.{suffix}" for target in (APP, LOADER) for suffix in ("bin", "elf", "uf2")
))


def build_inputs(build, commit, toolchain, require_policy):
    if not re.fullmatch(r"[a-f0-9]{40}", commit) or not toolchain.strip():
        raise ValueError("Missing full Git commit or toolchain identity")
    layout = json.loads((build / LAYOUT).read_text(encoding="utf-8"))
    version = layout["firmware"]["version"]
    config = json.loads((build / "config_export.json").read_text(encoding="utf-8-sig"))
    git_hash = config["device"]["gitHash"]
    if (config["device"]["fwRevision"] != version or
        not re.fullmatch(r"[a-f0-9]{7,40}", git_hash) or not commit.startswith(git_hash)):
        raise ValueError("Config export does not match the build version or commit")
    pack = {"waveshare_core2350b_16mb_psram8mb": "base",
            "rp2350_industrial_mvp_v1": "industrial"}[layout["board"]]
    if require_policy and pack != "base":
        raise ValueError("Signing inputs require the reference base profile")
    files = {}
    sizes = {}
    for relative in (*REQUIRED, *((POLICY, CONFIG_POLICY) if require_policy else ())):
        path = build / relative
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Missing regular artifact {relative}")
        payload = path.read_bytes()
        if not payload:
            raise ValueError(f"Empty artifact {relative}")
        suffix = path.suffix
        if suffix == ".elf" and not payload.startswith(b"\x7fELF"):
            raise ValueError(f"Malformed ELF {relative}")
        if suffix == ".uf2" and (len(payload) % 512 or any(
            payload[offset:offset + 8] != b"UF2\nWQ]\x9e" or
            payload[offset + 508:offset + 512] != b"0o\xb1\n"
            for offset in range(0, len(payload), 512)
        )):
            raise ValueError(f"Malformed UF2 {relative}")
        if suffix == ".json" and not isinstance(json.loads(payload), dict):
            raise ValueError(f"Invalid JSON object {relative}")
        files[relative] = hashlib.sha256(payload).hexdigest()
        sizes[relative] = len(payload)
    if require_policy:
        ota = json.loads((build / POLICY).read_text(encoding="utf-8"))
        signing = json.loads((build / CONFIG_POLICY).read_text(encoding="utf-8"))
        for field in ("hardware_profile_id", "firmware_profile_id"):
            if not ota.get(field) or signing.get(field) != ota[field]:
                raise ValueError(f"Configuration and OTA policies disagree on {field}")
        keys = [str(key.get("public_key_sec1", "")).lower() for key in signing.get("keys", [])]
        if not keys or "" in keys or str(ota.get("public_key_sec1", "")).lower() in keys:
            raise ValueError("Configuration signing needs its own public keys, not the OTA key")
    if sizes[f"{APP}.bin"] > layout["constraints"]["bank_payload_size_bytes"] or (
        sizes[f"{LOADER}.bin"] > layout["regions"]["bootloader"]["size_bytes"]
    ):
        raise ValueError("OTA binary exceeds its Flash region")
    return {"commit": commit, "firmware_version": version, "driver_pack": pack,
            "toolchain": toolchain.strip(), "files": files, "sizes": sizes}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--compiler", default="arm-none-eabi-gcc")
    parser.add_argument("--require-policy", action="store_true")
    args = parser.parse_args()
    compiler = subprocess.check_output([args.compiler, "--version"], text=True).splitlines()[0]
    evidence = build_inputs(args.build_dir, args.commit, compiler, args.require_policy)
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
