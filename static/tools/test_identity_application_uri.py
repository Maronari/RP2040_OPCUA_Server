#!/usr/bin/env python3
"""ApplicationUri follow-up host suite (docs/releases/v0.6.1-application-uri-design.md).

1. Compiles the REAL services/src/security_certificate_validity.c with
   ASan/UBSan and checks security_certificate_check_uri() against generated
   certificates (cryptography) and hand-built DER edge cases, plus fuzzing.
2. Exercises rotate_identity.py: `generate` (U5) round trip, key placement and
   overwrite guards, and the pre-upload URI check of `import` (U6) with a fake
   OPC UA client, so no device and no asyncua are needed.
3. Structural gates for the adapter side (U2/U3): report call site, JSON
   fields, metadata buffer bound.

The service-level behaviour (stored identity, once-per-state audit) runs in
test_security_store_rotation.py.  Exits nonzero on any failure.
"""
from __future__ import annotations

import asyncio
import datetime as dt
import os
import pathlib
import re
import stat
import subprocess
import sys
import tempfile
import types

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "services" / "src" / "security_certificate_validity.c"
HARNESS = ROOT / "static" / "tests" / "certificate_validity" / "certificate_validity_test.c"
sys.path.insert(0, str(ROOT / "static" / "tools"))
import rotate_identity  # noqa: E402

DEVICE_URI = "urn:rp2-opcua:C3F9822180D224D1"
UTC = dt.timezone.utc


def certificate(names=None, *, critical=False) -> bytes:
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "uri-case")])
    now = dt.datetime(2026, 1, 1, tzinfo=UTC)
    builder = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
               .public_key(key.public_key()).serial_number(x509.random_serial_number())
               .not_valid_before(now).not_valid_after(now + dt.timedelta(days=30))
               .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True))
    if names is not None:
        builder = builder.add_extension(x509.SubjectAlternativeName(names), critical=critical)
    return builder.sign(key, hashes.SHA256()).public_bytes(serialization.Encoding.DER)


def tlv(tag: int, body: bytes) -> bytes:
    length = len(body)
    if length < 0x80:
        return bytes([tag, length]) + body
    octets = (length.bit_length() + 7) // 8
    return bytes([tag, 0x80 | octets]) + length.to_bytes(octets, "big") + body


SAN_OID = tlv(0x06, b"\x55\x1d\x11")
OTHER_OID = tlv(0x06, b"\x55\x1d\x13")


def san_extension(*uris: bytes, extra: bytes = b"", critical: bool = False, value_extra: bytes = b"") -> bytes:
    names = b"".join(tlv(0x86, uri) for uri in uris) + extra
    body = SAN_OID + (tlv(0x01, b"\xff") if critical else b"")
    return tlv(0x30, body + tlv(0x04, tlv(0x30, names) + value_extra))


def synthetic(extensions: list[bytes] | None, *, list_extra: bytes = b"", unique_ids: bytes = b"") -> bytes:
    validity = tlv(0x17, b"200101000000Z") + tlv(0x17, b"300101000000Z")
    tbs = (tlv(0xA0, tlv(0x02, b"\x02")) + tlv(0x02, b"\x01") + tlv(0x30, b"") + tlv(0x30, b"") +
           tlv(0x30, validity) + tlv(0x30, b"") + tlv(0x30, b"") + unique_ids)
    if extensions is not None:
        tbs += tlv(0xA3, tlv(0x30, b"".join(extensions)) + list_extra)
    return tlv(0x30, tlv(0x30, tbs) + tlv(0x30, b"") + tlv(0x03, b"\x00"))


def tlv_span(blob: bytes, offset: int) -> tuple[int, int]:
    """(body start, end) of the DER TLV at offset."""
    first = blob[offset + 1]
    if first < 0x80:
        return offset + 2, offset + 2 + first
    count = first & 0x7F
    length = int.from_bytes(blob[offset + 2:offset + 2 + count], "big")
    return offset + 2 + count, offset + 2 + count + length


def without_signature(certificate: bytes) -> bytes:
    """The certificate SEQUENCE reduced to its tbsCertificate."""
    body, _ = tlv_span(certificate, 0)
    _, tbs_end = tlv_span(certificate, body)
    return tlv(0x30, certificate[body:tbs_end])


