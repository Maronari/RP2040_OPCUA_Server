/**
 * @file
 * @brief Pure v1/v2 security-store transforms; see security_store_format.h.
 */
#include "services/security_store_format.h"

#include <string.h>

_Static_assert(sizeof(security_store_user_record_t) == 84u, "user record layout must stay byte-identical to v1");
_Static_assert(offsetof(security_store_v1_t, users) == 24u, "v1 header layout is frozen");

uint32_t security_store_crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0u; i < size; ++i)
    {
        crc ^= data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit)
        {
            const uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }

    return ~crc;
}

security_boot_action_t security_store_boot_decide(security_backend_state_t backend,
                                                  security_legacy_state_t legacy,
                                                  bool ota_unconfirmed,
                                                  bool recovery_retried)
{
    switch (backend)
    {
    case SECURITY_BACKEND_OK:
        return SECURITY_BOOT_USE_RUNNING;
    case SECURITY_BACKEND_FALLBACK_REQUIRED:
        return ota_unconfirmed ? SECURITY_BOOT_SERVE_LKG_READ_ONLY : SECURITY_BOOT_RESTORE_LKG;
    case SECURITY_BACKEND_EMPTY:
        switch (legacy)
        {
        case SECURITY_LEGACY_VALID:
            return ota_unconfirmed ? SECURITY_BOOT_SERVE_LEGACY_READ_ONLY : SECURITY_BOOT_MIGRATE_LEGACY;
        case SECURITY_LEGACY_ERASED:
            return SECURITY_BOOT_SEED_FACTORY;
        case SECURITY_LEGACY_INVALID:
        default:
            return ota_unconfirmed ? SECURITY_BOOT_FAIL : SECURITY_BOOT_RESEED_CORRUPT;
        }
    case SECURITY_BACKEND_INDETERMINATE:
        return recovery_retried ? SECURITY_BOOT_FAIL : SECURITY_BOOT_RETRY_RECOVERY;
    case SECURITY_BACKEND_UNSUPPORTED:
        return SECURITY_BOOT_FAIL;
    case SECURITY_BACKEND_FATAL:
    default:
        if (legacy == SECURITY_LEGACY_VALID)
        {
            return ota_unconfirmed ? SECURITY_BOOT_SERVE_LEGACY_READ_ONLY : SECURITY_BOOT_RESET_AND_MIGRATE;
        }
        return ota_unconfirmed ? SECURITY_BOOT_FAIL : SECURITY_BOOT_RESET_AND_RESEED;
    }
}

const char *security_store_boot_action_to_string(security_boot_action_t action)
{
    switch (action)
    {
    case SECURITY_BOOT_USE_RUNNING:
        return "running";
    case SECURITY_BOOT_RESTORE_LKG:
        return "restored last-known-good";
    case SECURITY_BOOT_SERVE_LKG_READ_ONLY:
        return "last-known-good read-only";
    case SECURITY_BOOT_MIGRATE_LEGACY:
        return "migrated legacy store";
    case SECURITY_BOOT_SERVE_LEGACY_READ_ONLY:
        return "legacy store read-only";
    case SECURITY_BOOT_SEED_FACTORY:
        return "factory seed";
    case SECURITY_BOOT_RESEED_CORRUPT:
        return "corrupt store reseeded";
    case SECURITY_BOOT_RESET_AND_RESEED:
        return "unrecoverable store reset and reseeded";
    case SECURITY_BOOT_RESET_AND_MIGRATE:
        return "interrupted migration reset and migrated";
    case SECURITY_BOOT_RETRY_RECOVERY:
        return "recovery retry";
    case SECURITY_BOOT_FAIL:
    default:
        return "failed";
    }
}

/** @brief Reads a little-endian-host uint32 at @p offset without alignment assumptions. */
static uint32_t security_store_read_u32(const uint8_t *region, size_t offset)
{
    uint32_t value;
    memcpy(&value, region + offset, sizeof(value));
    return value;
}

