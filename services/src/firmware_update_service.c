/**
 * @file
 * @brief Bounded signed OTA transfer and activation transaction.
 */
#include "services/firmware_update_service.h"

#include <stdatomic.h>
#include <string.h>

#include "ota/ota_flash.h"
#include "ota/ota_verifier.h"
#include "ota_layout.h"
#include "ota_boot_policy.h"
#include "services/ota_boot_window.h"

typedef struct {
    bool session_active;
    bool manifest_attached;
    bool candidate_verified;
    ota_flash_writer_t writer;
    uint32_t expected_image_crc32;
    uint32_t version_number;
    ota_authenticated_manifest_t attached_manifest;
    ota_verified_candidate_snapshot_t verified_candidate;
    firmware_update_service_result_t last_result;
    bool verify_reason_valid;
    uint8_t verify_reason;
    uint64_t boot_diagnostic_generation;
    uint32_t boot_diagnostic_crc32;
} firmware_update_runtime_t;

static firmware_update_runtime_t g_firmware_update_runtime = {0};
static atomic_flag g_firmware_update_operation = ATOMIC_FLAG_INIT;

typedef struct {
    bool claimed;
} firmware_update_operation_guard_t;

static bool firmware_update_try_claim_operation(void)
{
    return !atomic_flag_test_and_set_explicit(&g_firmware_update_operation,
                                              memory_order_acquire);
}

static void firmware_update_release_operation(firmware_update_operation_guard_t *guard)
{
    if (guard != NULL && guard->claimed) {
        atomic_flag_clear_explicit(&g_firmware_update_operation, memory_order_release);
    }
}

#define FIRMWARE_UPDATE_OPERATION_GUARD                                               \
    firmware_update_operation_guard_t __attribute__((cleanup(firmware_update_release_operation))) \
        operation_guard = { firmware_update_try_claim_operation() }

static firmware_update_service_result_t map_flash_status(ota_flash_status_t status)
{
    switch (status) {
    case OTA_FLASH_STATUS_OK: return FIRMWARE_UPDATE_RESULT_OK;
    case OTA_FLASH_STATUS_INVALID_ARGUMENT:
    case OTA_FLASH_STATUS_OUT_OF_RANGE: return FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
    case OTA_FLASH_STATUS_FLASH_OP_FAILED: return FIRMWARE_UPDATE_RESULT_FLASH_ERROR;
    case OTA_FLASH_STATUS_VERIFY_FAILED: return FIRMWARE_UPDATE_RESULT_VERIFY_FAILED;
    case OTA_FLASH_STATUS_WRITER_STATE_ERROR:
    default: return FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR;
    }
}

static firmware_update_service_result_t map_verify_result(ota_verify_result_t result)
{
    if (result == OTA_VERIFY_OK) return FIRMWARE_UPDATE_RESULT_OK;
    if (result == OTA_VERIFY_ALLOCATOR_BUSY) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (result == OTA_VERIFY_ALLOCATION_FAILED || result == OTA_VERIFY_READER_FAILED)
        return FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR;
    return FIRMWARE_UPDATE_RESULT_VERIFY_FAILED;
}

static void record_verify_result(ota_verify_result_t result)
{
    static const uint8_t reasons[] = {
        [OTA_VERIFY_OK] = OTA_BOOT_STATE_V2_REASON_NONE,
        [OTA_VERIFY_MANIFEST_INVALID] = OTA_BOOT_STATE_V2_REASON_MANIFEST_INVALID,
        [OTA_VERIFY_UNKNOWN_KEY] = OTA_BOOT_STATE_V2_REASON_UNKNOWN_KEY,
        [OTA_VERIFY_SIGNATURE_INVALID] = OTA_BOOT_STATE_V2_REASON_SIGNATURE_INVALID,
        [OTA_VERIFY_IMAGE_HASH_MISMATCH] = OTA_BOOT_STATE_V2_REASON_IMAGE_HASH_MISMATCH,
        [OTA_VERIFY_INCOMPATIBLE] = OTA_BOOT_STATE_V2_REASON_INCOMPATIBLE,
        [OTA_VERIFY_VERSION_REJECTED] = OTA_BOOT_STATE_V2_REASON_VERSION_REJECTED,
        [OTA_VERIFY_READER_FAILED] = OTA_BOOT_STATE_V2_REASON_STORAGE_ERROR,
        [OTA_VERIFY_ALLOCATION_FAILED] = OTA_BOOT_STATE_V2_REASON_ALLOCATION_FAILED,
    };
    if ((unsigned)result < sizeof(reasons))
    {
        g_firmware_update_runtime.verify_reason = reasons[result];
        g_firmware_update_runtime.verify_reason_valid = true;
    }
}

