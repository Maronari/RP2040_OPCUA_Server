#!/usr/bin/env python3
"""Host suite for the v0.6.1 persistent security audit journal.

1. Builds drivers/src/audit_journal_backend.c and
   services/src/audit_journal_service.c with ASan/UBSan against the harness in
   static/tests/audit_journal/ (codec, ring, wrap, foreign/torn content, a
   power-cut sweep over every program/erase step, queue overflow, rate bucket
   and reserve, unconfirmed-OTA deferral, failure accounting).
2. Cross-checks static/tools/dump_audit_journal.py against the C decoder on a
   scripted region, and checks the tool's exit codes.
3. Structural gates: every audit call site passes reviewed `details` text
   (design §7), security_service_audit_log() feeds the journal before the
   callback, the producer path never reaches Flash, only the journal service
   uses the backend (nothing else can erase it, D10), and the application
   creates AuditTask and asserts the region.

Exits nonzero on any failure.
"""
from __future__ import annotations

import importlib.util
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCES = (
    ROOT / "drivers" / "src" / "audit_journal_backend.c",
    ROOT / "services" / "src" / "audit_journal_service.c",
    ROOT / "static" / "tests" / "audit_journal" / "audit_journal_test.c",
)
AUDIT_CALL = re.compile(r"\b(security_service_audit_log|model_audit_session_event)\s*\(")
# `details` arguments that are not plain literals, reviewed 2026-12-12 (design §7):
# each is firmware text, a firmware *_to_string() result or snprintf of numbers.
REVIEWED_DETAILS = {
    ("model_access.c", "details"): 3,       # wrapper pass-through; maintenance rejection/state: numbers + state names
    ("model_configuration.c", "details"): 2,  # factory reset / preset outcome literals
    ("model_ota.c", "details"): 2,          # trust import result string; config validation report (field paths, numbers)
    ("model_security.c", "details"): 1,     # identity import result string
    ("security_service.c", "details"): 2,   # login backoff: "locked|invalid-credentials retry_after_ms=%u"
}
STATIC_TEXT = re.compile(r'^(?:[A-Za-z_][A-Za-z0-9_]*_to_string\([^()]*(?:\([^()]*\))?[^()]*\)|"[^"]*")$')