security_legacy_state_t security_store_v1_classify(const uint8_t *region, size_t size)
{
    uint16_t version;

    if (region == NULL || size < sizeof(security_store_v1_t))
    {
        return SECURITY_LEGACY_INVALID;
    }

    {
        bool erased = true;
        for (size_t i = 0u; i < sizeof(security_store_v1_t); ++i)
        {
            if (region[i] != 0xFFu)
            {
                erased = false;
                break;
            }
        }
        if (erased)
        {
            return SECURITY_LEGACY_ERASED;
        }
    }

    memcpy(&version, region + offsetof(security_store_v1_t, version), sizeof(version));
    if (security_store_read_u32(region, offsetof(security_store_v1_t, magic)) != SECURITY_STORE_V1_MAGIC ||
        version != SECURITY_STORE_V1_VERSION ||
        security_store_read_u32(region, offsetof(security_store_v1_t, local_certificate_length)) >
            SECURITY_SERVICE_CERT_MAX_LEN ||
        security_store_read_u32(region, offsetof(security_store_v1_t, private_key_length)) >
            SECURITY_SERVICE_KEY_MAX_LEN ||
        security_store_read_u32(region, offsetof(security_store_v1_t, trust_list_length)) >
            SECURITY_SERVICE_TRUST_LIST_MAX_LEN)
    {
        return SECURITY_LEGACY_INVALID;
    }

    return security_store_crc32(region, offsetof(security_store_v1_t, crc32)) ==
                   security_store_read_u32(region, offsetof(security_store_v1_t, crc32))
               ? SECURITY_LEGACY_VALID
               : SECURITY_LEGACY_INVALID;
}

bool security_store_v2_is_valid(const security_store_v2_t *record, size_t payload_size)
{
    if (record == NULL || payload_size != sizeof(*record))
    {
        return false;
    }

    if (record->magic != SECURITY_STORE_V2_MAGIC || record->version != SECURITY_STORE_V2_VERSION)
    {
        return false;
    }

    if (record->local_certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        record->private_key_length > SECURITY_SERVICE_KEY_MAX_LEN ||
        record->trust_list_length > SECURITY_SERVICE_TRUST_LIST_MAX_LEN ||
        record->fallback_certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        record->fallback_private_key_length > SECURITY_SERVICE_KEY_MAX_LEN)
    {
        return false;
    }

    if (record->identity_state != SECURITY_IDENTITY_STATE_CONFIRMED &&
        record->identity_state != SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION)
    {
        return false;
    }

    /* A confirmed record never carries a fallback identity, and a pending one
     * always does: anything else is not a state any writer produces. */
    if ((record->identity_state == SECURITY_IDENTITY_STATE_CONFIRMED) !=
        (record->fallback_certificate_length == 0u && record->fallback_private_key_length == 0u))
    {
        return false;
    }

    return record->identity_rotation_result <= (uint32_t)SECURITY_IDENTITY_ROTATION_REVERTED;
}

void security_store_v2_init(security_store_v2_t *record)
{
    if (record == NULL)
    {
        return;
    }

    memset(record, 0, sizeof(*record));
    record->magic = SECURITY_STORE_V2_MAGIC;
    record->version = SECURITY_STORE_V2_VERSION;
    record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_CONFIRMED;
}

