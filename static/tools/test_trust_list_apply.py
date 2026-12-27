#!/usr/bin/env python3
"""Both remote trust-list paths store certificates and nothing else; a failed refresh requests a restart.

Compiles security_trust_import_service.c with the real mbedTLS parser, plus
the trusted-client count and the refresh function extracted from their
sources, then checks that the OPC UA methods use them. Throwaway certificates
and a throwaway key are generated for each run.
"""
from __future__ import annotations

import datetime as dt
import subprocess
import sys
import tempfile
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_v061_authorization import extract_between, strip_c_comments  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "static/tests/trust_list_apply"
MBEDTLS = ROOT / "libraries/pico-sdk/lib/mbedtls"
MBEDTLS_SOURCES = ("asn1parse", "asn1write", "base64", "bignum", "bignum_core", "constant_time", "ecdsa", "ecp",
                   "ecp_curves", "hash_info", "md", "oid", "pem", "pk", "pk_ecc", "pk_wrap", "pkparse", "platform",
                   "platform_util", "sha256", "x509", "x509_crt")
MBEDTLS_FEATURES = ("ASN1_PARSE_C", "ASN1_WRITE_C", "BASE64_C", "BIGNUM_C", "ECDSA_C", "ECP_C",
                    "ECP_DP_SECP256R1_ENABLED",
                    "MD_C", "OID_C", "PEM_PARSE_C", "PK_C", "PK_PARSE_C", "PLATFORM_C", "SHA256_C", "X509_USE_C",
                    "X509_CRT_PARSE_C")
SECRET = "CONFIDENTIAL-MARKER"


def certificate(name: str) -> tuple[bytes, bytes, bytes]:
    """(DER, PEM, private key PEM) of a throwaway self-signed certificate."""
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
    start = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject).public_key(key.public_key())
            .serial_number(x509.random_serial_number()).not_valid_before(start)
            .not_valid_after(start + dt.timedelta(days=3650)).sign(key, hashes.SHA256()))
    return (cert.public_bytes(serialization.Encoding.DER), cert.public_bytes(serialization.Encoding.PEM),
            key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                              serialization.NoEncryption()))


def pem_block(der: bytes) -> bytes:
    import base64
    return b"-----BEGIN CERTIFICATE-----\n" + base64.encodebytes(der) + b"-----END CERTIFICATE-----\n"


def fixtures() -> str:
    der, pem, key = certificate("client-a")
    der_b, pem_b, _ = certificate("client-b")
    secret = SECRET.encode()
    good = {"GOOD_DER": der, "GOOD_PEM": pem, "GOOD_PEM_NO_NEWLINE": pem.rstrip(), "GOOD_PEM_TWO": pem + pem_b,
            "GOOD_PEM_CRLF": (pem + b"\n \t" + pem_b).replace(b"\n", b"\r\n")}
    bad = {
        "one byte": b"X", "text": b"not a certificate", "lone PEM header": b"-----BEGIN CERTIFICATE-----",
        "certificate then private key": pem + key, "private key then certificate": key + pem,
        "private key between certificates": pem + key + pem_b, "private key only": key,
        "text after PEM": pem + secret, "text before PEM": secret + b"\n" + pem, "text between PEM": pem + secret + pem_b,
        "text on the END line": pem.rstrip() + secret, "NUL then text after PEM": pem + b"\0" + secret,
        "text before PEM with its own NUL": secret + b"\n" + pem + b"\0",
        "text inside a PEM block": pem.replace(b"-----END", secret + b"\n-----END"),
        "second certificate broken": pem + pem_b.replace(b"MII", b"AAA", 1),
        "second certificate cut": pem + pem_b[:-40],
        "DER trailer": der + secret, "two DER certificates": der + der_b, "DER cut": der[:-1],
        "DER then PEM key": der + key, "DER trailer inside a PEM block": pem_block(der + secret),
    }
    assert max(map(len, [*good.values(), *bad.values()])) <= 2048
    lines = [f'#define SECRET_MARKER "{SECRET}"']
    for index, (name, data) in enumerate([*good.items(), *bad.items()]):
        lines.append(f"static const uint8_t bytes_{index}[] = {{{','.join(map(str, data))}}};")
        if name in good:
            lines.append(f'static const fixture_t {name} = {{"{name}", bytes_{index}, sizeof(bytes_{index})}};')
    lines.append("static const fixture_t g_bad[] = {")
    lines += [f'    {{"{name}", bytes_{index}, sizeof(bytes_{index})}},' for index, name in enumerate(bad, len(good))]
    return "\n".join([*lines, "};", ""])


def build_mbedtls(path: Path) -> list[str]:
    (path / "host_mbedtls_config.h").write_text(
        "".join(f"#define MBEDTLS_{name}\n" for name in MBEDTLS_FEATURES), encoding="utf-8")
    objects = path / "mbedtls"
    objects.mkdir()
    sources = [MBEDTLS / "library" / f"{name}.c" for name in MBEDTLS_SOURCES]
    subprocess.run(["gcc", "-std=c11", "-O1", "-w", "-c", f"-I{path}", f"-I{MBEDTLS / 'include'}",
                    '-DMBEDTLS_CONFIG_FILE="host_mbedtls_config.h"',
                    *(str(source) for source in sources if source.is_file())], check=True, cwd=objects)
    return [str(item) for item in sorted(objects.glob("*.o"))]


def main() -> int:
    ota = strip_c_comments((ROOT / "opcua_model/src/model_ota.c").read_text(encoding="utf-8"))
    for signature, call in (("UA_StatusCode model_set_trust_list(", "security_trust_import_service_apply_direct("),
                            ("UA_StatusCode model_apply_imported_trust_list(",
                             "security_trust_import_service_apply_staged(")):
        body = extract_between(ota, signature, "\n}\n")
        if call not in body or "model_refresh_runtime_trust_backends(server)" not in body:
            raise AssertionError(f"{signature} must validate through {call} and refresh the verifiers")
    if "security_service_set_trust_list(" in ota:
        raise AssertionError("an OPC UA method stores a trust list without certificate validation")

    security = (ROOT / "opcua_model/src/model_security.c").read_text(encoding="utf-8")
    refresh = extract_between(security, "UA_StatusCode model_refresh_runtime_trust_backends(",
                              "void model_finalize_identity_generation_after_startup(")
    service = (ROOT / "services/src/security_service.c").read_text(encoding="utf-8")
    count = extract_between(service, "uint32_t security_service_get_trusted_client_count(void)",
                            "bool security_service_get_device_certificate_thumbprint(")
    with tempfile.TemporaryDirectory(prefix="trust-list-apply-") as directory:
        path = Path(directory)
        (path / "refresh.inc").write_text(refresh, encoding="utf-8")
        (path / "count.inc").write_text(count, encoding="utf-8")
        (path / "fixtures.inc").write_text(fixtures(), encoding="utf-8")
        executable = path / "trust_list_apply_test.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                        f"-I{FIXTURE / 'stubs'}", f"-I{path}",
                        f"-I{MBEDTLS / 'include'}", '-DMBEDTLS_CONFIG_FILE="host_mbedtls_config.h"',
                        *(f"-I{ROOT / name / 'include'}" for name in ("services", "ota")),
                        str(ROOT / "services/src/security_trust_import_service.c"),
                        str(FIXTURE / "trust_list_apply_test.c"), *build_mbedtls(path), "-o", str(executable),
                        *(["-lws2_32"] if sys.platform == "win32" else [])], check=True)
        subprocess.run([str(executable)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
