/**
 * @file
 * @brief Small Flash-backed runtime/commissioning snapshot for the security
 * subsystem, independent of `security_service`'s own on-Flash store.
 *
 * Responsibilities:
 * - Owns a single `security_state_store_t` record in its own reserved Flash
 *   region (`OTA_LAYOUT_SECURITY_STATE_ORIGIN`, distinct from
 *   `security_service`'s `OTA_LAYOUT_SECURITY_STORE_ORIGIN`).
 * - Tracks commissioning mode, trust-list version, commissioning
 *   entered/deadline timestamps, and identity/trust "generation" counters
 *   (active vs. pending) used by the import services to detect whether a
 *   newly-imported identity/trust list has actually taken effect.
 *
 * Ownership (v0.6.1): generations and the trust-list version are owned by
 * `security_service`'s transactional v2 record and are committed atomically
 * with the identity/trust they describe. This region no longer stores them
 * authoritatively: `security_state_service_get_snapshot()` and
 * `security_state_service_get_trust_list_version()` read them through from
 * `security_service_get_generations()` once the security store is ready, and
 * report this region's legacy values only before that (migration input).
 * This region still owns the legacy commissioning snapshot (always closed)
 * and `last_security_fault_code`.
 *
 * Concurrency: no internal locking; single-task-context use assumed, same as
 * `security_service`. All mutators read-modify-write the whole
 * `security_state_store_t` record and erase+reprogram the entire reserved
 * region on every change (no in-place partial writes).
 */
#ifndef SERVICES_SECURITY_STATE_SERVICE_H
#define SERVICES_SECURITY_STATE_SERVICE_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Point-in-time copy of the persisted security-state record.
 *
 * `active_*_generation`/`pending_*_generation` are monotonically increasing
 * counters bumped by the identity/trust import services; "pending" tracks
 * the generation about to be applied (and is only meaningfully distinct from
 * "active" while an import is being staged/applied).
 */
typedef struct
{
    bool commissioning_mode;
    uint32_t trust_list_version;
    uint32_t commissioning_entered_epoch_s;
    /** Reserved for a future commissioning-mode timeout; not currently set to a non-zero value by any writer. */
    uint32_t commissioning_deadline_epoch_s;
    uint32_t active_identity_generation;
    uint32_t active_trust_generation;
    uint32_t pending_identity_generation;
    uint32_t pending_trust_generation;
    /** Reserved for a future fault-code field; not currently written by any caller in this codebase. */
    uint32_t last_security_fault_code;
} security_state_service_snapshot_t;

/**
 * @brief Loads the persisted security-state store, or seeds it with defaults
 * if absent/corrupt (invalid magic/version/CRC32).
 *
 * @param default_commissioning_mode Initial commissioning-mode value used
 * only when seeding a fresh store.
 * @param default_trust_list_version Initial trust-list-version value used
 * only when seeding a fresh store.
 * @return true if a valid store is now in place (existing or freshly
 * seeded); false on Flash commit failure.
 * @note Performs Flash erase/program via `flash_operation_coordinator` when
 * seeding.
 */
bool security_state_service_init(bool default_commissioning_mode,
                                 uint32_t default_trust_list_version);
/**
 * @brief Copies the full current state snapshot.
 * @return false if the store has not been initialized (`security_state_service_init()`
 * not yet called or failed) or @p out_snapshot is NULL.
 */
bool security_state_service_get_snapshot(security_state_service_snapshot_t *out_snapshot);
/** @return false if the store is not initialized. */
bool security_state_service_get_commissioning_mode(bool *out_enabled);
/**
 * @brief Sets commissioning mode and, when enabling, records
 * `commissioning_entered_epoch_s` from the current system time.
 * @return true without writing if the value is unchanged; false on Flash
 * commit failure or if the store is not initialized.
 * @note Performs a full Flash erase+program of the reserved region.
 */
bool security_state_service_set_commissioning_mode(bool enabled);
/**
 * @brief Trust-list version: read through from `security_service` once its
 * store is ready, otherwise this region's legacy value.
 * @return false if neither is available.
 */
bool security_state_service_get_trust_list_version(uint32_t *out_version);

/**
 * @brief Whether the legacy v1 security record was already migrated into the
 * transactional record (sticky flag, v0.6.1).
 * @return false if the region is not initialized or @p out_migrated is NULL.
 */
bool security_state_service_get_legacy_migrated(bool *out_migrated);

/**
 * @brief Sets the sticky legacy-migrated flag (one single-region write, only
 * when not yet set). After it, an empty transactional backend is treated as a
 * lost record, never as a reason to restore the stale legacy credentials.
 * @return true if set (or already set); false on unconfirmed OTA boot,
 * uninitialized region or Flash failure.
 */
bool security_state_service_mark_legacy_migrated(void);

#endif
