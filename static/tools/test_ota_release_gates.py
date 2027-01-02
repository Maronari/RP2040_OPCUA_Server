#!/usr/bin/env python3
"""Verify OTA input refusal paths without GitHub credentials or a signing key."""
import json
import os
import pathlib
import re
import tempfile
import unittest
from unittest.mock import patch

import check_ota_release_ref
from ota_release_inputs import APP, CONFIG_POLICY, LAYOUT, POLICY, REQUIRED, build_inputs


class ReleaseGates(unittest.TestCase):
    def test_denies_non_release_refs_before_repo_or_git_access(self):
        samples = (
            ("pull_request", "refs/tags/v0.6.0", "true"),
            ("push", "refs/heads/main", "true"),
            ("push", "refs/tags/v0.6.0", "false"),
            ("push", "refs/tags/v0.6.0-preview", "true"),
            ("workflow_dispatch", "refs/tags/v0.6.0", "true"),
        )
        for event, ref, protected in samples:
            with self.subTest(event=event, ref=ref), patch.dict(os.environ, {
                "GITHUB_EVENT_NAME": event, "GITHUB_REF": ref,
                "GITHUB_REF_PROTECTED": protected, "GITHUB_SHA": "a" * 40,
                "GITHUB_REPOSITORY": "owner/repo",
            }), patch("subprocess.check_output") as git:
                with self.assertRaisesRegex(SystemExit, "protected semantic-version tag"):
                    check_ota_release_ref.main()
                git.assert_not_called()

    def test_denies_non_owner_trigger_or_rerun(self):
        for actor, triggering_actor in (("someone", "owner"), ("owner", "someone")):
            with patch.dict(os.environ, {
                "GITHUB_EVENT_NAME": "push", "GITHUB_REF": "refs/tags/v0.6.0",
                "GITHUB_REF_PROTECTED": "true", "GITHUB_SHA": "a" * 40,
                "GITHUB_REPOSITORY": "owner/repo", "GITHUB_ACTOR": actor,
                "OTA_TRIGGERING_ACTOR": triggering_actor,
            }), patch("subprocess.check_output") as git:
                with self.assertRaisesRegex(SystemExit, "repository owner"):
                    check_ota_release_ref.main()
                git.assert_not_called()

    def test_missing_and_malformed_inputs_are_blocking(self):
        with tempfile.TemporaryDirectory() as temporary:
            build = pathlib.Path(temporary)
            for name in REQUIRED:
                path = build / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes({
                    ".elf": b"\x7fELF", ".bin": b"image", ".json": b"{}",
                    ".uf2": b"UF2\nWQ]\x9e" + bytes(500) + b"0o\xb1\n",
                }[path.suffix])
            (build / LAYOUT).write_text(json.dumps({
                "firmware": {"version": "0.6.0"},
                "board": "waveshare_core2350b_16mb_psram8mb",
                "constraints": {"bank_payload_size_bytes": 1000},
                "regions": {"bootloader": {"size_bytes": 1000}},
            }))
            (build / "config_export.json").write_text(json.dumps({
                "device": {"gitHash": "a" * 12, "fwRevision": "0.6.0"},
            }))
            self.assertEqual(len(build_inputs(build, "a" * 40, "toolchain", False)["files"]),
                             len(REQUIRED))
            with self.assertRaisesRegex(ValueError, "Missing regular artifact"):
                build_inputs(build, "a" * 40, "toolchain", True)
            profile = {"hardware_profile_id": "board", "firmware_profile_id": "basic"}
            (build / POLICY).write_text(json.dumps({**profile, "public_key_sec1": "04AA"}))
            with self.assertRaisesRegex(ValueError, "Missing regular artifact .*config_signing"):
                build_inputs(build, "a" * 40, "toolchain", True)
            (build / CONFIG_POLICY).parent.mkdir(parents=True)
            for policy, message in (
                ({**profile, "keys": [{"key_id": 1, "public_key_sec1": "04aa"}]}, "own public keys"),
                ({**profile, "keys": []}, "own public keys"),
                ({**profile, "hardware_profile_id": "other", "keys": [{"public_key_sec1": "04bb"}]}, "disagree"),
            ):
                (build / CONFIG_POLICY).write_text(json.dumps(policy))
                with self.assertRaisesRegex(ValueError, message):
                    build_inputs(build, "a" * 40, "toolchain", True)
            (build / CONFIG_POLICY).write_text(json.dumps(
                {**profile, "keys": [{"key_id": 1, "public_key_sec1": "04bb"}]}))
            self.assertIn(CONFIG_POLICY, build_inputs(build, "a" * 40, "toolchain", True)["files"])
            (build / (APP + ".uf2")).write_bytes(b"bad")
            with self.assertRaisesRegex(ValueError, "Malformed UF2"):
                build_inputs(build, "a" * 40, "toolchain", False)


    def test_blocking_cppcheck_variants(self):
        workflow = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/build.yml").read_text(
            encoding="utf-8")
        analysis = workflow.split("\n  analysis:", 1)[1].split("\n  renode_experiment:", 1)[0]
        self.assertNotRegex(analysis, r"continue-on-error|\|\|\s*true|set \+e")
        run, upload = analysis.split("uses: actions/upload-artifact@", 1)
        self.assertRegex(run, r"set -e\s+(?:#.*\s+)*for pack in base industrial; do\s+for computed in OFF ON; do")
        inner = run.split("for computed in OFF ON; do", 1)[1].split("done", 1)[0]
        for token in ('variant="${pack}-${computed}"', 'cmake -S . -B "build-${variant}"',
                      '-DFIRMWARE_DRIVER_PACK="${pack}"', '-DFIRMWARE_ENABLE_COMPUTED_CHANNELS:BOOL="${computed}"',
                      'run_first_party_cppcheck.py --build-dir "build-${variant}"'):
            self.assertIn(token, " ".join(inner.replace("\\\n", " ").split()))
        for option, ext in (("xml", "xml"), ("text", "txt")):
            self.assertIn(f'--{option}-output "build-reports/cppcheck-${{variant}}.{ext}"', inner)
            self.assertIn(f"build-reports/cppcheck-*.{ext}", upload)
        self.assertIn("if-no-files-found: error", upload)

    def test_only_one_release_input_producer(self):
        workflow = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/build.yml").read_text(
            encoding="utf-8")
        firmware = workflow.split("\n  firmware:", 1)[1].split("\n  authorize_ota_signing:", 1)[0]
        rows = [dict(re.findall(r'(\w+): "?([\w-]+)"?', row))
                for row in re.findall(r"^ +- \{label: (.+)\}$", firmware, re.M)]
        self.assertEqual(len(rows), 14)
        self.assertEqual(len({r["artifact"] for r in rows}), len(rows))
        expected = {("base", kind, "OFF", "OFF") for kind in ("Debug", "Release")}
        expected.add(("industrial", "Release", "ON", "ON"))
        expected.update(("industrial", "Debug", rtu, tcp)
                        for rtu in ("OFF", "ON") for tcp in ("OFF", "ON"))
        for flag in ("OFF", "ON"):
            self.assertEqual({(r["driver_pack"], r["build_type"], r["rtu"], r["tcp"])
                              for r in rows if r["computed"] == flag}, expected)
        upload = firmware.split("- name: Upload signing inputs from this workflow run", 1)[1]
        condition = upload.split("if:", 1)[1].splitlines()[0]
        self.assertIn("matrix.driver_pack == 'base' && matrix.build_type == 'Release' && matrix.computed == 'OFF'",
                      condition)
        self.assertEqual(firmware.count("name: ota-release-inputs"), 1)

    def test_tag_build_embeds_both_public_policies(self):
        workflow = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/build.yml").read_text(
            encoding="utf-8")
        for text in ('test -n "$CONFIG_PUBLIC_POLICY_JSON"', '-DCONFIG_SIGNING_POLICY="$RUNNER_TEMP/config-policy.json"',
                     f"build/{CONFIG_POLICY}"):
            self.assertIn(text, workflow)


if __name__ == "__main__":
    unittest.main()