def with_field_after_signature(certificate: bytes) -> bytes:
    body, end = tlv_span(certificate, 0)
    return tlv(0x30, certificate[body:end] + tlv(0x05, b""))


def c_cases(failures: list[str]) -> int:
    with tempfile.TemporaryDirectory(prefix="v061-identity-uri-") as directory:
        work = pathlib.Path(directory)
        binary = work / "certificate_uri_test"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        f"-I{ROOT / 'services' / 'include'}", str(SOURCE), str(HARNESS), "-o", str(binary)],
                       check=True)
        counter = 0

        def run(mode: str, blob: bytes, *extra: str) -> str:
            nonlocal counter
            counter += 1
            path = work / f"c{counter}.der"
            path.write_bytes(blob)
            done = subprocess.run([str(binary), mode, str(path), *extra], capture_output=True, text=True)
            if done.returncode != 0:
                raise AssertionError(f"harness {mode} failed: {done.stdout}{done.stderr}")
            return done.stdout.strip()

        quoted = 'urn:a"b'
        long_uri = "urn:rp2-opcua:" + "X" * 140
        generated = rotate_identity.generate_identity(DEVICE_URI, dns_names=["rp2"], ip_addresses=["192.0.2.7"])[0]
        cases = [
            ("generated identity", generated, DEVICE_URI, f"match [{DEVICE_URI}]"),
            ("generated identity, other URI", generated, "urn:rp2-opcua:OTHER", f"mismatch [{DEVICE_URI}]"),
            ("open62541 default", certificate([x509.DNSName("localhost"),
                                               x509.UniformResourceIdentifier("urn:open62541.server.application")]),
             DEVICE_URI, "mismatch [urn:open62541.server.application]"),
            ("no SAN (bootstrap-like)", certificate(None), DEVICE_URI, "absent []"),
            ("DNS-only SAN", certificate([x509.DNSName("rp2")]), DEVICE_URI, "absent []"),
            ("second URI matches", certificate([x509.UniformResourceIdentifier("urn:first"),
                                                x509.UniformResourceIdentifier(DEVICE_URI)]),
             DEVICE_URI, "match [urn:first]"),
            ("critical SAN", certificate([x509.UniformResourceIdentifier(DEVICE_URI)], critical=True),
             DEVICE_URI, f"match [{DEVICE_URI}]"),
            ("prefix is not a match", certificate([x509.UniformResourceIdentifier(DEVICE_URI + "0")]),
             DEVICE_URI, f"mismatch [{DEVICE_URI}0]"),
            ("expected longer than SAN", certificate([x509.UniformResourceIdentifier(DEVICE_URI[:-1])]),
             DEVICE_URI, f"mismatch [{DEVICE_URI[:-1]}]"),
            ("quote is not displayed", certificate([x509.UniformResourceIdentifier(quoted)]), quoted, "match []"),
            ("oversize URI not displayed", certificate([x509.UniformResourceIdentifier(long_uri)]),
             long_uri, "match []"),
            ("synthetic v3 without extensions", synthetic(None), DEVICE_URI, "absent []"),
            ("synthetic SAN", synthetic([san_extension(DEVICE_URI.encode())]), DEVICE_URI, f"match [{DEVICE_URI}]"),
            ("synthetic unique IDs before extensions",
             synthetic([san_extension(DEVICE_URI.encode())], unique_ids=tlv(0x81, b"\x00\x01") + tlv(0x82, b"\x00\x02")),
             DEVICE_URI, f"match [{DEVICE_URI}]"),
            ("synthetic other extension first", synthetic([tlv(0x30, OTHER_OID + tlv(0x04, tlv(0x30, b""))),
                                                           san_extension(b"urn:x")]), "urn:x", "match [urn:x]"),
            ("control byte not displayed", synthetic([san_extension(b"urn:\x01x")]), "urn:\x01x", "match []"),
        ]
        for label, blob, expected, want in cases:
            got = run("uri", blob, expected)
            if got != want:
                failures.append(f"URI case '{label}': got '{got}', want '{want}'")
        malformed = {
            "duplicate SAN extension": synthetic([san_extension(b"urn:a"), san_extension(DEVICE_URI.encode())]),
            "bytes after GeneralNames": synthetic([san_extension(DEVICE_URI.encode(), value_extra=b"\x05\x00")]),
            "bytes after extension list": synthetic([san_extension(DEVICE_URI.encode())], list_extra=b"\x05\x00"),
            "extension without OCTET STRING": synthetic([tlv(0x30, SAN_OID + tlv(0x30, b""))]),
            "truncated GeneralName": synthetic([tlv(0x30, SAN_OID + tlv(0x04, tlv(0x30, b"\x86\x05urn")))]),
            "not a certificate": tlv(0x04, b"abc"),
            # F07 (review 2026-12-13): the stored identity is exactly one certificate.
            "byte after the certificate": generated + b"\x00",
            "second certificate after it": generated + generated,
            "no signature fields": without_signature(generated),
            "field after the signature": with_field_after_signature(generated),
        }
        for label, blob in malformed.items():
            got = run("uri", blob, DEVICE_URI)
            if got != "malformed []":
                failures.append(f"malformed case '{label}' gave '{got}'")
        print(run("fuzz", generated))
        print(run("fuzz", synthetic([san_extension(b"urn:a", DEVICE_URI.encode(), extra=tlv(0x82, b"rp2"))])))
        return len(cases) + len(malformed)


