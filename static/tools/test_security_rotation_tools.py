#!/usr/bin/env python3
"""Host tests for the rotation outcome reporting in rotate_identity.py and stage_trust.py.

No device and no asyncua are needed: the classification helpers are pure, the
confirmation wait is driven by a fake reconnect, and the JSON field names the
tools rely on are checked against the firmware adapter source
(opcua_model/src/model_security.c) and the service sources. Exits nonzero on failure.
"""
from __future__ import annotations

import argparse
import asyncio
import hashlib
import importlib.util
import pathlib
import re
import sys
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOLS = ROOT / "static" / "tools"


def load_tool(name):
    spec = importlib.util.spec_from_file_location(f"{name}_under_test", TOOLS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


rotate_identity = load_tool("rotate_identity")
stage_trust = load_tool("stage_trust")

THUMB_NEW = "A" * 40
THUMB_OLD = "B" * 40


def metadata(thumbprint=THUMB_NEW, active=2, pending=0, have=True):
    """Shape of ExportCertificateMetadata(): only fields the firmware already emits."""
    return {
        "haveDeviceIdentity": have,
        "thumbprint": thumbprint,
        "activeIdentityGeneration": active,
        "pendingIdentityGeneration": pending,
        "rebootRequired": pending > active,
    }


def trust_state(version, active, pending=0, have=True):
    return {
        "haveTrustList": have,
        "trustListVersion": version,
        "activeTrustGeneration": active,
        "pendingTrustGeneration": pending,
    }


class IdentityClassificationTests(unittest.TestCase):
    def classify(self, payload, expected=None):
        return rotate_identity.classify_identity_rotation(payload, expected)[0]

    def test_thumbprint_matches_device_algorithm(self):
        data = b"\x30\x82certificate-bytes"
        self.assertEqual(rotate_identity.certificate_thumbprint(data), hashlib.sha1(data).hexdigest().upper())

    def test_confirmed_with_expected_certificate(self):
        self.assertEqual(self.classify(metadata(), THUMB_NEW.lower()), rotate_identity.OUTCOME_CONFIRMED)

    def test_confirmed_without_expectation(self):
        self.assertEqual(self.classify(metadata(active=1)), rotate_identity.OUTCOME_CONFIRMED)

    def test_pending_confirmation(self):
        self.assertEqual(self.classify(metadata(active=1, pending=2), THUMB_NEW), rotate_identity.OUTCOME_PENDING)

    def test_pending_wins_over_thumbprint(self):
        # The new identity is already served while it awaits confirmation.
        self.assertEqual(self.classify(metadata(active=1, pending=2), THUMB_OLD), rotate_identity.OUTCOME_PENDING)

    def test_restored_previous_identity_is_not_active(self):
        payload = metadata(thumbprint=THUMB_OLD, active=1, pending=0)
        self.assertEqual(self.classify(payload, THUMB_NEW), rotate_identity.OUTCOME_NOT_ACTIVE)

    def test_missing_fields_are_unavailable_not_guessed(self):
        for key in ("haveDeviceIdentity", "thumbprint", "activeIdentityGeneration", "pendingIdentityGeneration"):
            payload = metadata()
            del payload[key]
            self.assertEqual(self.classify(payload, THUMB_NEW), rotate_identity.OUTCOME_UNAVAILABLE, key)
        payload = metadata()
        payload["pendingIdentityGeneration"] = "x"
        self.assertEqual(self.classify(payload), rotate_identity.OUTCOME_UNAVAILABLE)

    def test_no_identity(self):
        self.assertEqual(self.classify(metadata(have=False)), rotate_identity.OUTCOME_UNAVAILABLE)

    def test_non_object(self):
        self.assertEqual(self.classify(None), rotate_identity.OUTCOME_UNAVAILABLE)
        self.assertEqual(self.classify([1, 2]), rotate_identity.OUTCOME_UNAVAILABLE)


class ConfirmationWaitTests(unittest.TestCase):
    def setUp(self):
        self._saved_reader = rotate_identity.read_metadata_after_reboot
        self._saved_interval = rotate_identity.DEFAULT_CONFIRMATION_POLL_INTERVAL_S
        rotate_identity.DEFAULT_CONFIRMATION_POLL_INTERVAL_S = 0.0
        self.calls = []

    def tearDown(self):
        rotate_identity.read_metadata_after_reboot = self._saved_reader
        rotate_identity.DEFAULT_CONFIRMATION_POLL_INTERVAL_S = self._saved_interval

    def run_wait(self, responses, wait_seconds=5.0):
        sequence = list(responses)

        async def fake_reader(args, candidates):
            self.calls.append([pathlib.Path(c) if c is not None else None for c in candidates])
            # The new certificate must be offered first, as written to a temporary file.
            self.assertEqual(pathlib.Path(candidates[0]).read_bytes(), b"new-cert")
            return sequence.pop(0) if sequence else None

        rotate_identity.read_metadata_after_reboot = fake_reader
        args = argparse.Namespace(wait_confirmation=wait_seconds, server_cert="old_server.der")
        info = {"certificate_bytes": b"new-cert", "certificate_thumbprint": THUMB_NEW}
        asyncio.run(rotate_identity.wait_for_rotation_outcome(args, info))

    def test_waits_through_restart_and_pending_until_confirmed(self):
        self.run_wait([None, metadata(active=1, pending=2), metadata()])
        self.assertEqual(len(self.calls), 3)
        self.assertEqual(self.calls[0][1], pathlib.Path("old_server.der"))

    def test_restored_previous_identity_fails_the_tool(self):
        with self.assertRaisesRegex(RuntimeError, "not_active"):
            self.run_wait([metadata(thumbprint=THUMB_OLD, active=1)])
        self.assertEqual(len(self.calls), 1)

    def test_still_pending_at_deadline_fails_the_tool(self):
        with self.assertRaisesRegex(RuntimeError, "pending_confirmation"):
            self.run_wait([metadata(active=1, pending=2)] * 1000, wait_seconds=0.05)

    def test_deadline_without_answer_fails_the_tool(self):
        with self.assertRaisesRegex(RuntimeError, "unavailable"):
            self.run_wait([], wait_seconds=0.05)


class ImportArgumentTests(unittest.TestCase):
    def args(self, **overrides):
        values = dict(chunk_size=4096, wait_confirmation=10.0, reboot_after_apply=True, validate_only=False)
        values.update(overrides)
        return argparse.Namespace(**values)

    def test_wait_requires_reboot(self):
        with self.assertRaisesRegex(ValueError, "requires --reboot-after-apply"):
            asyncio.run(rotate_identity.run_import(self.args(reboot_after_apply=False)))

    def test_wait_rejects_validate_only(self):
        with self.assertRaisesRegex(ValueError, "validate-only"):
            asyncio.run(rotate_identity.run_import(self.args(validate_only=True)))

    def test_wait_rejects_non_positive_deadline(self):
        for value in (0.0, -1.0):
            with self.assertRaisesRegex(ValueError, "positive"):
                asyncio.run(rotate_identity.run_import(self.args(wait_confirmation=value)))


class TrustClassificationTests(unittest.TestCase):
    def test_consistent_states(self):
        self.assertTrue(stage_trust.classify_trust_state(trust_state(3, 3))[0])
        self.assertTrue(stage_trust.classify_trust_state(trust_state(4, 0, have=False))[0])

    def test_inconsistent_states(self):
        self.assertFalse(stage_trust.classify_trust_state(trust_state(3, 2))[0])
        self.assertFalse(stage_trust.classify_trust_state(trust_state(3, 3, pending=4))[0])
        self.assertFalse(stage_trust.classify_trust_state(trust_state(3, 3, have=False))[0])
        self.assertFalse(stage_trust.classify_trust_state({"trustListVersion": 1})[0])
        self.assertFalse(stage_trust.classify_trust_state(None)[0])

    def test_apply_advances_by_exactly_one(self):
        self.assertTrue(stage_trust.classify_trust_apply(trust_state(2, 2), trust_state(3, 3))[0])
        self.assertFalse(stage_trust.classify_trust_apply(trust_state(3, 3), trust_state(3, 3))[0])
        self.assertFalse(stage_trust.classify_trust_apply(trust_state(1, 1), trust_state(3, 3))[0])

    def test_apply_without_pre_status_checks_consistency_only(self):
        self.assertTrue(stage_trust.classify_trust_apply(None, trust_state(5, 5))[0])
        self.assertFalse(stage_trust.classify_trust_apply(None, trust_state(5, 4))[0])


class FirmwareContractTests(unittest.TestCase):
    """The tools read these names; they must exist in the firmware that produces them."""

    @classmethod
    def setUpClass(cls):
        cls.model = (ROOT / "opcua_model" / "src" / "model_security.c").read_text(encoding="utf-8")
        cls.service = (ROOT / "services" / "src" / "security_service.c").read_text(encoding="utf-8")
        cls.format = (ROOT / "services" / "src" / "security_store_format.c").read_text(encoding="utf-8")

    def test_identity_fields_emitted(self):
        for key in ("haveDeviceIdentity", "thumbprint", "activeIdentityGeneration", "pendingIdentityGeneration"):
            self.assertIn(f'\\"{key}\\"', self.model, key)

    def test_trust_fields_emitted(self):
        for key in ("haveTrustList", "trustListVersion", "activeTrustGeneration", "pendingTrustGeneration"):
            self.assertIn(f'\\"{key}\\"', self.model, key)

    def test_pending_generation_cleared_by_confirm_and_revert(self):
        # classify_identity_rotation() relies on pending != 0 only while a rotation awaits confirmation.
        self.assertGreaterEqual(self.format.count("record->pending_identity_generation = 0u;"), 2)

    def test_thumbprint_is_uppercase_sha1(self):
        self.assertIn('hex[] = "0123456789ABCDEF"', self.service)
        self.assertIn("mbedtls_sha1(certificate.data, certificate.length", self.service)


if __name__ == "__main__":
    result = unittest.main(exit=False, verbosity=1).result
    sys.exit(0 if result.wasSuccessful() else 1)
