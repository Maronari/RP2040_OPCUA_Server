/**
 * @file
 * @brief Implementation of the remote configuration import gate declared in
 * `services/config_package_service.h`.
 */
#include "services/config_package_service.h"

#include <stdio.h>
#include <string.h>

#include "ota/ota_verifier.h"
#include "services/config_package_format.h"
#include "services/config_signing_policy.h"
#include "services/security_service.h"
#include "services/ota_boot_window.h"

#ifndef CONFIG_IMPORT_ALLOW_UNSIGNED_DEVELOPMENT
#define CONFIG_IMPORT_ALLOW_UNSIGNED_DEVELOPMENT 0
#endif
#ifndef RP2_BENCHMARK_PROFILE_ENABLED
#define RP2_BENCHMARK_PROFILE_ENABLED 0
#endif
#ifndef RP2_RESOURCE_EXHAUSTION_TEST_ENABLED
#define RP2_RESOURCE_EXHAUSTION_TEST_ENABLED 0
#endif

bool config_package_service_unsigned_import_allowed(void)
{
#if CONFIG_IMPORT_ALLOW_UNSIGNED_DEVELOPMENT || RP2_BENCHMARK_PROFILE_ENABLED || RP2_RESOURCE_EXHAUSTION_TEST_ENABLED
    return true;
#else
    return security_service_is_commissioning_mode();
#endif
}

/** Runtime re-check of the compiled policy; CMake validates the same rules. */
static bool config_package_policy_usable(const config_signing_policy_t *policy)
{
    if (policy->key_count == 0u || policy->key_count > CONFIG_SIGNING_POLICY_KEY_LIMIT ||
        policy->hardware_profile_id[0] == '\0' || policy->firmware_profile_id[0] == '\0')
    {
        return false;
    }
    for (size_t index = 0u; index < policy->key_count; ++index)
    {
        if (policy->key_id[index] == 0u || policy->public_key_sec1[index][0] != 0x04u)
        {
            return false;
        }
        for (size_t other = 0u; other < index; ++other)
        {
            if (policy->key_id[other] == policy->key_id[index])
            {
                return false;
            }
        }
    }
    return true;
}

static config_validate_service_result_t config_package_reject(config_validate_service_report_t *out_report,
                                                              config_validate_service_result_t result,
                                                              uint32_t schema_version,
                                                              size_t payload_size,
                                                              uint32_t payload_crc32,
                                                              const char *message)
{
    config_validate_service_set_import_report(out_report,
                                              result,
                                              schema_version,
                                              (uint32_t)payload_size,
                                              payload_crc32,
                                              message);
    return result;
}

static config_validate_service_result_t config_package_map_verify(ota_verify_result_t result)
{
    switch (result)
    {
    case OTA_VERIFY_OK:
        return CONFIG_VALIDATE_RESULT_OK;
    case OTA_VERIFY_IMAGE_HASH_MISMATCH:
        return CONFIG_VALIDATE_RESULT_PAYLOAD_HASH_MISMATCH;
    case OTA_VERIFY_ALLOCATOR_BUSY:
        return CONFIG_VALIDATE_RESULT_VERIFIER_BUSY;
    case OTA_VERIFY_ALLOCATION_FAILED:
    case OTA_VERIFY_READER_FAILED:
        return CONFIG_VALIDATE_RESULT_INTERNAL_ERROR;
    default:
        return CONFIG_VALIDATE_RESULT_SIGNATURE_INVALID;
    }
}

static size_t find_signing_key(const config_signing_policy_t *policy, uint32_t key_id)
{
    for (size_t i = 0; i < policy->key_count; ++i)
        if (policy->key_id[i] == key_id)
            return i;
    return policy->key_count;
}

