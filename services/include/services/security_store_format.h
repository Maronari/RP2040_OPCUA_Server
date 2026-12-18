/**
 * @file
 * @brief Persisted security-store record formats and their pure transforms
 * (v0.6.1 atomic identity/trust rotation, docs/releases/v0.6.1-rotation-design.md).
 *
 * Two formats exist:
 *   - v1 ("SEC1"): the pre-v0.6.1 single-region record in identity slot 0.
 *     Read-only migration input from v0.6.1 on; never written again.
 *   - v2 ("SEC2"): the payload of the transactional security backend
 *     (STAGED / RUNNING / LAST_KNOWN_GOOD roles in identity slot 1 + trust
 *     slot 0). One record carries identity, the fallback identity of an
 *     unconfirmed rotation, trust list, users and generation metadata, so
 *     these can never diverge after an interrupted write.
 *
 * Everything here is pure (no Flash, RTOS, mbedTLS or Pico dependency) so the
 * codec, migration, boot decision and rotation state machine are host tested
 * (static/tools/test_security_store_rotation.py). The caller owns all
 * buffers; no function allocates or retains pointers.
 */
#ifndef SERVICES_SECURITY_STORE_FORMAT_H
#define SERVICES_SECURITY_STORE_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "services/security_service.h"

#define SECURITY_STORE_V1_MAGIC   0x53454331u /* "SEC1" */
#define SECURITY_STORE_V1_VERSION 1u
#define SECURITY_STORE_V2_MAGIC   0x53454332u /* "SEC2" */
#define SECURITY_STORE_V2_VERSION 1u
/** Backend payload_format tag of a v2 record ("SE"). */
#define SECURITY_STORE_V2_PAYLOAD_FORMAT 0x4553u
/** Backend schema_version tag of a v2 record. */
#define SECURITY_STORE_V2_SCHEMA_VERSION 2u

/** @brief Persisted local user account; byte-identical in v1 and v2. */
typedef struct
{
    uint8_t in_use;
    uint8_t enabled;
    uint8_t role;
    uint8_t reserved;
    char username[SECURITY_SERVICE_USERNAME_MAX_LEN];
    uint8_t salt[SECURITY_SERVICE_SALT_LEN];
    uint8_t password_hash[SECURITY_SERVICE_PASSWORD_HASH_LEN];
} security_store_user_record_t;

/**
 * @brief Legacy v1 layout. `reserved0` may hold the pre-v0.6.1 commissioning
 * flag; it is never interpreted.
 */
typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t reserved0;
    uint32_t local_certificate_length;
    uint32_t private_key_length;
    uint32_t trust_list_length;
    uint32_t trust_list_version;
    security_store_user_record_t users[SECURITY_SERVICE_MAX_USERS];
    uint8_t local_certificate[SECURITY_SERVICE_CERT_MAX_LEN];
    uint8_t private_key[SECURITY_SERVICE_KEY_MAX_LEN];
    uint8_t trust_list[SECURITY_SERVICE_TRUST_LIST_MAX_LEN];
    uint32_t crc32;
} security_store_v1_t;

/** @brief Identity confirmation state persisted in a v2 record. */
typedef enum
{
    SECURITY_IDENTITY_STATE_CONFIRMED = 0,
    /** A rotated identity is active but has not yet started a secure server; the fallback identity is retained. */
    SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION = 1
} security_identity_state_t;

/** @brief Outcome of the most recent identity rotation, persisted for diagnostics. */
typedef enum
{
    SECURITY_IDENTITY_ROTATION_NONE = 0,
    SECURITY_IDENTITY_ROTATION_PENDING = 1,
    SECURITY_IDENTITY_ROTATION_CONFIRMED = 2,
    /** The rotated identity failed to start a secure server and the fallback identity was restored. */
    SECURITY_IDENTITY_ROTATION_REVERTED = 3
} security_identity_rotation_result_t;

/**
 * @brief v2 record: the whole payload of one backend role.
 * Integrity comes from the backend's header/payload CRC32 and commit page.
 */
typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t identity_state;            /**< security_identity_state_t */
    uint32_t local_certificate_length;
    uint32_t private_key_length;
    uint32_t trust_list_length;
    uint32_t trust_list_version;
    uint32_t fallback_certificate_length;
    uint32_t fallback_private_key_length;
    uint32_t active_identity_generation;
    uint32_t pending_identity_generation;
    uint32_t active_trust_generation;
    uint32_t pending_trust_generation;
    uint32_t identity_rotation_result;  /**< security_identity_rotation_result_t */
    /** Highest identity generation ever issued; generations are never reused, even after a revert. */
    uint32_t last_identity_generation;
    /** Highest RP2CFG01 configuration package sequence ever accepted (v0.6.1 D5); 0 = none. Never decreases. */
    uint32_t config_package_sequence_floor;
    uint32_t reserved;
    security_store_user_record_t users[SECURITY_SERVICE_MAX_USERS];
    uint8_t local_certificate[SECURITY_SERVICE_CERT_MAX_LEN];
    uint8_t private_key[SECURITY_SERVICE_KEY_MAX_LEN];
    uint8_t trust_list[SECURITY_SERVICE_TRUST_LIST_MAX_LEN];
    uint8_t fallback_certificate[SECURITY_SERVICE_CERT_MAX_LEN];
    uint8_t fallback_private_key[SECURITY_SERVICE_KEY_MAX_LEN];
} security_store_v2_t;

/** @brief Classification of the legacy v1 region at boot. */
typedef enum
{
    SECURITY_LEGACY_ERASED = 0, /**< Every byte of the inspected header is 0xFF: never provisioned. */
    SECURITY_LEGACY_VALID,      /**< Magic, version, bounds and CRC32 all valid. */
    SECURITY_LEGACY_INVALID     /**< Present but not a valid v1 record (corrupt or torn). */
} security_legacy_state_t;

/** @brief Simplified backend recovery outcome passed to the boot decision. */
typedef enum
{
    SECURITY_BACKEND_EMPTY = 0,
    SECURITY_BACKEND_OK,                /**< RUNNING usable (includes the backend's DEGRADED). */
    SECURITY_BACKEND_FALLBACK_REQUIRED, /**< RUNNING unusable, LAST_KNOWN_GOOD committed. */
    SECURITY_BACKEND_INDETERMINATE,
    SECURITY_BACKEND_FATAL,
    /** A role holds a record in a backend format this image does not know (newer image before OTA fallback). */
    SECURITY_BACKEND_UNSUPPORTED
} security_backend_state_t;

/** @brief Action `security_service_init()` takes for one boot. */
typedef enum
{
    SECURITY_BOOT_USE_RUNNING = 0,
    SECURITY_BOOT_RESTORE_LKG,          /**< Copy LAST_KNOWN_GOOD into RUNNING, then use it. */
    SECURITY_BOOT_SERVE_LKG_READ_ONLY,  /**< Unconfirmed OTA boot: use LAST_KNOWN_GOOD without writing. */
    SECURITY_BOOT_MIGRATE_LEGACY,       /**< Convert v1 to v2 and commit; legacy region untouched. */
    SECURITY_BOOT_SERVE_LEGACY_READ_ONLY, /**< Unconfirmed OTA boot: use converted v1 from RAM without writing. */
    SECURITY_BOOT_SEED_FACTORY,         /**< Never provisioned: create the bootstrap store. */
    SECURITY_BOOT_RESEED_CORRUPT,       /**< Owner decision D4: audited bootstrap reseed after genuine corruption. */
    SECURITY_BOOT_RESET_AND_RESEED,     /**< FATAL backend: erase all roles, then audited reseed (D4). */
    /** FATAL backend while the legacy record was never migrated: the first
     *  transactional commit was torn (a torn commit page classifies CORRUPT),
     *  so the legacy record is still authoritative: erase all roles, migrate. */
    SECURITY_BOOT_RESET_AND_MIGRATE,
    SECURITY_BOOT_RETRY_RECOVERY,       /**< INDETERMINATE: re-run recovery once. */
    SECURITY_BOOT_FAIL                  /**< No safe action: unconfirmed OTA boot with unusable storage, a read
                                             failure that persists after one retry, or an unsupported record. */
} security_boot_action_t;

/**
 * @brief Pure boot decision table (design section 3.4).
 * @param legacy Pass SECURITY_LEGACY_INVALID instead of VALID once the
 *        security-state region records that the legacy record was migrated:
 *        an empty backend then means a lost record, and the stale legacy
 *        credentials must not be restored.
 * @param recovery_retried true once SECURITY_BOOT_RETRY_RECOVERY was already
 *        taken this boot; a second INDETERMINATE fails init (a physical read
 *        failure is not proof of corruption, so it never reseeds).
 */
security_boot_action_t security_store_boot_decide(security_backend_state_t backend,
                                                  security_legacy_state_t legacy,
                                                  bool ota_unconfirmed,
                                                  bool recovery_retried);