class FakeNode:
    def __init__(self, node_id):
        self.node_id = node_id


class FakeClient:
    def get_node(self, node_id):
        return FakeNode(node_id)

    async def disconnect(self):
        return None


def tool_cases(failures: list[str]) -> None:
    now = dt.datetime(2026, 12, 13, tzinfo=UTC)
    cert_der, key_der = rotate_identity.generate_identity(
        DEVICE_URI, dns_names=["rp2.local"], ip_addresses=["192.0.2.7"], days=30, now=now)
    cert = x509.load_der_x509_certificate(cert_der)
    key = serialization.load_der_private_key(key_der, password=None)
    if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != 2048:
        failures.append("generate: key must be RSA-2048")
    if cert.public_key().public_numbers() != key.public_key().public_numbers():
        failures.append("generate: certificate does not hold the generated key")
    cert.verify_directly_issued_by(cert)
    san = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
    if san.get_values_for_type(x509.UniformResourceIdentifier) != [DEVICE_URI]:
        failures.append("generate: URI SAN must be exactly the device ApplicationUri")
    if san.get_values_for_type(x509.DNSName) != ["rp2.local"] or \
            [str(a) for a in san.get_values_for_type(x509.IPAddress)] != ["192.0.2.7"]:
        failures.append("generate: DNS/IP SAN entries lost")
    usage = cert.extensions.get_extension_for_class(x509.KeyUsage)
    if not (usage.critical and usage.value.digital_signature and usage.value.content_commitment and
            usage.value.key_encipherment and usage.value.data_encipherment and usage.value.key_cert_sign):
        failures.append("generate: OPC UA key usages missing")
    eku = list(cert.extensions.get_extension_for_class(x509.ExtendedKeyUsage).value)
    if eku != [ExtendedKeyUsageOID.SERVER_AUTH, ExtendedKeyUsageOID.CLIENT_AUTH]:
        failures.append("generate: EKU must be serverAuth+clientAuth")
    if cert.extensions.get_extension_for_class(x509.BasicConstraints).value.ca:
        failures.append("generate: must not be a CA certificate")
    if cert.signature_hash_algorithm.name != "sha256":
        failures.append("generate: signature must be SHA-256")
    if cert.not_valid_before_utc != now - dt.timedelta(hours=1) or \
            cert.not_valid_after_utc != now + dt.timedelta(days=30):
        failures.append("generate: validity period wrong")

    for bad_uri in ("", "x" * 64, "urn:with space", "no-colon", "urn:é"):
        try:
            rotate_identity.generate_identity(bad_uri)
            failures.append(f"generate accepted invalid URI {bad_uri!r}")
        except ValueError:
            pass
    rotate_identity.generate_identity("urn:" + "x" * 59)  # exactly 63 characters
    for days in (0, -1, rotate_identity.MAX_GENERATED_VALIDITY_DAYS + 1):
        try:
            rotate_identity.generate_identity(DEVICE_URI, days=days)
            failures.append(f"generate accepted --days {days}")
        except ValueError:
            pass

    ok, _ = rotate_identity.check_certificate_application_uri(cert_der, DEVICE_URI)
    pem = cert.public_bytes(serialization.Encoding.PEM)
    ok_pem, _ = rotate_identity.check_certificate_application_uri(pem, DEVICE_URI)
    bad, detail = rotate_identity.check_certificate_application_uri(cert_der, "urn:rp2-opcua:OTHER")
    none, none_detail = rotate_identity.check_certificate_application_uri(certificate(None), DEVICE_URI)
    junk, _ = rotate_identity.check_certificate_application_uri(b"not a certificate", DEVICE_URI)
    if not ok or not ok_pem or bad or none or junk or DEVICE_URI not in detail or "no URI SAN" not in none_detail:
        failures.append("import pre-check: match/mismatch/absent/unparsable classification wrong")

    with tempfile.TemporaryDirectory(prefix="v061-identity-out-") as directory:
        out = pathlib.Path(directory)
        for label, cert_path, key_path in (
            # An existing repository directory, so only the repository rule can refuse.
            ("key inside repository", out / "c.der", ROOT / "static" / "tools" / "never-generated.key.der"),
            ("same path", out / "same.der", out / "same.der"),
            ("missing directory", out / "c.der", out / "missing" / "k.der"),
        ):
            try:
                rotate_identity.validate_generate_outputs(cert_path, key_path)
                failures.append(f"output guard accepted {label}")
            except ValueError:
                pass
        (out / "exists.der").write_bytes(b"keep")
        try:
            rotate_identity.validate_generate_outputs(out / "c.der", out / "exists.der")
            failures.append("output guard would overwrite an existing key")
        except ValueError:
            pass
        try:
            rotate_identity.write_private_key_file(out / "exists.der", b"new")
            failures.append("key writer replaced an existing file (needs O_EXCL)")
        except FileExistsError:
            pass
        if (out / "exists.der").read_bytes() != b"keep":
            failures.append("existing file was modified")

        # Offline CLI round trip; the key lands outside the repository, 0600.
        cert_path, key_path = out / "device.crt.der", out / "device.key.der"
        done = subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "rotate_identity.py"), "generate",
                               str(cert_path), str(key_path), "--application-uri", DEVICE_URI, "--dns", "rp2"],
                              capture_output=True, text=True,
                              # A permissive umask, so only the explicit 0600 can keep the key private.
                              preexec_fn=(lambda: os.umask(0o022)) if os.name == "posix" else None)
        if done.returncode != 0:
            failures.append(f"generate CLI failed: {done.stdout}{done.stderr}")
        else:
            if not rotate_identity.check_certificate_application_uri(cert_path.read_bytes(), DEVICE_URI)[0]:
                failures.append("generate CLI certificate does not carry the URI")
            if os.name == "posix" and stat.S_IMODE(key_path.stat().st_mode) != 0o600:
                failures.append("generate CLI key is not owner-only (0600)")
            if key_der[:8] in done.stdout.encode() or "BEGIN" in done.stdout:
                failures.append("generate CLI printed key material")
        again = subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "rotate_identity.py"), "generate",
                                str(cert_path), str(key_path), "--application-uri", DEVICE_URI],
                               capture_output=True, text=True)
        if again.returncode == 0:
            failures.append("generate CLI overwrote existing outputs")
        both = subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "rotate_identity.py"), "generate",
                               str(out / "x.der"), str(out / "y.der"), "--application-uri", DEVICE_URI,
                               "--server-url", "opc.tcp://192.0.2.1:4840"], capture_output=True, text=True)
        if both.returncode == 0 or (out / "y.der").exists():
            failures.append("generate CLI must refuse --application-uri together with --server-url")

        # Review F08/N01: on Windows the DACL is replaced and verified before
        # any key byte exists; a failed or unverified restriction leaves no file.
        seen = []

        def acl_ok(command, **kwargs):
            target = pathlib.Path(kwargs["env"]["RP2_OWNER_ONLY_PATH"])
            seen.append((command[0], command[-1] == rotate_identity.WINDOWS_OWNER_ONLY_SCRIPT, target,
                         target.stat().st_size))
            return types.SimpleNamespace(returncode=0, stdout="OWNER-ONLY S-1-5-21-1-2-3-1001\n", stderr="")

        def acl_exit_nonzero(command, **kwargs):
            return types.SimpleNamespace(returncode=1, stdout="", stderr="DACL is not owner-only: 3 entries")

        def acl_unverified(command, **kwargs):
            # Exit 0 without the verification line: an ignored error must not pass.
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")

        def acl_other_output(command, **kwargs):
            return types.SimpleNamespace(returncode=0, stdout="Set-Acl done\n", stderr="")

        win_key = out / "win.key.der"
        rotate_identity.write_private_key_file(win_key, b"key-bytes", os_name="nt", runner=acl_ok)
        if seen != [("powershell.exe", True, win_key, 0)] or win_key.read_bytes() != b"key-bytes":
            failures.append(f"Windows key DACL must be restricted before writing: {seen}")
        for label, runner in (("nonzero exit", acl_exit_nonzero), ("no verification line", acl_unverified),
                              ("other output", acl_other_output)):
            failed_key = out / "failed.key.der"
            try:
                rotate_identity.write_private_key_file(failed_key, b"key-bytes", os_name="nt", runner=runner)
                failures.append(f"Windows DACL {label} must stop key generation")
            except OSError:
                pass
            if failed_key.exists():
                failures.append(f"a key file was left behind after Windows DACL {label}")
                failed_key.unlink()
        script = rotate_identity.WINDOWS_OWNER_ONLY_SCRIPT
        for marker in ("SetAccessRuleProtection($true, $false)", "RemoveAccessRuleSpecific", "SetOwner($sid)",
                       "$rules.Count -ne 1", "AreAccessRulesProtected", "SecurityIdentifier]).Value -ne $sid.Value",
                       "$ErrorActionPreference = 'Stop'"):
            if marker not in script:
                failures.append(f"Windows owner-only script lost: {marker}")

        # U6 import pre-check with a fake client: a mismatched certificate stops
        # before BeginIdentityRotation; --allow-uri-mismatch reaches the device.
        mismatched = certificate([x509.UniformResourceIdentifier("urn:open62541.server.application")])
        (out / "bad.crt.der").write_bytes(mismatched)
        (out / "any.key.der").write_bytes(b"key-bytes")
        calls: list[str] = []

        async def fake_connect(args, server_cert_override=None):
            return FakeClient()

        async def fake_state(node):
            calls.append("GetCertificateState")
            return {"maxChunkBytes": 4096, "metadata": {"applicationUri": DEVICE_URI}}

        async def fake_bool(node, method_id, *args):
            calls.append(method_id.rsplit(".", 1)[-1])
            return False

        rotate_identity.ua = types.SimpleNamespace(
            NodeId=types.SimpleNamespace(from_string=lambda text: text),
            Variant=lambda *a: a, VariantType=types.SimpleNamespace(UInt32=7, ByteString=15))
        rotate_identity.connect_client = fake_connect
        rotate_identity.get_certificate_state = fake_state
        rotate_identity.call_bool_method = fake_bool

        def import_args(cert_file, **overrides):
            values = dict(certificate_path=str(cert_file), private_key_path=str(out / "any.key.der"),
                          chunk_size=4096, schema_version=1, skip_pre_status=False, skip_post_status=False,
                          validate_only=False, keep_staged=False, reboot_after_apply=False,
                          wait_confirmation=None, write_package=None, allow_uri_mismatch=False)
            values.update(overrides)
            return types.SimpleNamespace(**values)

        for skip_pre in (False, True):
            calls.clear()
            try:
                asyncio.run(rotate_identity.run_import(import_args(out / "bad.crt.der", skip_pre_status=skip_pre)))
                failures.append("import accepted a mismatched certificate")
            except ValueError as exc:
                if "generate" not in str(exc):
                    failures.append(f"import refusal does not point to generate: {exc}")
            if "BeginIdentityRotation" in calls or "GetCertificateState" not in calls:
                failures.append(f"import pre-check must read the URI and stop before Begin (skip_pre={skip_pre}): {calls}")
        calls.clear()
        try:
            asyncio.run(rotate_identity.run_import(import_args(out / "bad.crt.der", allow_uri_mismatch=True)))
        except RuntimeError as exc:
            if "BeginIdentityRotation" not in str(exc):
                failures.append(f"override path failed unexpectedly: {exc}")
        if "BeginIdentityRotation" not in calls:
            failures.append("--allow-uri-mismatch must leave the decision to the device")
        calls.clear()
        try:
            asyncio.run(rotate_identity.run_import(import_args(cert_path)))
        except RuntimeError:
            pass
        if "BeginIdentityRotation" not in calls:
            failures.append("a matching certificate must proceed to BeginIdentityRotation")