bool security_store_v2_from_v1(security_store_v2_t *out,
                               const security_store_v1_t *legacy,
                               uint32_t active_identity_generation,
                               uint32_t pending_identity_generation,
                               uint32_t active_trust_generation,
                               uint32_t pending_trust_generation)
{
    if (out == NULL || legacy == NULL ||
        security_store_v1_classify((const uint8_t *)legacy, sizeof(*legacy)) != SECURITY_LEGACY_VALID)
    {
        return false;
    }

    security_store_v2_init(out);
    out->local_certificate_length = legacy->local_certificate_length;
    out->private_key_length = legacy->private_key_length;
    out->trust_list_length = legacy->trust_list_length;
    out->trust_list_version = legacy->trust_list_version;
    memcpy(out->users, legacy->users, sizeof(out->users));
    memcpy(out->local_certificate, legacy->local_certificate, sizeof(out->local_certificate));
    memcpy(out->private_key, legacy->private_key, sizeof(out->private_key));
    memcpy(out->trust_list, legacy->trust_list, sizeof(out->trust_list));
    /* A legacy pending identity generation describes an identity v0.6.0
     * already wrote over the old one (no fallback exists): it is the stored
     * identity, so it becomes active rather than a pending rotation. */
    out->active_identity_generation = pending_identity_generation > active_identity_generation
                                          ? pending_identity_generation
                                          : active_identity_generation;
    out->pending_identity_generation = 0u;
    out->last_identity_generation = out->active_identity_generation;
    out->active_trust_generation = active_trust_generation;
    out->pending_trust_generation = pending_trust_generation;
    return true;
}

bool security_store_v2_install_identity(security_store_v2_t *record,
                                        const uint8_t *certificate,
                                        size_t certificate_length,
                                        const uint8_t *private_key,
                                        size_t private_key_length)
{
    const bool had_identity = record != NULL && record->local_certificate_length > 0u &&
                              record->private_key_length > 0u;
    uint32_t generation;

    if (record == NULL || certificate == NULL || private_key == NULL ||
        certificate_length == 0u || certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        private_key_length == 0u || private_key_length > SECURITY_SERVICE_KEY_MAX_LEN)
    {
        return false;
    }

    generation = record->last_identity_generation;
    if (record->active_identity_generation > generation)
    {
        generation = record->active_identity_generation;
    }
    if (record->pending_identity_generation > generation)
    {
        generation = record->pending_identity_generation;
    }
    if (generation == UINT32_MAX)
    {
        return false;
    }
    generation += 1u;

    if (had_identity && record->identity_state == SECURITY_IDENTITY_STATE_CONFIRMED)
    {
        memset(record->fallback_certificate, 0, sizeof(record->fallback_certificate));
        memset(record->fallback_private_key, 0, sizeof(record->fallback_private_key));
        memcpy(record->fallback_certificate, record->local_certificate, record->local_certificate_length);
        memcpy(record->fallback_private_key, record->private_key, record->private_key_length);
        record->fallback_certificate_length = record->local_certificate_length;
        record->fallback_private_key_length = record->private_key_length;
    }

    memset(record->local_certificate, 0, sizeof(record->local_certificate));
    memset(record->private_key, 0, sizeof(record->private_key));
    memcpy(record->local_certificate, certificate, certificate_length);
    memcpy(record->private_key, private_key, private_key_length);
    record->local_certificate_length = (uint32_t)certificate_length;
    record->private_key_length = (uint32_t)private_key_length;
    record->last_identity_generation = generation;

    if (had_identity)
    {
        record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION;
        record->pending_identity_generation = generation;
        record->identity_rotation_result = (uint32_t)SECURITY_IDENTITY_ROTATION_PENDING;
    }
    else
    {
        record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_CONFIRMED;
        record->active_identity_generation = generation;
        record->pending_identity_generation = 0u;
    }
    return true;
}

bool security_store_v2_provision_identity(security_store_v2_t *record,
                                          const uint8_t *certificate,
                                          size_t certificate_length,
                                          const uint8_t *private_key,
                                          size_t private_key_length)
{
    if (record == NULL || certificate == NULL || private_key == NULL ||
        certificate_length == 0u || certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        private_key_length == 0u || private_key_length > SECURITY_SERVICE_KEY_MAX_LEN)
    {
        return false;
    }

    /* Start from "no identity" so install_identity commits it CONFIRMED. */
    memset(record->fallback_certificate, 0, sizeof(record->fallback_certificate));
    memset(record->fallback_private_key, 0, sizeof(record->fallback_private_key));
    record->fallback_certificate_length = 0u;
    record->fallback_private_key_length = 0u;
    record->local_certificate_length = 0u;
    record->private_key_length = 0u;
    record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_CONFIRMED;
    return security_store_v2_install_identity(record, certificate, certificate_length,
                                              private_key, private_key_length);
}