static void clear_transfer(void)
{
    ota_flash_writer_init(&g_firmware_update_runtime.writer);
    g_firmware_update_runtime.session_active = false;
    g_firmware_update_runtime.manifest_attached = false;
    g_firmware_update_runtime.expected_image_crc32 = 0u;
    g_firmware_update_runtime.version_number = 0u;
    memset(&g_firmware_update_runtime.attached_manifest, 0,
           sizeof(g_firmware_update_runtime.attached_manifest));
}

static bool mutation_blocked(void)
{
    return ota_boot_window_is_unconfirmed();
}

static uint32_t manifest_u32(const uint8_t manifest[OTA_MANIFEST_BYTES], size_t offset)
{
    return (uint32_t)manifest[offset] | ((uint32_t)manifest[offset + 1u] << 8u) |
           ((uint32_t)manifest[offset + 2u] << 16u) | ((uint32_t)manifest[offset + 3u] << 24u);
}

static bool project_boot_state(const ota_boot_state_v2_record_t *boot,
                               ota_state_record_t *legacy)
{
    static const uint8_t errors[] = {
        OTA_IMAGE_ERROR_NONE, OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_VERIFY_FAILED,
        OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_VERIFY_FAILED,
        OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_COPY_FAILED,
        OTA_IMAGE_ERROR_INVALID_RECORD, OTA_IMAGE_ERROR_VERIFY_FAILED, OTA_IMAGE_ERROR_VERIFY_FAILED,
        OTA_IMAGE_ERROR_BOOT_FAILED, OTA_IMAGE_ERROR_BOOT_FAILED, OTA_IMAGE_ERROR_COPY_FAILED,
        OTA_IMAGE_ERROR_INVALID_RECORD,
    };
    ota_state_reset_record(legacy);
    if ((boot->presence_bits & OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE) != 0u)
    {
        const ota_verified_candidate_snapshot_t *verified = &g_firmware_update_runtime.verified_candidate;
        if (boot->phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED &&
            boot->generation == g_firmware_update_runtime.boot_diagnostic_generation)
        {
            legacy->image_crc32 = g_firmware_update_runtime.boot_diagnostic_crc32;
        }
        else if (g_firmware_update_runtime.candidate_verified &&
                 memcmp(verified->authenticated.manifest, boot->candidate, OTA_MANIFEST_BYTES) == 0)
        {
            legacy->image_crc32 = verified->image_crc32;
        }
        else
        {
            return false;
        }
        legacy->image_size = manifest_u32(boot->candidate, 24u);
        legacy->version_number = manifest_u32(boot->candidate, 28u);
    }
    legacy->staged_bank_offset = OTA_LAYOUT_BANK_C_OFFSET_BYTES;
    legacy->staged_bank_size = OTA_LAYOUT_BANK_PAYLOAD_SIZE_BYTES;
    legacy->boot_attempts = boot->phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED ? 1u : 0u;
    if (boot->phase == OTA_BOOT_STATE_V2_PHASE_VERIFIED) {
        legacy->state = OTA_IMAGE_STATE_STAGED_IN_BANK_B;
    } else if (boot->phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED) {
        legacy->state = OTA_IMAGE_STATE_READY_TO_BOOT;
    } else if (boot->phase != OTA_BOOT_STATE_V2_PHASE_CONFIRMED) {
        legacy->state = OTA_IMAGE_STATE_COPYING_TO_BANK_A;
    } else if (boot->failure_reason != OTA_BOOT_STATE_V2_REASON_NONE) {
        legacy->state = OTA_IMAGE_STATE_FAILED;
    }
    legacy->last_error = errors[boot->failure_reason];
    ota_state_finalize(legacy);
    return true;
}

