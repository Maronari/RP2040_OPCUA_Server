#!/usr/bin/env python3
"""Verify OTA input refusal paths without GitHub credentials or a signing key."""
import json
import os
import pathlib
import tempfile
import unittest
from unittest.mock import patch

import check_ota_release_ref
from ota_release_inputs import APP, LAYOUT, REQUIRED, build_inputs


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
            (build / (APP + ".uf2")).write_bytes(b"bad")
            with self.assertRaisesRegex(ValueError, "Malformed UF2"):
                build_inputs(build, "a" * 40, "toolchain", False)


if __name__ == "__main__":
    unittest.main()