bool security_store_v2_confirm_identity(security_store_v2_t *record)
{
    if (record == NULL)
    {
        return false;
    }

    if (record->identity_state == SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION)
    {
        memset(record->fallback_certificate, 0, sizeof(record->fallback_certificate));
        memset(record->fallback_private_key, 0, sizeof(record->fallback_private_key));
        record->fallback_certificate_length = 0u;
        record->fallback_private_key_length = 0u;
        if (record->pending_identity_generation > record->active_identity_generation)
        {
            record->active_identity_generation = record->pending_identity_generation;
        }
        record->pending_identity_generation = 0u;
        record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_CONFIRMED;
        record->identity_rotation_result = (uint32_t)SECURITY_IDENTITY_ROTATION_CONFIRMED;
        return true;
    }

    if (record->active_identity_generation == 0u && record->pending_identity_generation == 0u &&
        record->local_certificate_length > 0u && record->private_key_length > 0u)
    {
        record->active_identity_generation = record->last_identity_generation + 1u;
        record->last_identity_generation = record->active_identity_generation;
        return true;
    }

    return false;
}

bool security_store_v2_revert_identity(security_store_v2_t *record)
{
    if (record == NULL || record->identity_state != SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION ||
        record->fallback_certificate_length == 0u || record->fallback_private_key_length == 0u)
    {
        return false;
    }

    memset(record->local_certificate, 0, sizeof(record->local_certificate));
    memset(record->private_key, 0, sizeof(record->private_key));
    memcpy(record->local_certificate, record->fallback_certificate, record->fallback_certificate_length);
    memcpy(record->private_key, record->fallback_private_key, record->fallback_private_key_length);
    record->local_certificate_length = record->fallback_certificate_length;
    record->private_key_length = record->fallback_private_key_length;
    memset(record->fallback_certificate, 0, sizeof(record->fallback_certificate));
    memset(record->fallback_private_key, 0, sizeof(record->fallback_private_key));
    record->fallback_certificate_length = 0u;
    record->fallback_private_key_length = 0u;
    record->pending_identity_generation = 0u;
    record->identity_state = (uint16_t)SECURITY_IDENTITY_STATE_CONFIRMED;
    record->identity_rotation_result = (uint32_t)SECURITY_IDENTITY_ROTATION_REVERTED;
    return true;
}

bool security_store_v2_set_trust_list(security_store_v2_t *record,
                                      const uint8_t *trust_list,
                                      size_t trust_list_length)
{
    if (record == NULL || trust_list_length > SECURITY_SERVICE_TRUST_LIST_MAX_LEN ||
        (trust_list_length > 0u && trust_list == NULL) || record->trust_list_version == UINT32_MAX)
    {
        return false;
    }

    memset(record->trust_list, 0, sizeof(record->trust_list));
    if (trust_list_length > 0u)
    {
        memcpy(record->trust_list, trust_list, trust_list_length);
    }
    record->trust_list_length = (uint32_t)trust_list_length;
    record->trust_list_version += 1u;
    record->active_trust_generation = trust_list_length > 0u ? record->trust_list_version : 0u;
    record->pending_trust_generation = 0u;
    return true;
}

bool security_store_v2_advance_config_sequence(security_store_v2_t *record, uint32_t sequence)
{
    if (record == NULL || sequence <= record->config_package_sequence_floor)
    {
        return false;
    }
    record->config_package_sequence_floor = sequence;
    return true;
}