/* The durable CONFIRMED record proves its fallback image was verified by the
 * boot transaction. Re-authenticating its manifest derives the exact identity
 * required by the verifier's same-version policy without rehashing Bank B. */
static bool current_policy(ota_verifier_policy_t *out_policy,
                           ota_boot_state_v2_record_t *out_state)
{
    ota_verifier_policy_t policy;
    ota_authenticated_manifest_t confirmed;

    if (out_policy == NULL || out_state == NULL || !ota_boot_policy_get(&policy) ||
        !ota_flash_read_boot_state_v2(out_state) ||
        out_state->phase != OTA_BOOT_STATE_V2_PHASE_CONFIRMED ||
        out_state->policy_id != policy.policy_id)
        return false;

    policy.confirmed_version_floor = 0u;
    memset(policy.confirmed_content_identity, 0, sizeof(policy.confirmed_content_identity));
    const ota_verify_result_t result = ota_authenticate_manifest(
        &policy, out_state->confirmed, OTA_MANIFEST_BYTES, &confirmed);
    if (result != OTA_VERIFY_OK)
    {
        record_verify_result(result);
        return false;
    }

    policy.confirmed_version_floor = out_state->confirmed_version_floor;
    memcpy(policy.confirmed_content_identity, confirmed.content_identity,
           sizeof(policy.confirmed_content_identity));
    *out_policy = policy;
    return true;
}

void firmware_update_service_init(void)
{
    memset(&g_firmware_update_runtime, 0, sizeof(g_firmware_update_runtime));
    ota_flash_writer_init(&g_firmware_update_runtime.writer);
    atomic_flag_clear_explicit(&g_firmware_update_operation, memory_order_release);
    g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_NONE;
}

void firmware_update_service_set_boot_diagnostic(uint64_t generation, uint32_t image_crc32)
{
    g_firmware_update_runtime.boot_diagnostic_generation = generation;
    g_firmware_update_runtime.boot_diagnostic_crc32 = image_crc32;
}

firmware_update_service_result_t firmware_update_service_begin(uint32_t image_size,
                                                                uint32_t image_crc32,
                                                                uint32_t version_number)
{
    ota_flash_status_t flash_status;
    ota_boot_state_v2_record_t state;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked() || g_firmware_update_runtime.session_active ||
        g_firmware_update_runtime.candidate_verified || !ota_flash_read_boot_state_v2(&state) ||
        state.phase != OTA_BOOT_STATE_V2_PHASE_CONFIRMED) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return g_firmware_update_runtime.last_result;
    }
    if (image_size == 0u) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
        return g_firmware_update_runtime.last_result;
    }
    flash_status = ota_flash_writer_begin(&g_firmware_update_runtime.writer, image_size);
    g_firmware_update_runtime.last_result = map_flash_status(flash_status);
    if (flash_status != OTA_FLASH_STATUS_OK) {
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    g_firmware_update_runtime.session_active = true;
    g_firmware_update_runtime.verify_reason_valid = false;
    g_firmware_update_runtime.expected_image_crc32 = image_crc32;
    g_firmware_update_runtime.version_number = version_number;
    return g_firmware_update_runtime.last_result;
}

firmware_update_service_result_t firmware_update_service_write_chunk(const uint8_t *data, size_t size)
{
    ota_flash_status_t flash_status;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked()) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return g_firmware_update_runtime.last_result;
    }
    if (!g_firmware_update_runtime.session_active) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_NOT_ACTIVE;
        return g_firmware_update_runtime.last_result;
    }
    if (data == NULL || size == 0u) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
        return g_firmware_update_runtime.last_result;
    }
    if (size > FIRMWARE_UPDATE_SERVICE_MAX_CHUNK_BYTES) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_CHUNK_TOO_LARGE;
        return g_firmware_update_runtime.last_result;
    }
    flash_status = ota_flash_writer_write(&g_firmware_update_runtime.writer, data, size);
    g_firmware_update_runtime.last_result = map_flash_status(flash_status);
    if (flash_status != OTA_FLASH_STATUS_OK) clear_transfer();
    return g_firmware_update_runtime.last_result;
}