static bool package_matches_profile(const config_package_view_t *view, const config_signing_policy_t *policy)
{
    return strcmp(view->hardware_profile_id, policy->hardware_profile_id) == 0 &&
           strcmp(view->firmware_profile_id, policy->firmware_profile_id) == 0;
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_profile.h"
#include "psram_allocator.h"

static config_validate_service_result_t validate_graph_json(const config_package_view_t *view,
    config_import_identity_t identity, config_validate_service_report_t *report,
    device_profile_config_t *candidate, computed_table_t *table)
{
    char message[CONFIG_VALIDATE_SERVICE_MESSAGE_MAX_LEN] = "computed profile unavailable";
    device_profile_config_t *profile = candidate ? candidate : psram_calloc(1, sizeof(*profile));
    computed_table_t *definitions = table ? table : psram_calloc(1, sizeof(*definitions));
    config_validate_service_result_t result = CONFIG_VALIDATE_RESULT_INTERNAL_ERROR;
    if (profile && definitions)
        result = computed_profile_parse(view->payload, view->payload_size, profile, definitions,
                                        message, sizeof(message));
    if (!candidate && profile)
        psram_free(profile);
    if (!table && definitions)
        psram_free(definitions);
    config_validate_service_set_import_report(report, result, CONFIG_STORE_SCHEMA_VERSION_COMPUTED,
                                              identity.size, identity.crc32, message);
    return result;
}
#else
typedef void computed_table_t;
#endif

static config_validate_service_result_t config_package_validate_signed(const uint8_t *package,
                                                                       size_t package_size,
                                                                       uint32_t package_crc32,
                                                                       config_validate_service_report_t *out_report,
                                                                       device_profile_config_t *out_candidate,
                                                                       uint32_t *out_sequence, computed_table_t *table)
{
    (void)table;
    config_signing_policy_t policy;
    config_package_view_t view;
    config_package_parse_result_t parse_result;
    config_validate_service_result_t result;
    const device_profile_config_t *running = config_service_get();
    uint32_t floor = 0u;
    char message[CONFIG_VALIDATE_SERVICE_MESSAGE_MAX_LEN];
    const uint32_t marker = CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION;

    if (!config_signing_policy_get(&policy) || !config_package_policy_usable(&policy))
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_NO_CONFIG_KEYS, marker, package_size,
                                     package_crc32, "no configuration signing key is provisioned");
    }

    parse_result = config_package_parse(package, package_size, &view);
    if (parse_result != CONFIG_PACKAGE_PARSE_OK)
    {
        (void)snprintf(message, sizeof(message), "configuration package rejected: %s",
                       config_package_parse_result_to_string(parse_result));
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_PACKAGE_INVALID, marker, package_size,
                                     package_crc32, message);
    }

    const size_t key_index = find_signing_key(&policy, view.key_id);
    if (key_index == policy.key_count)
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_UNKNOWN_KEY, marker, package_size,
                                     package_crc32, "configuration package key is not trusted");
    }

    result = config_package_map_verify(ota_verify_detached_p256(view.signed_bytes,
                                                                CONFIG_PACKAGE_SIGNED_BYTES,
                                                                view.signature_r,
                                                                view.signature_s,
                                                                policy.public_key_sec1[key_index],
                                                                view.payload,
                                                                view.payload_size,
                                                                view.payload_sha256));
    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return config_package_reject(out_report, result, marker, package_size, package_crc32,
                                     result == CONFIG_VALIDATE_RESULT_VERIFIER_BUSY
                                         ? "signature verifier busy; retry"
                                         : "configuration package authentication failed");
    }

    /* Only authenticated fields are compared from here on. */
    if (!package_matches_profile(&view, &policy))
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_INCOMPATIBLE_PROFILE, marker, package_size,
                                     package_crc32, "configuration package is for another hardware/firmware profile");
    }
    if (running == NULL ||
        strncmp(view.target_device, running->product_instance_uri, sizeof(running->product_instance_uri)) != 0)
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_WRONG_TARGET, marker, package_size,
                                     package_crc32, "configuration package is for another device");
    }
    if (!security_service_get_config_sequence_floor(&floor))
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_INTERNAL_ERROR, marker, package_size,
                                     package_crc32, "configuration sequence floor unavailable");
    }
    if (view.sequence <= floor)
    {
        (void)snprintf(message, sizeof(message), "configuration package sequence %lu not above %lu",
                       (unsigned long)view.sequence, (unsigned long)floor);
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_REPLAYED, marker, package_size,
                                     package_crc32, message);
    }
    if (view.payload[0] != (uint8_t)'{')
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_PACKAGE_INVALID, marker, package_size,
                                     package_crc32, "configuration package payload is not a JSON object");
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (view.payload_schema_version == CONFIG_STORE_SCHEMA_VERSION_COMPUTED)
        result = validate_graph_json(&view, (config_import_identity_t){(uint32_t)package_size, package_crc32},
                                     out_report, out_candidate, table);
    else
#endif
    result = config_validate_service_validate_payload(view.payload,
                                                      view.payload_size,
                                                      view.payload_schema_version,
                                                      (config_import_identity_t){(uint32_t)package_size, package_crc32},
                                                      out_report,
                                                      out_candidate);
    if (out_sequence != NULL)
        *out_sequence = result == CONFIG_VALIDATE_RESULT_OK ? view.sequence : 0u;
    return result;
}

