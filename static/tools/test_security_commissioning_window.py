#!/usr/bin/env python3
"""Execute the v0.6.1 commissioning window from the production service source."""

from __future__ import annotations

import pathlib
import re
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "services/src/security_service.c"
HEADER = ROOT / "services/include/services/security_service.h"
FIXTURE = ROOT / "static/tests/security_commissioning_window/security_commissioning_window_test.c"


def between(source: str, begin: str, end: str) -> str:
    start = source.find(begin)
    finish = source.find(end, start)
    if start < 0 or finish < 0:
        raise AssertionError(f"missing production commissioning block: {begin!r} .. {end!r}")
    return source[start:finish]


def verify_contract(source: str, header: str) -> None:
    required = (
        "SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS 900u",
        "g_commissioning_window_open = false;",
        "g_commissioning_deadline_us = 0u;",
        "bool security_service_expire_commissioning_window(void)",
        "time_us_64()",
        "if (ota_boot_window_is_unconfirmed() || store == NULL)",
        "now_us > UINT64_MAX - SECURITY_SERVICE_COMMISSIONING_WINDOW_US",
    )
    for item in required:
        if item not in source + header:
            raise AssertionError(f"commissioning contract missing: {item}")
    if "security_state_service_get_commissioning_mode" in between(
        source, "bool security_service_is_commissioning_mode(void)",
        "bool security_service_get_last_auth_failure",
    ):
        raise AssertionError("runtime commissioning must not restore Flash/state mode")
    reset = between(source, "static void security_service_reset_all_runtime_state(void)",
                    "void security_service_audit_log")
    if "g_commissioning_window_open = false;" not in reset:
        raise AssertionError("service init no longer closes commissioning window")


def generated_source(source: str) -> str:
    policy = between(source, "bool security_service_is_commissioning_mode(void)",
                     "bool security_service_get_last_auth_failure")
    policy = policy.replace("static bool g_commissioning_window_open", "bool g_commissioning_window_open")
    policy = policy.replace("static uint64_t g_commissioning_deadline_us", "uint64_t g_commissioning_deadline_us")
    return """#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS 900u
#define SECURITY_SERVICE_COMMISSIONING_WINDOW_US ((uint64_t)SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS * UINT64_C(1000000))
typedef struct { unsigned unused; } security_service_store_t;
uint64_t g_test_now_us;
bool g_test_store_ready;
bool g_test_ota_unconfirmed;
bool g_commissioning_window_open;
uint64_t g_commissioning_deadline_us;
static uint64_t security_service_now_us(void) { return g_test_now_us; }
static const security_service_store_t *security_service_store(void) {
    static security_service_store_t store;
    return g_test_store_ready ? &store : NULL;
}
static bool ota_boot_window_is_unconfirmed(void) { return g_test_ota_unconfirmed; }
""" + policy + FIXTURE.read_text(encoding="utf-8")


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    verify_contract(source, HEADER.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(prefix="security-commissioning-window-") as directory:
        root = pathlib.Path(directory)
        generated = root / "commissioning_window.c"
        executable = root / "commissioning_window.exe"
        generated.write_text(generated_source(source), encoding="utf-8")
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(generated), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
    print("security commissioning window host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