firmware_update_service_result_t firmware_update_service_attach_manifest(
    const uint8_t *manifest, size_t manifest_size)
{
    ota_verifier_policy_t policy;
    ota_boot_state_v2_record_t state;
    ota_authenticated_manifest_t authenticated;
    ota_verify_result_t verify_result;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked() || !g_firmware_update_runtime.session_active) {
        g_firmware_update_runtime.last_result = mutation_blocked()
                                                    ? FIRMWARE_UPDATE_RESULT_BUSY
                                                    : FIRMWARE_UPDATE_RESULT_NOT_ACTIVE;
        return g_firmware_update_runtime.last_result;
    }
    if (manifest == NULL || manifest_size != OTA_MANIFEST_BYTES ||
        !current_policy(&policy, &state)) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_VERIFY_FAILED;
        return g_firmware_update_runtime.last_result;
    }
    verify_result = ota_authenticate_manifest(&policy, manifest, manifest_size, &authenticated);
    record_verify_result(verify_result);
    g_firmware_update_runtime.last_result = map_verify_result(verify_result);
    if (verify_result != OTA_VERIFY_OK ||
        authenticated.image_size != g_firmware_update_runtime.writer.image_size ||
        authenticated.packed_version != g_firmware_update_runtime.version_number) {
        if (verify_result == OTA_VERIFY_OK)
            record_verify_result(OTA_VERIFY_INCOMPATIBLE);
        if (verify_result == OTA_VERIFY_OK || verify_result == OTA_VERIFY_INCOMPATIBLE ||
            verify_result == OTA_VERIFY_VERSION_REJECTED)
        {
            g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_VERIFY_FAILED;
            return FIRMWARE_UPDATE_RESULT_CONFIG_MISMATCH;
        }
        return g_firmware_update_runtime.last_result;
    }
    if (g_firmware_update_runtime.manifest_attached &&
        memcmp(g_firmware_update_runtime.attached_manifest.manifest, manifest,
               OTA_MANIFEST_BYTES) != 0) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
        return g_firmware_update_runtime.last_result;
    }
    g_firmware_update_runtime.attached_manifest = authenticated;
    g_firmware_update_runtime.manifest_attached = true;
    return g_firmware_update_runtime.last_result;
}

