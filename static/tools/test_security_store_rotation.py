#!/usr/bin/env python3
"""Compile and run the v0.6.1 atomic identity/trust rotation host suite.

Links the REAL services/security_service.c, security_store_format.c,
security_state_service.c, login_backoff.c and drivers/config_transaction_backend.c
against simulated Flash with power-cut injection (static/tests/security_store_rotation).
Exits nonzero on any compile or test failure.
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile


MAX_FRAME_BYTES = 1024
STACK_BOUNDED_SOURCES = (
    "services/src/security_service.c",
    "services/src/security_store_format.c",
    "services/src/security_state_service.c",
    "drivers/src/config_transaction_backend.c",
)


FIXTURE_DEVICE_URI = "urn:rp2-opcua:C3F9822180D224D1"
FIXTURE_LONG_URI = "urn:rp2-opcua:" + "L" * 150


def identity_uri_fixture() -> str:
    """Real DER certificates for the ApplicationUri follow-up C test."""
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import datetime
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID
    import rotate_identity

    def custom(names):
        key = ec.generate_private_key(ec.SECP256R1())
        subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "uri-fixture")])
        now = datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc)
        builder = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
                   .public_key(key.public_key()).serial_number(x509.random_serial_number())
                   .not_valid_before(now).not_valid_after(now + datetime.timedelta(days=30)))
        if names:
            builder = builder.add_extension(x509.SubjectAlternativeName(names), critical=False)
        return builder.sign(key, hashes.SHA256()).public_bytes(serialization.Encoding.DER)

    blobs = {
        "g_fixture_cert_match": rotate_identity.generate_identity(FIXTURE_DEVICE_URI, dns_names=["rp2"])[0],
        "g_fixture_cert_open62541": custom([x509.DNSName("localhost"),
                                            x509.UniformResourceIdentifier("urn:open62541.server.application")]),
        "g_fixture_cert_no_san": custom([]),
        "g_fixture_cert_long_uri": custom([x509.UniformResourceIdentifier(FIXTURE_LONG_URI)]),
    }
    lines = [f'#define FIXTURE_DEVICE_URI "{FIXTURE_DEVICE_URI}"',
             f'#define FIXTURE_LONG_URI "{FIXTURE_LONG_URI}"']
    for name, blob in blobs.items():
        lines.append(f"static const uint8_t {name}[] = {{{', '.join(str(b) for b in blob)}}};")
    return "\n".join(lines) + "\n"


def strip_c_comments(text: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def ordered(block: str, tokens: tuple[str, ...]) -> bool:
    position = 0
    for token in tokens:
        position = block.find(token, position)
        if position < 0:
            return False
        position += len(token)
    return True


def lifecycle_recovery_errors(lifecycle: str, model_sources: dict[str, str]) -> list[str]:
    """Structural gate for the adapter side of the one-shot identity recovery.

    model_core_task() is the FreeRTOS/open62541 server task and cannot run on
    the host; the service behaviour (revert once, then confirmed) is executed by
    the C suite. This checks that both failure sites in the task call it as
    designed (rotation design section 3.3) and that confirmation happens only
    after a successful UA_Server_run_startup().
    """
    errors = []
    code = strip_c_comments(lifecycle)
    revert = "security_service_revert_unconfirmed_identity()"

    configure_at = code.find("status = model_configure_secure_server(config);")
    configure_end = code.find('log_opcua_heap("Secure policies and access control configured");', configure_at)
    if configure_at < 0 or configure_end < 0:
        errors.append("secure configuration failure site not found")
    else:
        block = code[configure_at:configure_end]
        if not ordered(block, ("UA_ServerConfig_clear(config);", revert, "continue;", "vTaskDelete(NULL);")):
            errors.append("configure failure: expected clear config -> revert -> continue -> fail-stop")
        if "is_restart = true" in block:
            errors.append("configure failure: boot-only steps have not run yet; must not mark a restart")

    startup_at = code.find("status = UA_Server_run_startup(server);")
    startup_end = code.find("else", startup_at)
    if startup_at < 0 or startup_end < 0:
        errors.append("server startup failure site not found")
    else:
        block = code[startup_at:startup_end]
        if not ordered(block, ("model_context_delete_server(server);", "server = NULL;", revert,
                               "is_restart = true;", "continue;", "vTaskDelete(NULL);")):
            errors.append("startup failure: expected delete server -> revert -> restart -> continue -> fail-stop")
        finalize_at = code.find("model_finalize_identity_generation_after_startup();", startup_at)
        if finalize_at < startup_end:
            errors.append("identity confirmation must follow a successful UA_Server_run_startup()")

    if code.count(revert) != 2:
        errors.append(f"expected exactly 2 revert sites in model_core_lifecycle.c, found {code.count(revert)}")
    for name, text in model_sources.items():
        stripped = strip_c_comments(text)
        if name != "model_core_lifecycle.c" and revert in stripped:
            errors.append(f"{name}: identity revert outside the server lifecycle")
        confirms = stripped.count("security_service_confirm_device_identity()")
        if name == "model_security.c":
            if confirms != 1:
                errors.append(f"model_security.c: expected one confirmation call, found {confirms}")
        elif confirms:
            errors.append(f"{name}: identity confirmation outside model_finalize_identity_generation_after_startup")
    return errors


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    model_dir = root / "opcua_model" / "src"
    model_sources = {path.name: path.read_text(encoding="utf-8") for path in model_dir.glob("*.c")}
    errors = lifecycle_recovery_errors(model_sources["model_core_lifecycle.c"], model_sources)
    if errors:
        for error in errors:
            print(f"security store rotation: FAIL: {error}", file=sys.stderr)
        return 1
    test_dir = root / "static" / "tests" / "security_store_rotation"
    sources = [
        root / "services" / "src" / "security_service.c",
        root / "services" / "src" / "security_store_format.c",
        root / "services" / "src" / "security_state_service.c",
        root / "services" / "src" / "login_backoff.c",
        root / "services" / "src" / "security_certificate_validity.c",
        root / "drivers" / "src" / "config_transaction_backend.c",
        test_dir / "security_store_rotation_test.c",
    ]
    with tempfile.TemporaryDirectory(prefix="security-store-rotation-") as directory:
        executable = pathlib.Path(directory) / "security_store_rotation_test.exe"
        lifecycle = model_sources["model_core_lifecycle.c"]
        start = lifecycle.index("UA_StatusCode model_seed_bootstrap_identity_if_needed(")
        end = lifecycle.index("\n}", start) + 2
        (pathlib.Path(directory) / "bootstrap_adapter.inc").write_text(lifecycle[start:end], encoding="utf-8")
        (pathlib.Path(directory) / "identity_uri_fixture.inc").write_text(identity_uri_fixture(), encoding="utf-8")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
            f"-I{directory}", f"-I{test_dir / 'stubs'}", f"-I{root / 'services' / 'include'}",
            f"-I{root / 'drivers' / 'include'}",
            *[str(source) for source in sources], "-o", str(executable),
        ], check=True)
        # InitTask runs security_service_init() on a 6 KiB stack: no frame in
        # the store path may hold a record copy (v1 is 8.9 KiB, v2 15 KiB).
        stack_dir = pathlib.Path(directory) / "stack"
        stack_dir.mkdir()
        for source in STACK_BOUNDED_SOURCES:
            subprocess.run([
                "gcc", "-std=c11", "-O1", "-fstack-usage", "-c",
                f"-I{test_dir / 'stubs'}", f"-I{root / 'services' / 'include'}",
                f"-I{root / 'drivers' / 'include'}",
                str(root / source), "-o", str(stack_dir / (pathlib.Path(source).stem + ".o")),
            ], check=True, cwd=stack_dir)
        worst = []
        for usage in stack_dir.glob("*.su"):
            for line in usage.read_text(encoding="utf-8").splitlines():
                fields = line.rsplit("\t", 2)
                if len(fields) == 3 and int(fields[1]) > MAX_FRAME_BYTES:
                    worst.append(line)
        if worst:
            print(f"security store rotation: FAIL: stack frame above {MAX_FRAME_BYTES} B:", file=sys.stderr)
            for line in worst:
                print(f"  {line}", file=sys.stderr)
            return 1

        result = subprocess.run([str(executable)], check=False)
        if result.returncode != 0:
            print("security store rotation host suite: FAIL", file=sys.stderr)
            return 1
    print("security store rotation host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