/** @brief Stable short text for @p action (diagnostics/audit); never NULL. */
const char *security_store_boot_action_to_string(security_boot_action_t action);

/** @brief Standard reflected CRC-32 (poly 0xEDB88320), as used by the v1 record. */
uint32_t security_store_crc32(const uint8_t *data, size_t size);

/**
 * @brief Classifies a legacy region of @p size readable bytes in place.
 * @param size Must be >= sizeof(security_store_v1_t) for VALID to be possible.
 * @note Uses O(1) stack (no record copy): it runs on InitTask's 6 KiB stack.
 */
security_legacy_state_t security_store_v1_classify(const uint8_t *region, size_t size);

/** @brief True if @p record is a structurally valid v2 record of exactly @p payload_size bytes. */
bool security_store_v2_is_valid(const security_store_v2_t *record, size_t payload_size);

/** @brief Zeroes @p record and stamps v2 magic/version (CONFIRMED, no identity, no users). */
void security_store_v2_init(security_store_v2_t *record);

/**
 * @brief Converts a valid v1 record into v2 without changing accounts,
 * password hashes, identity, trust or trust_list_version.
 * @param active_identity_generation / pending_identity_generation /
 *        active_trust_generation / pending_trust_generation Generations
 *        previously held by the separate security-state region (0 if
 *        unavailable). v0.6.0 overwrote the identity before marking it
 *        pending, so the stored identity is the newer of the two
 *        identity generations; it becomes the active one.
 * @return false on NULL input or an invalid v1 record.
 */
bool security_store_v2_from_v1(security_store_v2_t *out,
                               const security_store_v1_t *legacy,
                               uint32_t active_identity_generation,
                               uint32_t pending_identity_generation,
                               uint32_t active_trust_generation,
                               uint32_t pending_trust_generation);

/**
 * @brief Installs a new device identity into @p record (RAM image).
 *
 * Without a current identity the new one is installed CONFIRMED (initial
 * provisioning). Otherwise it is installed PENDING_CONFIRMATION: the current
 * identity becomes the fallback, unless a rotation is already pending, in
 * which case the earlier confirmed fallback is kept. The new generation is
 * last_identity_generation + 1 (never reused, also after a revert).
 * @return false on NULL/empty/oversized input (record unchanged).
 */
bool security_store_v2_install_identity(security_store_v2_t *record,
                                        const uint8_t *certificate,
                                        size_t certificate_length,
                                        const uint8_t *private_key,
                                        size_t private_key_length);

/**
 * @brief Installs a provisioned identity confirmed, without a fallback: for
 * build-time/USB provisioning and same-key re-encoding at boot, which are not
 * remote rotations and must not re-enter the pending/revert cycle on every
 * boot. Clears any pending rotation and assigns a new active generation.
 * @return false on NULL/empty/oversized input (record unchanged).
 */
bool security_store_v2_provision_identity(security_store_v2_t *record,
                                          const uint8_t *certificate,
                                          size_t certificate_length,
                                          const uint8_t *private_key,
                                          size_t private_key_length);

/**
 * @brief Marks a pending identity confirmed: clears the fallback identity and
 * promotes the pending generation. Also assigns generation 1 to a legacy
 * identity that never had a generation.
 * @return true if @p record changed (caller commits it), false if nothing to do.
 */
bool security_store_v2_confirm_identity(security_store_v2_t *record);

/**
 * @brief Restores the fallback identity of a pending rotation, clears the
 * pending generation and records SECURITY_IDENTITY_ROTATION_REVERTED.
 * @return true if @p record changed (a pending rotation with a fallback
 * existed); false otherwise (nothing to revert; record unchanged).
 */
bool security_store_v2_revert_identity(security_store_v2_t *record);

/**
 * @brief Replaces the trust list, increments trust_list_version and sets the
 * active trust generation (version when a list is present, else 0) with the
 * pending trust generation cleared, matching the pre-v0.6.1 semantics.
 * @return false on oversized input or NULL record (record unchanged).
 */
bool security_store_v2_set_trust_list(security_store_v2_t *record,
                                      const uint8_t *trust_list,
                                      size_t trust_list_length);

/**
 * @brief Raises the configuration package sequence floor to @p sequence.
 * @return false (record unchanged) if @p record is NULL or @p sequence is not
 * strictly greater than the current floor.
 */
bool security_store_v2_advance_config_sequence(security_store_v2_t *record, uint32_t sequence);

#endif