def load_dump_tool():
    spec = importlib.util.spec_from_file_location("dump_audit_journal_under_test",
                                                  ROOT / "static" / "tools" / "dump_audit_journal.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module  # dataclasses resolve annotations through sys.modules
    spec.loader.exec_module(module)
    return module


def strip_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def call_arguments(source: str, start: int) -> list[str]:
    depth, index = 0, start
    for index in range(start, len(source)):
        if source[index] == "(":
            depth += 1
        elif source[index] == ")":
            depth -= 1
            if depth == 0:
                break
    parts, current, depth = [], "", 0
    for char in source[start + 1:index]:
        if char in "([":
            depth += 1
        elif char in ")]":
            depth -= 1
        if char == "," and depth == 0:
            parts.append(" ".join(current.split()))
            current = ""
        else:
            current += char
    parts.append(" ".join(current.split()))
    return parts


def is_static_text(expression: str) -> bool:
    """A literal, a *_to_string() call, NULL, or a ternary of those."""
    if expression == "NULL":
        return True
    ternary = re.match(r"^(.+?)\s*\?\s*(\"[^\"]*\")\s*:\s*(\"[^\"]*\")$", expression)
    if ternary:
        return True
    return bool(STATIC_TEXT.match(expression))


def details_gate() -> list[str]:
    failures = []
    counts: dict[tuple[str, str], int] = {}
    files = sorted((ROOT / "services" / "src").glob("*.c")) + sorted((ROOT / "opcua_model" / "src").glob("*.c"))
    for path in files:
        source = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
        for match in AUDIT_CALL.finditer(source):
            prefix = source[source.rfind("\n", 0, match.start()) + 1:match.start()]
            if re.search(r"\b(void|bool)\s*$", prefix):
                continue  # definition or declaration
            arguments = call_arguments(source, match.end() - 1)
            line = source.count("\n", 0, match.start()) + 1
            if len(arguments) != 5:
                failures.append(f"{path.name}:{line}: audit call with {len(arguments)} arguments")
                continue
            details = arguments[4]
            if is_static_text(details):
                continue
            key = (path.name, details)
            counts[key] = counts.get(key, 0) + 1
    for key, count in sorted(counts.items()):
        if REVIEWED_DETAILS.get(key) != count:
            failures.append(f"unreviewed audit details {key[1]!r} in {key[0]} ({count} sites, reviewed "
                            f"{REVIEWED_DETAILS.get(key, 0)}): check it carries no client secret, then update "
                            "REVIEWED_DETAILS")
    for key in REVIEWED_DETAILS:
        if key not in counts:
            failures.append(f"reviewed audit details {key} no longer present: update REVIEWED_DETAILS")
    return failures


def function_body(source: str, name: str) -> str:
    match = re.search(r"^[A-Za-z_][^;{}]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", source, re.M)
    if match is None:
        return ""
    depth, index = 0, match.end() - 1
    for index in range(match.end() - 1, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                break
    return source[match.end():index]


def structural_gates() -> list[str]:
    failures = details_gate()
    security = strip_comments((ROOT / "services" / "src" / "security_service.c").read_text(encoding="utf-8"))
    body = function_body(security, "security_service_audit_log")
    submit_at, callback_at = body.find("audit_journal_service_submit("), body.find("g_audit_callback(")
    if submit_at < 0 or callback_at < 0 or submit_at > callback_at:
        failures.append("security_service_audit_log must call audit_journal_service_submit before the callback")
    if security.count("AUDIT_JOURNAL_REDACTED_ACTOR") != 1 or 'audit_log("login", username' in security:
        failures.append("failed logins must audit the redacted actor for unknown usernames (D8)")

    service = strip_comments((ROOT / "services" / "src" / "audit_journal_service.c").read_text(encoding="utf-8"))
    producer = function_body(service, "audit_journal_service_submit") + function_body(service, "fill_record")
    for forbidden in ("audit_journal_backend_", "flash_operation_", "pvPortMalloc", "vTaskDelay", "ulTaskNotifyTake"):
        if forbidden in producer:
            failures.append(f"audit_journal_service_submit path uses {forbidden}: it must never block or touch Flash")
    if not producer:
        failures.append("audit_journal_service_submit/fill_record not found")

    users = []
    for directory in ("services/src", "opcua_model/src", "app/basic_profile", "drivers/src"):
        for path in sorted((ROOT / directory).glob("*.c")):
            if path.name in ("audit_journal_service.c", "audit_journal_backend.c"):
                continue
            if "audit_journal_backend_" in strip_comments(path.read_text(encoding="utf-8", errors="replace")):
                users.append(str(path.relative_to(ROOT)))
    if users:
        failures.append(f"only audit_journal_service.c may drive the journal backend (D10): {users}")

    main = (ROOT / "app" / "basic_profile" / "main.c").read_text(encoding="utf-8")
    if 'create_task(audit_journal_service_task, "AuditTask"' not in main:
        failures.append("app/basic_profile/main.c does not create AuditTask")
    sanity = (ROOT / "app" / "basic_profile" / "ota_layout_sanity.c").read_text(encoding="utf-8")
    if "AUDIT_JOURNAL_REGION_SIZE == OTA_LAYOUT_SECURITY_TRUST_SLOT_SIZE_BYTES" not in sanity:
        failures.append("ota_layout_sanity.c does not assert the audit journal region")
    for cmake, needle in (("drivers/CMakeLists.txt", "src/audit_journal_backend.c"),
                          ("services/CMakeLists.txt", "src/audit_journal_service.c")):
        if needle not in (ROOT / cmake).read_text(encoding="utf-8"):
            failures.append(f"{cmake} does not build {needle}")
    return failures


def main() -> int:
    failures = structural_gates()
    tool = load_dump_tool()
    with tempfile.TemporaryDirectory(prefix="audit-journal-") as directory:
        work = pathlib.Path(directory)
        executable = work / "audit_journal_test"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        f"-I{ROOT / 'services' / 'include'}", f"-I{ROOT / 'drivers' / 'include'}",
                        f"-I{ROOT / 'ota' / 'include'}", *map(str, SOURCES), "-o", str(executable)], check=True)
        run = subprocess.run([str(executable), "run"], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        if run.returncode != 0:
            failures.append(f"C harness failed: {run.stderr.strip()}")

        dump = work / "audit.bin"
        produced = subprocess.run([str(executable), "dump", str(dump)], capture_output=True, text=True)
        if produced.returncode != 0:
            failures.append(f"dump scenario failed: {produced.stderr.strip()}")
        else:
            expected = sorted(line for line in produced.stdout.splitlines() if line.startswith("R "))
            decoded = tool.decode_region(dump.read_bytes())
            flags = lambda r: (1 if r.success else 0) | (2 if r.epoch_s is not None else 0) | (4 if r.actor_redacted else 0)
            actual = sorted(f"R {r.sequence} {r.boot_sequence} {flags(r)} {r.dropped_before} "
                            f"{r.event}|{r.actor}|{r.subject}|{r.details}" for r in decoded["records"])
            if actual != expected:
                failures.append(f"decoder disagrees with C: {len(actual)} vs {len(expected)} records")
            if decoded["invalid_pages"] != [17]:
                failures.append(f"decoder invalid pages {decoded['invalid_pages']} != [17]")
            if len(decoded["records"]) < 240 or decoded["dropped_total"] == 0:
                failures.append("dump scenario did not wrap or did not record drops")
            if not any(r.actor_redacted and r.actor == "<unknown-user>" for r in decoded["records"]):
                failures.append("dump scenario lacks a redacted actor")
            for args, code in (([str(dump)], 0), ([str(dump), "--json"], 0), ([str(dump), "--strict"], 3)):
                result = subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "dump_audit_journal.py"),
                                         *args], capture_output=True, text=True)
                if result.returncode != code:
                    failures.append(f"dump_audit_journal.py {args[1:]} exited {result.returncode}, expected {code}")
            short = work / "short.bin"
            short.write_bytes(dump.read_bytes()[:-1])
            if subprocess.run([sys.executable, str(ROOT / "static" / "tools" / "dump_audit_journal.py"), str(short)],
                              capture_output=True).returncode != 2:
                failures.append("dump_audit_journal.py accepted a truncated region")

    for failure in failures:
        print(f"audit journal: FAIL: {failure}", file=sys.stderr)
    if failures:
        return 1
    print("audit journal host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