def structural_gates(failures: list[str]) -> None:
    def strip(text: str) -> str:
        return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)

    lifecycle = strip((ROOT / "opcua_model" / "src" / "model_core_lifecycle.c").read_text(encoding="utf-8"))
    secure_at = lifecycle.find('log_opcua_heap("Secure policies and access control configured");')
    report_at = lifecycle.find("model_report_identity_application_uri(config);", secure_at)
    else_at = lifecycle.find("#else", secure_at)
    if secure_at < 0 or report_at < 0 or report_at > else_at:
        failures.append("U2: report must run right after the secure configuration succeeded")
    if lifecycle.count("security_service_report_identity_uri(") != 1:
        failures.append("U2: exactly one report call site expected in the server task")
    model_sources = "\n".join(strip(p.read_text(encoding="utf-8"))
                              for p in (ROOT / "opcua_model" / "src").glob("*.c"))
    if re.search(r"identity-uri-mismatch", model_sources):
        failures.append("U2: audit text belongs to the security service, not the adapter")

    security = (ROOT / "opcua_model" / "src" / "model_security.c").read_text(encoding="utf-8")
    fmt = re.search(r'"\{\\"haveDeviceIdentity\\"(?:[^"\\]|\\.)*"', security)
    if fmt is None or r'\"certificateApplicationUri\":\"%s\",\"applicationUriMatches\":%s,' not in fmt.group(0):
        failures.append("U3: metadata JSON must carry certificateApplicationUri and applicationUriMatches")
    else:
        # Worst case: every %lu at 10 digits; %s at its bound (config URI 63,
        # certificate URI 127, thumbprint 40, longest state tokens).
        text = fmt.group(0)[1:-1].replace('\\"', '"')
        string_bounds = iter([5, 63, 127, 5, 40, 5, 5, 19, 25, 5])
        worst = re.sub(r"%s", lambda m: "x" * next(string_bounds), text)
        worst = len(re.sub(r"%lu", "4294967295", worst)) + 1
        buffer = re.search(r"char metadata\[(\d+)\]", security)
        export = re.search(r"char payload\[(\d+)\] = \{0\};\s*\(void\)server;(?:(?!model_write_certificate_metadata_json).)*"
                           r"model_write_certificate_metadata_json\(payload", security, flags=re.S)
        if buffer is None or int(buffer.group(1)) < worst:
            failures.append(f"U3: GetCertificateState metadata buffer smaller than worst case {worst}")
        if export is None or int(export.group(1)) < worst:
            failures.append(f"U3: ExportCertificateMetadata buffer smaller than worst case {worst}")
    header = (ROOT / "services" / "include" / "services" / "security_service.h").read_text(encoding="utf-8")
    if "#define SECURITY_SERVICE_CERT_URI_MAX_LEN 128u" not in header:
        failures.append("U3: certificate URI display bound changed; recompute the JSON worst case")
    config = (ROOT / "services" / "include" / "services" / "config_service.h").read_text(encoding="utf-8")
    if "#define CONFIG_SERVICE_URI_MAX_LEN 64" not in config or rotate_identity.MAX_APPLICATION_URI_LENGTH != 63:
        failures.append("U5: tool URI bound must follow CONFIG_SERVICE_URI_MAX_LEN")
    cmake = (ROOT / "services" / "CMakeLists.txt").read_text(encoding="utf-8")
    unconditional = cmake[:cmake.find("if(")] if "if(" in cmake else cmake
    if "src/security_certificate_validity.c" not in unconditional:
        failures.append("security_certificate_validity.c must be built unconditionally (security_service uses it)")


def main() -> int:
    failures: list[str] = []
    count = c_cases(failures)
    tool_cases(failures)
    structural_gates(failures)
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print(f"identity ApplicationUri host suite: PASS ({count} DER URI cases, tool and structural gates)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