firmware_update_service_result_t firmware_update_service_finalize(void)
{
    ota_flash_status_t flash_status;
    ota_verifier_policy_t policy;
    ota_boot_state_v2_record_t current;
    ota_boot_state_v2_record_t next;
    ota_verified_candidate_snapshot_t verified;
    ota_verify_result_t verify_result;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked()) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return g_firmware_update_runtime.last_result;
    }
    if (!g_firmware_update_runtime.session_active) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_NOT_ACTIVE;
        return g_firmware_update_runtime.last_result;
    }
    if (!g_firmware_update_runtime.manifest_attached || !current_policy(&policy, &current)) {
        g_firmware_update_runtime.verify_reason_valid = true;
        g_firmware_update_runtime.verify_reason = g_firmware_update_runtime.manifest_attached
            ? OTA_BOOT_STATE_V2_REASON_STATE_INVALID : OTA_BOOT_STATE_V2_REASON_MANIFEST_REQUIRED;
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_VERIFY_FAILED;
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    flash_status = ota_flash_writer_finish(&g_firmware_update_runtime.writer,
                                           g_firmware_update_runtime.expected_image_crc32,
                                           g_firmware_update_runtime.version_number);
    if (flash_status != OTA_FLASH_STATUS_OK) {
        g_firmware_update_runtime.verify_reason_valid =
            flash_status == OTA_FLASH_STATUS_FLASH_OP_FAILED;
        g_firmware_update_runtime.verify_reason = OTA_BOOT_STATE_V2_REASON_STORAGE_ERROR;
        g_firmware_update_runtime.last_result = map_flash_status(flash_status);
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    verify_result = ota_verify_candidate(&policy,
                                         g_firmware_update_runtime.attached_manifest.manifest,
                                         OTA_MANIFEST_BYTES, ota_flash_read_slot_c,
                                         NULL, g_firmware_update_runtime.writer.image_size, &verified);
    record_verify_result(verify_result);
    if (verify_result != OTA_VERIFY_OK) {
        g_firmware_update_runtime.last_result = map_verify_result(verify_result);
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    flash_status = ota_flash_write_slot_c_manifest(verified.authenticated.manifest);
    if (flash_status != OTA_FLASH_STATUS_OK) {
        g_firmware_update_runtime.verify_reason = OTA_BOOT_STATE_V2_REASON_STORAGE_ERROR;
        g_firmware_update_runtime.last_result = map_flash_status(flash_status);
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    next = current;
    if (next.generation == UINT64_MAX) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR;
        clear_transfer();
        return g_firmware_update_runtime.last_result;
    }
    ++next.generation;
    next.phase = OTA_BOOT_STATE_V2_PHASE_VERIFIED;
    next.failure_reason = OTA_BOOT_STATE_V2_REASON_NONE;
    next.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED |
                         OTA_BOOT_STATE_V2_PRESENCE_CANDIDATE;
    memcpy(next.candidate, verified.authenticated.manifest, sizeof(next.candidate));
    flash_status = ota_flash_write_boot_state_v2(&current, &next);
    g_firmware_update_runtime.last_result = map_flash_status(flash_status);
    if (flash_status == OTA_FLASH_STATUS_OK) {
        g_firmware_update_runtime.verified_candidate = verified;
        g_firmware_update_runtime.candidate_verified = true;
    } else {
        g_firmware_update_runtime.verify_reason = OTA_BOOT_STATE_V2_REASON_STORAGE_ERROR;
    }
    clear_transfer();
    return g_firmware_update_runtime.last_result;
}

firmware_update_service_result_t firmware_update_service_activate(void)
{
    ota_boot_state_v2_record_t current;
    ota_boot_state_v2_record_t next;
    ota_flash_status_t flash_status;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked()) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return g_firmware_update_runtime.last_result;
    }
    if (g_firmware_update_runtime.session_active || !ota_flash_read_boot_state_v2(&current) ||
        current.phase != OTA_BOOT_STATE_V2_PHASE_VERIFIED) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_NOT_ACTIVE;
        return g_firmware_update_runtime.last_result;
    }
    next = current;
    if (next.generation == UINT64_MAX) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR;
        return g_firmware_update_runtime.last_result;
    }
    ++next.generation;
    next.phase = OTA_BOOT_STATE_V2_PHASE_BACKUP;
    flash_status = ota_flash_write_boot_state_v2(&current, &next);
    g_firmware_update_runtime.last_result = map_flash_status(flash_status);
    return g_firmware_update_runtime.last_result;
}

