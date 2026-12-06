#!/usr/bin/env python3
"""Compile and exercise the v0.6.0 OTA JSON formatter from its real source."""
from __future__ import annotations

import json
import pathlib
import subprocess
import tempfile


def formatter_source(root: pathlib.Path) -> str:
    source = (root / "opcua_model" / "src" / "model_ota.c").read_text(encoding="utf-8")
    begin = source.find("static const char *model_firmware_status_optional_number")
    end = source.find("UA_StatusCode model_get_firmware_update_status", begin)
    if begin < 0 or end < 0:
        raise RuntimeError("could not locate OTA status formatter in model_ota.c")
    return source[begin:end]


HOST_FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FIRMWARE_UPDATE_SERVICE_MAX_CHUNK_BYTES 4096u

typedef enum {
    FIRMWARE_UPDATE_RESULT_NONE = 0,
    FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT = 4,
} firmware_update_service_result_t;

typedef enum {
    OTA_BOOT_STATE_V2_PHASE_CONFIRMED = 0u,
    OTA_BOOT_STATE_V2_PHASE_VERIFIED = 1u,
    OTA_BOOT_STATE_V2_PHASE_BACKUP = 2u,
    OTA_BOOT_STATE_V2_PHASE_INSTALL = 3u,
    OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED = 4u,
    OTA_BOOT_STATE_V2_PHASE_RESTORE = 5u,
} ota_boot_state_v2_phase_t;

enum { OTA_BOOT_STATE_V2_REASON_RECOVERY_REQUIRED = 15u };

typedef struct {
    uint32_t state;
    uint32_t image_size;
    uint32_t image_crc32;
    uint32_t staged_bank_offset;
    uint32_t staged_bank_size;
    uint32_t boot_attempts;
    uint32_t last_error;
} ota_state_record_t;

typedef struct {
    uint32_t phase;
    uint32_t failure_reason;
} ota_boot_state_v2_record_t;

typedef struct {
    bool session_active;
    uint32_t expected_image_size;
    uint32_t expected_image_crc32;
    uint32_t version_number;
    uint32_t bytes_written;
    uint32_t remaining_bytes;
    firmware_update_service_result_t last_result;
    bool ota_state_valid;
    ota_state_record_t ota_state;
    bool boot_state_valid;
    ota_boot_state_v2_record_t boot_state;
    bool manifest_attached;
    bool candidate_verified;
    bool verify_reason_valid;
    uint8_t verify_reason;
} firmware_update_service_status_t;

static firmware_update_service_status_t fixture;

void firmware_update_service_get_status(firmware_update_service_status_t *out_status)
{
    *out_status = fixture;
}

const char *firmware_update_service_result_to_string(firmware_update_service_result_t result)
{
    (void)result;
    return "INVALID_ARGUMENT";
}

const char *ota_state_to_string(uint32_t state)
{
    (void)state;
    return "COPYING_TO_BANK_A";
}

const char *ota_error_to_string(uint32_t error)
{
    (void)error;
    return "INVALID_RECORD";
}
'''


HOST_MAIN = r'''
int main(void)
{
    char output[512];

    memset(&fixture, 0, sizeof(fixture));
    fixture.session_active = true;
    fixture.expected_image_size = 5271552u;
    fixture.expected_image_crc32 = UINT32_MAX;
    fixture.version_number = UINT32_MAX;
    fixture.bytes_written = 5271552u;
    fixture.remaining_bytes = 5271552u;
    fixture.last_result = FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
    fixture.ota_state_valid = true;
    fixture.ota_state.image_size = 5271552u;
    fixture.ota_state.image_crc32 = UINT32_MAX;
    fixture.ota_state.staged_bank_offset = UINT32_MAX;
    fixture.ota_state.staged_bank_size = UINT32_MAX;
    fixture.ota_state.boot_attempts = 1u;
    fixture.boot_state_valid = true;
    fixture.boot_state.phase = OTA_BOOT_STATE_V2_PHASE_RESTORE;
    fixture.boot_state.failure_reason = 15u;
    fixture.verify_reason_valid = true;
    fixture.verify_reason = 15u;
    model_format_firmware_update_status_json(output, sizeof(output));
    assert(strlen(output) + 1u <= 508u);
    puts(output);

    memset(&fixture, 0, sizeof(fixture));
    model_format_firmware_update_status_json(output, sizeof(output));
    assert(strlen(output) + 1u <= 508u);
    puts(output);
    return 0;
}
'''


def assert_legacy_types(payload: dict[str, object], long_shape: bool) -> None:
    expected = {
        "sessionActive": bool,
        "bytesWritten": int,
        "expectedImageSize": int,
        "remainingBytes": int,
        "expectedImageCrc32": str,
        "versionNumber": int,
        "lastResult": str,
        "maxChunkBytes": int,
        "otaStateValid": bool,
    }
    if long_shape:
        expected.update({
            "otaState": str,
            "otaImageSize": int,
            "otaImageCrc32": str,
            "otaStagedOffset": str,
            "otaStagedSize": str,
            "otaBootAttempts": int,
            "otaLastError": str,
        })
    for name, value_type in expected.items():
        assert type(payload.get(name)) is value_type, name


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="ota-status-formatter-") as directory:
        temporary = pathlib.Path(directory)
        source_file = temporary / "ota_status_formatter_harness.c"
        executable = temporary / "ota_status_formatter_harness.exe"
        source_file.write_text(HOST_FIXTURE + formatter_source(root) + HOST_MAIN,
                               encoding="utf-8")
        subprocess.run([
            "gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            str(source_file), "-o", str(executable),
        ], check=True)
        completed = subprocess.run([str(executable)], check=True,
                                   text=True, capture_output=True)

    long_payload, unavailable_payload = [json.loads(line)
                                         for line in completed.stdout.splitlines()]
    assert_legacy_types(long_payload, long_shape=True)
    assert_legacy_types(unavailable_payload, long_shape=False)
    assert long_payload["phase"] == 5
    assert long_payload["verify"] == 15
    assert long_payload["attemptUsed"] is True
    assert long_payload["rollback"] == 15
    assert long_payload["progress"] == 100
    for forbidden in ("phase", "verify", "rollback"):
        assert forbidden not in unavailable_payload
    assert unavailable_payload["attemptUsed"] is None
    assert unavailable_payload["progress"] is None
    print("OTA status formatter host suite: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
