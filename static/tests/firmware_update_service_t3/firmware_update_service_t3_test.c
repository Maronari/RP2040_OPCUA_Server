#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ota/ota_flash.h"
#include "ota/ota_verifier.h"
#include "ota_boot_policy.h"
#include "services/firmware_update_service.h"
#include "services/ota_boot_window.h"

static ota_boot_state_v2_record_t g_state;
static bool g_authenticate_ok = true;
static bool g_reenter_during_auth = false;
static firmware_update_service_result_t g_reentrant_result;
static unsigned g_state_writes;

bool ota_boot_window_is_unconfirmed(void) { return false; }

bool ota_boot_policy_get(ota_verifier_policy_t *out_policy)
{
    memset(out_policy, 0, sizeof(*out_policy));
    out_policy->policy_id = UINT32_C(7);
    out_policy->maximum_image_size = 64u;
    return true;
}

void ota_flash_writer_init(ota_flash_writer_t *writer) { memset(writer, 0, sizeof(*writer)); }

ota_flash_status_t ota_flash_writer_begin(ota_flash_writer_t *writer, uint32_t image_size)
{
    writer->image_size = image_size;
    writer->active = true;
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_writer_write(ota_flash_writer_t *writer, const void *data, size_t size)
{
    (void)data;
    writer->bytes_written += (uint32_t)size;
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_writer_finish(ota_flash_writer_t *writer,
                                            uint32_t expected_crc32, uint32_t version_number)
{
    (void)expected_crc32;
    (void)version_number;
    writer->active = false;
    return writer->bytes_written == writer->image_size ? OTA_FLASH_STATUS_OK
                                                        : OTA_FLASH_STATUS_VERIFY_FAILED;
}

bool ota_flash_read_boot_state_v2(ota_boot_state_v2_record_t *out_record)
{
    *out_record = g_state;
    return true;
}

ota_flash_status_t ota_flash_write_boot_state_v2(const ota_boot_state_v2_record_t *current,
                                                  const ota_boot_state_v2_record_t *next)
{
    if (memcmp(current, &g_state, sizeof(g_state)) != 0 ||
        next->generation != g_state.generation + 1u)
        return OTA_FLASH_STATUS_INVALID_ARGUMENT;
    g_state = *next;
    ++g_state_writes;
    return OTA_FLASH_STATUS_OK;
}

ota_flash_status_t ota_flash_write_slot_c_manifest(const uint8_t manifest[OTA_MANIFEST_BYTES])
{
    (void)manifest;
    return OTA_FLASH_STATUS_OK;
}

bool ota_flash_read_slot_c(void *context, uint32_t offset, uint8_t *destination, size_t size)
{
    (void)context;
    (void)offset;
    memset(destination, 0, size);
    return true;
}

bool ota_flash_read_state(ota_state_record_t *out_record)
{
    memset(out_record, 0, sizeof(*out_record));
    return false;
}

void ota_state_reset_record(ota_state_record_t *record) { memset(record, 0, sizeof(*record)); }
void ota_state_finalize(ota_state_record_t *record) { (void)record; }

ota_verify_result_t ota_authenticate_manifest(const ota_verifier_policy_t *policy,
                                              const uint8_t *manifest, size_t manifest_size,
                                              ota_authenticated_manifest_t *out_authenticated)
{
    (void)policy;
    if (g_reenter_during_auth) {
        g_reenter_during_auth = false;
        g_reentrant_result = firmware_update_service_abort();
    }
    if (!g_authenticate_ok || manifest_size != OTA_MANIFEST_BYTES) return OTA_VERIFY_SIGNATURE_INVALID;
    memset(out_authenticated, 0, sizeof(*out_authenticated));
    memcpy(out_authenticated->manifest, manifest, OTA_MANIFEST_BYTES);
    out_authenticated->image_size = 64u;
    out_authenticated->packed_version = 9u;
    out_authenticated->content_identity[0] = 1u;
    return OTA_VERIFY_OK;
}

ota_verify_result_t ota_verify_candidate(const ota_verifier_policy_t *policy,
                                         const uint8_t *manifest, size_t manifest_size,
                                         ota_image_reader_fn reader, void *reader_context,
                                         uint32_t available_image_bytes,
                                         ota_verified_candidate_snapshot_t *out_verified)
{
    (void)policy;
    (void)reader;
    (void)reader_context;
    if (manifest_size != OTA_MANIFEST_BYTES || available_image_bytes != 64u) return OTA_VERIFY_MANIFEST_INVALID;
    memset(out_verified, 0, sizeof(*out_verified));
    memcpy(out_verified->authenticated.manifest, manifest, OTA_MANIFEST_BYTES);
    out_verified->authenticated.image_size = 64u;
    out_verified->authenticated.packed_version = 9u;
    out_verified->image_crc32 = 0x12345678u;
    return OTA_VERIFY_OK;
}

static void prepare_confirmed(void)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.generation = 41u;
    g_state.phase = OTA_BOOT_STATE_V2_PHASE_CONFIRMED;
    g_state.policy_id = 7u;
    g_state.confirmed_version_floor = 9u;
    g_state.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED;
}

static bool expect(bool value, const char *what)
{
    if (!value) fprintf(stderr, "failed: %s\n", what);
    return value;
}

int main(void)
{
    uint8_t manifest[OTA_MANIFEST_BYTES] = {0};
    uint8_t image[64] = {0};
    firmware_update_service_status_t status;
    bool ok = true;

    prepare_confirmed();
    firmware_update_service_init();
    ok &= expect(firmware_update_service_begin(sizeof(image), 0u, 9u) == FIRMWARE_UPDATE_RESULT_OK,
                 "begin");
    g_authenticate_ok = false;
    ok &= expect(firmware_update_service_attach_manifest(manifest, sizeof(manifest)) ==
                     FIRMWARE_UPDATE_RESULT_VERIFY_FAILED, "unsigned rejection");
    firmware_update_service_get_status(&status);
    ok &= expect(status.verify_reason_valid &&
                 status.verify_reason == OTA_BOOT_STATE_V2_REASON_SIGNATURE_INVALID,
                 "signature failure reason");
    g_authenticate_ok = true;
    g_reenter_during_auth = true;
    ok &= expect(firmware_update_service_attach_manifest(manifest, sizeof(manifest)) ==
                     FIRMWARE_UPDATE_RESULT_OK, "signed manifest");
    ok &= expect(g_reentrant_result == FIRMWARE_UPDATE_RESULT_BUSY, "operation lock");
    ok &= expect(firmware_update_service_write_chunk(image, sizeof(image)) == FIRMWARE_UPDATE_RESULT_OK,
                 "write");
    ok &= expect(firmware_update_service_finalize() == FIRMWARE_UPDATE_RESULT_OK,
                 "finalize");
    ok &= expect(g_state.phase == OTA_BOOT_STATE_V2_PHASE_VERIFIED && g_state.generation == 42u,
                 "verified generation");
    firmware_update_service_get_status(&status);
    ok &= expect(status.ota_state_valid && status.ota_state.image_crc32 == 0x12345678u,
                 "verified diagnostic CRC");
    ok &= expect(firmware_update_service_begin(sizeof(image), 0u, 9u) == FIRMWARE_UPDATE_RESULT_BUSY,
                 "verified cannot be overwritten");
    ok &= expect(firmware_update_service_activate() == FIRMWARE_UPDATE_RESULT_OK,
                 "activate");
    ok &= expect(g_state.phase == OTA_BOOT_STATE_V2_PHASE_BACKUP && g_state.generation == 43u,
                 "activation generation");
    ok &= expect(firmware_update_service_abort() == FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT,
                 "abort backup illegal state");
    g_state.phase = OTA_BOOT_STATE_V2_PHASE_VERIFIED;
    g_state.generation = 42u;
    firmware_update_service_init();
    firmware_update_service_get_status(&status);
    ok &= expect(status.boot_state_valid && !status.ota_state_valid, "unknown CRC after restart");
    g_state.phase = OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED;
    firmware_update_service_set_boot_diagnostic(g_state.generation, 0x76543210u);
    firmware_update_service_get_status(&status);
    ok &= expect(status.ota_state_valid && status.ota_state.image_crc32 == 0x76543210u &&
                 status.ota_state.state == OTA_IMAGE_STATE_READY_TO_BOOT,
                 "validated handoff diagnostic CRC");
    g_state.phase = OTA_BOOT_STATE_V2_PHASE_VERIFIED;
    ok &= expect(firmware_update_service_abort() == FIRMWARE_UPDATE_RESULT_OK,
                 "abort verified after reboot");
    ok &= expect(g_state.phase == OTA_BOOT_STATE_V2_PHASE_CONFIRMED && g_state.generation == 43u,
                 "abort generation");
    return ok ? 0 : 1;
}