config_validate_service_result_t config_package_service_validate_imported(config_validate_service_report_t *out_report,
                                                                         device_profile_config_t *out_candidate,
                                                                         uint32_t *out_sequence)
{
    const uint8_t *payload = NULL;
    size_t payload_size = 0u;
    uint32_t payload_crc32 = 0u;
    uint32_t schema_version = 0u;
    config_validate_service_result_t result;

    if (out_sequence != NULL)
    {
        *out_sequence = 0u;
    }
    result = config_validate_service_check_import_session(out_report, &payload, &payload_size, &payload_crc32,
                                                          &schema_version);
    if (result != CONFIG_VALIDATE_RESULT_OK)
    {
        return result;
    }

    if (schema_version == CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION)
    {
        return config_package_validate_signed(payload, payload_size, payload_crc32, out_report, out_candidate,
                                              out_sequence, NULL);
    }

    /* Only the legacy schema may use a commissioning exception. Reject
     * an unspecified schema too, before JSON auto-detection can select 2. */
    if (schema_version != CONFIG_STORE_SCHEMA_VERSION_CURRENT || !config_package_service_unsigned_import_allowed())
    {
        return config_package_reject(out_report, CONFIG_VALIDATE_RESULT_UNSIGNED_REJECTED, schema_version,
                                     payload_size, payload_crc32,
                                     "unsigned configuration import requires an open commissioning window");
    }
    return config_validate_service_validate_payload(payload, payload_size, schema_version,
        (config_import_identity_t){(uint32_t)payload_size, payload_crc32}, out_report, out_candidate);
}

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
/* Re-open the signed bytes at commit, so a detached or edited candidate
 * cannot supply a different definition table or bypass authorization. */
static config_package_commit_result_t commit_graph(const device_profile_config_t *candidate, uint32_t sequence)
{
    const uint8_t *payload = NULL;
    size_t size = 0;
    uint32_t crc, marker, verified = 0;
    config_validate_service_report_t report;
    if (!sequence || config_validate_service_check_import_session(&report, &payload, &size, &crc, &marker) !=
        CONFIG_VALIDATE_RESULT_OK || marker != CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION)
        return CONFIG_PACKAGE_COMMIT_INVALID_ARGUMENT;
    computed_table_t *table = psram_calloc(1, sizeof(*table));
    device_profile_config_t *copy = psram_calloc(1, sizeof(*copy));
    bool ok = table && copy &&
        config_package_validate_signed(payload, size, crc, &report, copy, &verified, table) == CONFIG_VALIDATE_RESULT_OK &&
        verified == sequence && !memcmp(copy, candidate, sizeof(*copy));
    if (copy)
        psram_free(copy);
    if (ok)
        ok = config_service_apply_computed(candidate, table, sequence, security_service_advance_config_sequence_floor);
    if (table)
        psram_free(table);
    return ok ? CONFIG_PACKAGE_COMMIT_OK : CONFIG_PACKAGE_COMMIT_CONFIG_FAILED;
}
#endif

config_package_commit_result_t config_package_service_commit(const device_profile_config_t *candidate,
                                                             uint32_t sequence)
{
    if (candidate == NULL || (sequence == 0u && config_profile_schema(candidate) != CONFIG_STORE_SCHEMA_VERSION_CURRENT))
    {
        return CONFIG_PACKAGE_COMMIT_INVALID_ARGUMENT;
    }
    if (ota_boot_window_is_unconfirmed())
        return CONFIG_PACKAGE_COMMIT_CONFIG_FAILED;
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (computed_profile_uses(candidate, COMPUTED_DRIVER_ID))
        return commit_graph(candidate, sequence);
#endif
    /* Floor first: an interruption burns the sequence but never re-enables
     * an accepted package (D5). */
    if (sequence != 0u && !security_service_advance_config_sequence_floor(sequence))
    {
        return CONFIG_PACKAGE_COMMIT_SEQUENCE_FAILED;
    }
    if (!config_service_replace_and_save(candidate, true))
    {
        return CONFIG_PACKAGE_COMMIT_CONFIG_FAILED;
    }
    return CONFIG_PACKAGE_COMMIT_OK;
}

const char *config_package_service_commit_result_to_string(config_package_commit_result_t result)
{
    switch (result)
    {
    case CONFIG_PACKAGE_COMMIT_OK:
        return "imported configuration applied";
    case CONFIG_PACKAGE_COMMIT_INVALID_ARGUMENT:
        return "invalid imported configuration candidate";
    case CONFIG_PACKAGE_COMMIT_SEQUENCE_FAILED:
        return "failed to record configuration package sequence";
    case CONFIG_PACKAGE_COMMIT_CONFIG_FAILED:
        return "failed to persist imported configuration";
    default:
        return "unknown configuration commit result";
    }
}