firmware_update_service_result_t firmware_update_service_abort(void)
{
    ota_boot_state_v2_record_t current;
    ota_boot_state_v2_record_t next;
    ota_flash_status_t flash_status;
    FIRMWARE_UPDATE_OPERATION_GUARD;

    if (!operation_guard.claimed) return FIRMWARE_UPDATE_RESULT_BUSY;
    if (mutation_blocked()) {
        g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return g_firmware_update_runtime.last_result;
    }
    if (ota_flash_read_boot_state_v2(&current)) {
        if (current.phase != OTA_BOOT_STATE_V2_PHASE_CONFIRMED &&
            current.phase != OTA_BOOT_STATE_V2_PHASE_VERIFIED) {
            g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT;
            return g_firmware_update_runtime.last_result;
        }
        if (current.phase == OTA_BOOT_STATE_V2_PHASE_VERIFIED) {
            if (current.generation == UINT64_MAX) {
                g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR;
                return g_firmware_update_runtime.last_result;
            }
            next = current;
            ++next.generation;
            next.phase = OTA_BOOT_STATE_V2_PHASE_CONFIRMED;
            next.failure_reason = OTA_BOOT_STATE_V2_REASON_NONE;
            next.presence_bits = OTA_BOOT_STATE_V2_PRESENCE_CONFIRMED;
            memset(next.candidate, 0, sizeof(next.candidate));
            memset(next.backup, 0, sizeof(next.backup));
            flash_status = ota_flash_write_boot_state_v2(&current, &next);
            g_firmware_update_runtime.last_result = map_flash_status(flash_status);
            if (flash_status != OTA_FLASH_STATUS_OK) return g_firmware_update_runtime.last_result;
        }
    }
    clear_transfer();
    g_firmware_update_runtime.candidate_verified = false;
    memset(&g_firmware_update_runtime.verified_candidate, 0,
           sizeof(g_firmware_update_runtime.verified_candidate));
    g_firmware_update_runtime.last_result = FIRMWARE_UPDATE_RESULT_OK;
    return g_firmware_update_runtime.last_result;
}

void firmware_update_service_get_status(firmware_update_service_status_t *out_status)
{
    if (out_status == NULL) return;
    memset(out_status, 0, sizeof(*out_status));
    FIRMWARE_UPDATE_OPERATION_GUARD;
    if (!operation_guard.claimed)
    {
        out_status->last_result = FIRMWARE_UPDATE_RESULT_BUSY;
        return;
    }
    out_status->session_active = g_firmware_update_runtime.session_active;
    out_status->expected_image_size = g_firmware_update_runtime.writer.image_size;
    out_status->expected_image_crc32 = g_firmware_update_runtime.expected_image_crc32;
    out_status->version_number = g_firmware_update_runtime.version_number;
    out_status->bytes_written = g_firmware_update_runtime.writer.bytes_written;
    out_status->remaining_bytes = out_status->expected_image_size >= out_status->bytes_written
                                      ? out_status->expected_image_size - out_status->bytes_written : 0u;
    out_status->last_result = g_firmware_update_runtime.last_result;
    out_status->manifest_attached = g_firmware_update_runtime.manifest_attached;
    out_status->candidate_verified = g_firmware_update_runtime.candidate_verified;
    out_status->verify_reason_valid = g_firmware_update_runtime.verify_reason_valid;
    out_status->verify_reason = g_firmware_update_runtime.verify_reason;
    out_status->boot_state_valid = ota_flash_read_boot_state_v2(&out_status->boot_state);
    if (out_status->boot_state_valid) {
        out_status->ota_state_valid = project_boot_state(&out_status->boot_state, &out_status->ota_state);
    } else {
        out_status->ota_state_valid = ota_flash_read_state(&out_status->ota_state);
    }
}

const char *firmware_update_service_result_to_string(firmware_update_service_result_t result)
{
    switch (result) {
    case FIRMWARE_UPDATE_RESULT_NONE: return "NONE";
    case FIRMWARE_UPDATE_RESULT_OK: return "OK";
    case FIRMWARE_UPDATE_RESULT_BUSY: return "BUSY";
    case FIRMWARE_UPDATE_RESULT_NOT_ACTIVE: return "NOT_ACTIVE";
    case FIRMWARE_UPDATE_RESULT_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case FIRMWARE_UPDATE_RESULT_CHUNK_TOO_LARGE: return "CHUNK_TOO_LARGE";
    case FIRMWARE_UPDATE_RESULT_FLASH_ERROR: return "FLASH_ERROR";
    case FIRMWARE_UPDATE_RESULT_VERIFY_FAILED: return "VERIFY_FAILED";
    case FIRMWARE_UPDATE_RESULT_INTERNAL_ERROR: return "INTERNAL_ERROR";
    case FIRMWARE_UPDATE_RESULT_CONFIG_MISMATCH: return "VERIFY_FAILED";
    default: return "UNKNOWN";
    }
}
