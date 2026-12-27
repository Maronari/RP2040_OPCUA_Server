/**
 * @file
 * @brief v0.6.1 remote configuration import gate: signed RP2CFG01 packages
 * and the unsigned-import policy (docs/releases/v0.6.1-signed-config-design.md).
 *
 * Validation order for a package (BeginConfigImport schemaVersion ==
 * CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION): import-session checks -> compiled
 * policy -> structure -> key -> ECDSA P-256 signature -> payload SHA-256 ->
 * hardware/firmware profile -> target productInstanceUri -> sequence above
 * the persisted floor -> inner JSON validation. The first failing stage is
 * the result. Nothing is written by validation.
 *
 * Unsigned imports (any other schemaVersion) are accepted only while the
 * Admin-opened commissioning window is open, or in TEST-ONLY firmware
 * (benchmark, resource-exhaustion, FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT);
 * otherwise UNSIGNED_REJECTED (owner decision D4).
 *
 * Ownership/concurrency: no state of its own. Callers serialize calls in the
 * OPC UA method context, as for config_import_service.
 */
#ifndef SERVICES_CONFIG_PACKAGE_SERVICE_H
#define SERVICES_CONFIG_PACKAGE_SERVICE_H

#include <stdbool.h>
#include <stdint.h>

#include "services/config_service.h"
#include "services/config_validate_service.h"

typedef enum
{
    CONFIG_PACKAGE_COMMIT_OK = 0,
    /** NULL candidate. Nothing written. */
    CONFIG_PACKAGE_COMMIT_INVALID_ARGUMENT,
    /** The sequence floor could not be advanced. Nothing written. */
    CONFIG_PACKAGE_COMMIT_SEQUENCE_FAILED,
    /** Floor advanced (sequence burnt) but the configuration was not committed. */
    CONFIG_PACKAGE_COMMIT_CONFIG_FAILED,
} config_package_commit_result_t;

/**
 * @brief Validates the staged import against the signed/unsigned policy.
 * @param out_report Filled for every outcome; optional.
 * @param out_candidate Written only on CONFIG_VALIDATE_RESULT_OK; optional.
 * @param out_sequence Package sequence on success, 0 for an accepted
 * unsigned import; optional.
 */
config_validate_service_result_t config_package_service_validate_imported(config_validate_service_report_t *out_report,
                                                                         device_profile_config_t *out_candidate,
                                                                         uint32_t *out_sequence);

/**
 * @brief Commits a candidate returned by config_package_service_validate_imported():
 * advances the sequence floor first when @p sequence is non-zero, then
 * config_service_replace_and_save(candidate, true).
 */
config_package_commit_result_t config_package_service_commit(const device_profile_config_t *candidate,
                                                             uint32_t sequence);

/** @return Stable text for @p result. */
const char *config_package_service_commit_result_to_string(config_package_commit_result_t result);

/** @return true when unsigned imports are currently accepted (D4). */
bool config_package_service_unsigned_import_allowed(void);

#endif
