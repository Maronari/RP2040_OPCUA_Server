#!/usr/bin/env python3
"""v0.6.1 P5/P6 structural gates for build-time provisioning.

P5: app/basic_profile/main.c seeds build identity/trust assets into an empty
store only; it must never overwrite a stored identity or trust list (the
service-level behaviour is exercised by test_security_store_rotation.py).
P6: a build with OTA_RELEASE_POLICY must refuse an embedded device private
key at configure time.  CMake is not executed here; the gate checks that the
FATAL_ERROR guard exists and precedes the key embedding, and self-tests each
gate against a mutated copy so a gate that cannot fail is itself a failure.
"""

from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
MAIN = ROOT / "app" / "basic_profile" / "main.c"
APP_CMAKE = ROOT / "app" / "basic_profile" / "CMakeLists.txt"
OVERWRITERS = ("security_service_provision_device_identity(", "security_service_set_device_identity(",
               "security_service_set_trust_list(")


def strip_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def function_body(source: str, name: str) -> str:
    match = re.search(r"\b" + re.escape(name) + r"\s*\(void\)\s*\{", source)
    if match is None:
        return ""
    depth = 0
    for index in range(match.end() - 1, len(source)):
        depth += {"{": 1, "}": -1}.get(source[index], 0)
        if depth == 0:
            return source[match.end():index]
    return ""


def main_gates(main: str) -> list[str]:
    failures = []
    source = strip_comments(main)
    identity = function_body(source, "provision_device_identity_if_configured")
    trust = function_body(source, "provision_trust_list_if_configured")
    if not identity or not trust:
        return ["build provisioning functions not found in main.c"]
    for name, body in (("identity", identity), ("trust list", trust)):
        for call in OVERWRITERS:
            if call in body:
                failures.append(f"{name} build provisioning must not overwrite the store ({call.rstrip('(')})")
    guard = identity.find("if (security_service_has_device_identity())")
    seed = identity.find("security_service_seed_device_identity_if_missing(")
    if guard < 0 or seed < guard or "return true;" not in identity[guard:seed]:
        failures.append("identity provisioning must keep a stored identity and seed only an empty store (P5)")
    guard = trust.find("if (security_service_get_trust_list(&current_trust_list))")
    seed = trust.find("security_service_seed_trust_list_if_empty(")
    if guard < 0 or seed < guard or "return true;" not in trust[guard:seed]:
        failures.append("trust-list provisioning must keep a stored trust list and seed only an empty one (P5)")
    return failures


def cmake_gates(cmake: str) -> list[str]:
    text = re.sub(r"#[^\n]*", "", cmake)
    guard = re.search(r"if\s*\(\s*OTA_RELEASE_POLICY\s+AND\s+DEVICE_IDENTITY_PRIVATE_KEY_FILE\s*\)\s*"
                      r"message\s*\(\s*FATAL_ERROR", text)
    embed = text.find('file_to_c_array("${DEVICE_IDENTITY_PRIVATE_KEY_FILE}"')
    if guard is None or embed < 0 or guard.start() > embed:
        return ["release OTA builds must refuse an embedded device private key before it is embedded (P6)"]
    return []


def self_test(main: str, cmake: str) -> list[str]:
    failures = []
    mutants = {
        "identity overwrite": main_gates(main.replace(
            "security_service_seed_device_identity_if_missing(g_provisioned_device_certificate",
            "security_service_provision_device_identity(g_provisioned_device_certificate", 1)),
        "identity guard removed": main_gates(main.replace(
            "if (security_service_has_device_identity())", "if (false)", 1)),
        "trust overwrite": main_gates(main.replace(
            "security_service_seed_trust_list_if_empty(", "security_service_set_trust_list(", 1)),
        "cmake guard removed": cmake_gates(cmake.replace("OTA_RELEASE_POLICY AND DEVICE_IDENTITY_PRIVATE_KEY_FILE",
                                                         "FALSE", 1)),
    }
    for label, result in mutants.items():
        if not result:
            failures.append(f"gate self-test: the {label!r} mutant was not detected")
    return failures


def main() -> int:
    main_source = MAIN.read_text(encoding="utf-8")
    cmake = APP_CMAKE.read_text(encoding="utf-8")
    failures = main_gates(main_source) + cmake_gates(cmake) + self_test(main_source, cmake)
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print("build provisioning policy gates (P5/P6): PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
