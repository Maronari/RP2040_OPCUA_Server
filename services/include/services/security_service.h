/**
 * @file
 * @brief Central OPC UA security coordinator: device identity, trust list,
 * local user accounts and commissioning mode.
 *
 * Responsibilities:
 * - Owns the single Flash-resident `security_service_store_t` record
 *   (device certificate/private key, trust list bytes, up to
 *   `SECURITY_SERVICE_MAX_USERS` user accounts) at
 *   `OTA_LAYOUT_SECURITY_STORE_ORIGIN`.
 * - Bootstraps a default `admin`/`admin` account on first boot or if no
 *   enabled admin account survives (see `security_service.c:645`).
 * - Verifies/authenticates local users with salted SHA-256 password hashes
 *   and applies exponential login backoff per username (and for unknown
 *   usernames, to avoid leaking which usernames exist).
 * - Mirrors trust-list-version / generation counters into
 *   `security_state_service` (`security_service.c`) so that other security
 *   modules do not need to parse this store directly. The commissioning
 *   window is deliberately runtime-only and is never restored from this
 *   Flash-backed diagnostic snapshot.
 * - Emits an audit trail (`security_service_audit_log`) for login,
 *   certificate and trust-list mutations.
 *
 * Ownership: this module owns the on-Flash security store and all runtime
 * login-throttling state. `security_state_service` owns the smaller,
 * independently-committed runtime/commissioning snapshot that this module
 * keeps in sync after every store mutation.
 *
 * Concurrency: no internal locking. All public functions are expected to
 * run from a single task context (`InitTask` at boot via
 * `security_service_init()`, then whichever task services OPC UA security
 * callbacks/config-service commands). Flash writes go through
 * `flash_operation_coordinator`, which itself serializes concurrent
 * Flash access; this module does not itself guard against concurrent
 * callers mutating the store.
 */
#ifndef SERVICES_SECURITY_SERVICE_H
#define SERVICES_SECURITY_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "services/security_certificate_validity.h"

#define SECURITY_SERVICE_MAX_USERS 8u
#define SECURITY_SERVICE_USERNAME_MAX_LEN 32u
#define SECURITY_SERVICE_SALT_LEN 16u
#define SECURITY_SERVICE_PASSWORD_HASH_LEN 32u
/* v0.6.1 P2 (docs/security-operations-policy.md): minimum length of a new or
 * changed password.  Stored records are verified at any length 1..128, so
 * existing accounts keep working; the factory seed is exempt and blocked by P1. */
#define SECURITY_SERVICE_PASSWORD_MIN_LEN 8u
#define SECURITY_SERVICE_PASSWORD_MAX_LEN 128u
#define SECURITY_SERVICE_CERT_MAX_LEN 3072u
#define SECURITY_SERVICE_KEY_MAX_LEN 3072u
#define SECURITY_SERVICE_TRUST_LIST_MAX_LEN 2048u
#define SECURITY_SERVICE_CERT_THUMBPRINT_LEN 40u
/** Fixed, non-configurable commissioning window requested by the v0.6.1 policy. */
#define SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS 900u

/** Local-user role, persisted per user record and returned by authentication. */
typedef enum
{
    SECURITY_ROLE_VIEWER = 0,
    SECURITY_ROLE_OPERATOR = 1,
    SECURITY_ROLE_SERVICE = 2,
    SECURITY_ROLE_ADMIN = 3
} security_user_role_t;

/** Outcome of `security_service_authenticate_user()`. */
typedef enum
{
    SECURITY_AUTH_RESULT_SUCCESS = 0,
    SECURITY_AUTH_RESULT_INVALID_CREDENTIALS = 1,
    /** Username (or the unknown-username bucket) is under login backoff; see @ref out_retry_after_ms. */
    SECURITY_AUTH_RESULT_LOCKED_OUT = 2
} security_auth_result_t;

/**
 * @brief Non-owning view into a byte blob stored inside the Flash-resident
 * security store (device certificate, private key, or trust list).
 *
 * @note `data` points directly into the current record (the XIP-mapped
 * backend role, or a RAM conversion of the legacy record during an
 * unconfirmed OTA boot). It is only valid until the next mutating
 * `security_service_*` call or `security_service_init()`, which may erase or
 * free the bytes it points to. Callers must copy (as the inspected consumers
 * do, in OpcUaTask) and never retain the pointer across such a call.
 */
typedef struct
{
    const uint8_t *data;
    size_t length;
} security_service_blob_view_t;

/**
 * @brief Audit-event sink registered via `security_service_set_audit_callback()`.
 *
 * Invoked synchronously, in the caller's task context, from
 * `security_service_audit_log()` after the event has already been printed
 * to stdout. Must not block indefinitely or perform long-running Flash/OPC UA
 * work, since it runs inline with whatever security operation triggered it.
 *
 * @param event Short machine-readable event name (e.g. "login", "trust-list-update").
 * @param actor Username or "system" performing the action.
 * @param subject Object of the action (e.g. "session", "device-identity", "trust-list").
 * @param success Whether the action succeeded.
 * @param details Optional free-form detail string, may be NULL/empty.
 * @param context Opaque pointer supplied at registration time.
 */
typedef void (*security_service_audit_callback_t)(const char *event,
                                                  const char *actor,
                                                  const char *subject,
                                                  bool success,
                                                  const char *details,
                                                  void *context);

/**
 * @brief Loads, migrates or bootstraps the transactional security record
 * (docs/releases/v0.6.1-rotation-design.md, section 3.4).
 *
 * Recovers the security backend (identity slot 1 + trust slot 0) and decides
 * with `security_store_boot_decide()`: use RUNNING; restore LAST_KNOWN_GOOD
 * after an interrupted write; migrate a valid legacy v1 record (identity slot
 * 0, never erased); seed the bootstrap `admin`/`admin` store on never
 * provisioned Flash; or, on genuine corruption, reseed it with an audit entry
 * (owner decision D4). During an unconfirmed OTA boot nothing is written: a
 * valid LAST_KNOWN_GOOD or legacy record is served read-only and unusable
 * storage fails init. A committed record this image cannot decode (for
 * example a newer format) fails init instead of being overwritten.
 *
 * @return true if a valid record is in place; false otherwise (see above, or
 * Flash/allocation failure).
 *
 * @pre Must be called once, before any other `security_service_*` function,
 * typically from `InitTask` (see `app/basic_profile/main.c:491`).
 * @note Performs backend Flash writes only on confirmed boots.
 */
bool security_service_init(void);

/** @return true if a non-empty device certificate and private key are stored. */
bool security_service_has_device_identity(void);
/**
 * @brief Stores a device certificate/private key pair only if no identity is
 * currently present; a no-op (success) if one already exists.
 *
 * @param certificate DER/PEM certificate bytes, `1..SECURITY_SERVICE_CERT_MAX_LEN`.
 * @param certificate_length Length of @p certificate in bytes.
 * @param private_key DER/PEM private key bytes, `1..SECURITY_SERVICE_KEY_MAX_LEN`.
 * @param private_key_length Length of @p private_key in bytes.
 * @return true if an identity is now present (either pre-existing or freshly
 * seeded); false on invalid arguments or Flash commit failure.
 * @note Commits a full store image to Flash on the seeding path.
 */
bool security_service_seed_device_identity_if_missing(const uint8_t *certificate,
                                                      size_t certificate_length,
                                                      const uint8_t *private_key,
                                                      size_t private_key_length);
/**
 * @brief v0.6.1 P5 (docs/security-operations-policy.md): stores a build-time
 * trust list only while the stored trust list is empty; a non-empty stored
 * trust list (for example one imported remotely) is never replaced.
 * @return true if a trust list is now present (pre-existing or seeded);
 * false on invalid arguments, unconfirmed OTA boot or commit failure.
 */
bool security_service_seed_trust_list_if_empty(const uint8_t *trust_list, size_t trust_list_length);
/**
 * @brief Unconditionally overwrites the stored device certificate/private key.
 *
 * @param certificate DER/PEM certificate bytes, `1..SECURITY_SERVICE_CERT_MAX_LEN`.
 * @param certificate_length Length of @p certificate in bytes.
 * @param private_key DER/PEM private key bytes, `1..SECURITY_SERVICE_KEY_MAX_LEN`.
 * @param private_key_length Length of @p private_key in bytes.
 * Atomic rotation (v0.6.1): when an identity already exists, the new one is
 * committed PENDING_CONFIRMATION together with the previous confirmed
 * identity as fallback and a new pending generation. The next successful
 * secure server start confirms it (`security_service_confirm_device_identity()`);
 * a failed one restores the fallback once
 * (`security_service_revert_unconfirmed_identity()`). Without a current
 * identity it is installed confirmed.
 * @return true on success; false on invalid arguments, unconfirmed OTA boot
 * or Flash commit failure (previous record unchanged).
 * @note Emits a "certificate-update" audit log entry on success.
 */
bool security_service_set_device_identity(const uint8_t *certificate,
                                          size_t certificate_length,
                                          const uint8_t *private_key,
                                          size_t private_key_length);
/**
 * @brief Installs a build-time/USB-provisioned identity, or re-encodes the
 * same identity, as CONFIRMED without a fallback (not a remote rotation).
 * Clears any pending rotation. Boot-time provisioning uses this so that a
 * provisioned identity never re-enters the pending/revert cycle on every boot.
 * @return false on invalid arguments, unconfirmed OTA boot or commit failure.
 */
bool security_service_provision_device_identity(const uint8_t *certificate,
                                                size_t certificate_length,
                                                const uint8_t *private_key,
                                                size_t private_key_length);
/**
 * @brief Returns a view of the stored device certificate.
 * @param out_view Receives a pointer/length into the Flash-mapped store; see
 * @ref security_service_blob_view_t lifetime note.
 * @return false if no certificate is stored or the store is not ready.
 */
bool security_service_get_device_certificate(security_service_blob_view_t *out_view);
/**
 * @brief Returns a view of the stored device private key.
 * @param out_view Receives a pointer/length into the Flash-mapped store; see
 * @ref security_service_blob_view_t lifetime note.
 * @return false if no private key is stored or the store is not ready.
 */
bool security_service_get_device_private_key(security_service_blob_view_t *out_view);
/**
 * @brief Returns a view of the stored PKI trust list (concatenated trusted
 * certificate bytes, PEM or DER).
 * @param out_view Receives a pointer/length into the Flash-mapped store.
 * @return false if the trust list is empty or the store is not ready.
 */
bool security_service_get_trust_list(security_service_blob_view_t *out_view);
/**
 * @brief Replaces the stored trust list and bumps `trust_list_version`.
 *
 * Passing `trust_list == NULL` or `trust_list_length == 0` clears the trust
 * list. It never opens commissioning: production provisioning is through the
 * separately authorized, finite commissioning window. No-op (returns true
 * without writing) if the supplied bytes are byte-identical to the current
 * trust list.
 *
 * @param trust_list New trust list bytes, or NULL to clear.
 * @param trust_list_length Length of @p trust_list, `<= SECURITY_SERVICE_TRUST_LIST_MAX_LEN`.
 * @return true on success; false if too large, unconfirmed OTA boot, or the
 * Flash commit fails (previous record unchanged). The list, its version and
 * the trust generations commit as one record.
 * @note Emits a "trust-list-update" audit log entry on success.
 */
bool security_service_set_trust_list(const uint8_t *trust_list, size_t trust_list_length);
/**
 * @brief Reads the trust list version counter from the current record.
 * @return false if the store is not ready.
 */
bool security_service_get_trust_list_version(uint32_t *out_version);

/** @brief Generation metadata owned by the security record (read-through source for security_state_service). */
typedef struct
{
    uint32_t trust_list_version;
    uint32_t active_identity_generation;
    uint32_t pending_identity_generation;
    uint32_t active_trust_generation;
    uint32_t pending_trust_generation;
    /** A rotated identity is active but not yet confirmed by a secure server start. */
    bool identity_pending_confirmation;
    /** security_identity_rotation_result_t of the most recent rotation. */
    uint32_t identity_rotation_result;
    /** The current record is served without being the writable RUNNING record (unconfirmed OTA boot). */
    bool store_read_only;
} security_service_generations_t;

/** @return false if @p out_generations is NULL or the store is not ready. */
bool security_service_get_generations(security_service_generations_t *out_generations);

/**
 * @brief Reads the highest accepted signed-configuration sequence (v0.6.1 D5).
 * @return false if @p out_floor is NULL or the store is not ready.
 */
bool security_service_get_config_sequence_floor(uint32_t *out_floor);

/**
 * @brief Commits @p sequence as the new floor in one security-store
 * transaction. Called before the configuration commit, so an interruption
 * burns the sequence but never re-enables an accepted package.
 * @return false (nothing written) if the store is not ready, the OTA boot is
 * unconfirmed, @p sequence does not exceed the floor, allocation fails, or
 * the commit fails.
 */
bool security_service_advance_config_sequence_floor(uint32_t sequence);

/**
 * @brief Confirms the current identity after a successful secure server start:
 * clears the fallback identity of a pending rotation and promotes its
 * generation (or assigns generation 1 to an identity that never had one).
 * @return true if there was nothing to confirm or the confirmation committed;
 * false if the store is not ready, the OTA boot is unconfirmed, or the commit
 * failed (the rotation stays pending).
 * @note Caller: OpcUaTask, after `UA_Server_run_startup()` succeeded.
 */
bool security_service_confirm_device_identity(void);

/**
 * @brief One-shot recovery when a pending rotated identity cannot start the
 * secure server: restores the fallback identity in one transaction and records
 * the rotation as reverted. The restored record is confirmed, so a second call
 * returns false; there is no automatic retry of the rejected identity.
 * @return true only if a pending rotation was reverted and committed.
 * @note Caller: OpcUaTask, on secure configuration or server startup failure.
 */
bool security_service_revert_unconfirmed_identity(void);

/** @return Stable text of the boot action the last `security_service_init()` took; never NULL. */
const char *security_service_store_boot_action_to_string(void);

/**
 * @brief Reports whether the commissioning window is open now.
 *
 * This is a runtime-only finite window. It is false on every MCU boot and
 * never becomes true merely because a trust list is empty or legacy Flash
 * records contain a commissioning flag. It also reports false as soon as
 * the monotonic deadline is reached, even before
 * security_service_expire_commissioning_window() consumes the closing edge.
 *
 * @note Commissioning state is owned by the OPC UA server task: the method
 * callbacks, endpoint configuration and the server loop's expiry poll all
 * run there. Other tasks must not call the commissioning functions.
 */
bool security_service_is_commissioning_mode(void);

/** Deterministic outcome of security_service_request_commissioning(). */
typedef enum
{
    /** The window was closed and is now open for the fixed duration. */
    SECURITY_COMMISSIONING_RESULT_OPENED = 0,
    /** The window was already open; its original deadline is unchanged. */
    SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN,
    /** The window was open and is now closed. */
    SECURITY_COMMISSIONING_RESULT_CLOSED,
    /** The window was already closed; nothing changed. */
    SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED,
    /** Open refused: the security store is not initialized. */
    SECURITY_COMMISSIONING_RESULT_STORE_UNAVAILABLE,
    /** Open refused: an OTA candidate boot is still unconfirmed. */
    SECURITY_COMMISSIONING_RESULT_OTA_UNCONFIRMED,
    /** Open refused: the monotonic deadline would overflow. */
    SECURITY_COMMISSIONING_RESULT_CLOCK_LIMIT,
    /** Open refused: the previous window expired and its strict-endpoint
     *  rebuild has not run yet; retry after the server restart. */
    SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING
} security_commissioning_result_t;

/**
 * @brief Opens or closes the commissioning window.
 *
 * Opening requires an initialized store and a confirmed OTA boot window. It
 * opens exactly `SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS` from the
 * monotonic boot clock (`time_us_64()`, independent of RTC/SNTP) and never
 * extends an already-open window. Closing is always permitted because it
 * only removes permissive endpoint state. Neither operation writes Flash.
 * The caller is responsible for authorization and must rebuild the endpoint
 * configuration only for the OPENED and CLOSED transitions.
 */
security_commissioning_result_t security_service_request_commissioning(bool open);

/** @brief True for the results that changed the window (OPENED/CLOSED). */
bool security_service_commissioning_result_changed(security_commissioning_result_t result);

/** @brief True when the requested final state holds (changed or already in it). */
bool security_service_commissioning_result_succeeded(security_commissioning_result_t result);

/** @brief Stable lower-case text for audit and event details. */
const char *security_service_commissioning_result_to_string(security_commissioning_result_t result);
/**
 * @brief Closes an expired commissioning window.
 *
 * Uses the monotonic boot clock. Unlike an explicit transition it always
 * closes the window, including while an OTA candidate remains unconfirmed.
 * @return true only when this call changed an open window to closed; callers
 *         use that edge to rebuild the OPC UA endpoint configuration.
 */
bool security_service_expire_commissioning_window(void);
/**
 * @brief Returns the epoch second of the most recent authentication
 * failure recorded since boot.
 * @return false if no failure has been recorded yet.
 */
bool security_service_get_last_auth_failure(uint32_t *out_epoch_s);
/** @return Count of authentication failures recorded since boot (not persisted). */
uint32_t security_service_get_failed_login_count(void);
/**
 * @brief Counts entries in the stored trust list by parsing it as a
 * concatenated X.509 certificate chain.
 * @return The number of certificates in the stored list, DER or PEM; 0 if the
 * list is empty or does not parse, because no client is trusted then either.
 * If memory runs out while parsing, the last determined number.
 */
uint32_t security_service_get_trusted_client_count(void);
/**
 * @brief Computes the SHA-1 thumbprint of the device certificate as an
 * uppercase hex string.
 * @param buffer Destination buffer, must be at least
 * `SECURITY_SERVICE_CERT_THUMBPRINT_LEN + 1` bytes (40 hex chars + NUL).
 * @param buffer_size Size of @p buffer.
 * @return false if no device certificate is stored or @p buffer is too small.
 */
bool security_service_get_device_certificate_thumbprint(char *buffer, size_t buffer_size);
/**
 * @brief Returns the device certificate's `notBefore` validity time, parsed
 * from the X.509 structure.
 * @return false if no device certificate is stored or the time field could
 * not be converted to a Unix epoch (e.g. year < 1970 or out-of-range fields).
 */
bool security_service_get_device_certificate_not_before(uint32_t *out_epoch_s);
/**
 * @brief Returns the device certificate's `notAfter` validity time, parsed
 * from the X.509 structure.
 * @return false if no device certificate is stored or the time field could
 * not be converted to a Unix epoch.
 */
bool security_service_get_device_certificate_not_after(uint32_t *out_epoch_s);

/**
 * @brief Verifies a password against a stored user record without applying
 * login-lockout bookkeeping.
 *
 * @note Unlike `security_service_authenticate_user()`, this does not consult
 * or update the login-backoff runtime state and is not the entry point used
 * for interactive session login; used for lower-stakes password checks
 * (e.g. confirming the old password before a change).
 * @return false if the user does not exist, is disabled, or the password
 * does not match.
 */
bool security_service_verify_password(const char *username,
                                      const uint8_t *password,
                                      size_t password_length);
/**
 * @brief Authenticates a user for session/login purposes, applying
 * per-username exponential backoff on repeated failures.
 *
 * Backoff starts at `LOGIN_BACKOFF_BASE_MS` (1s) and doubles per consecutive
 * failure up to `LOGIN_BACKOFF_MAX_MS` (32s) -- see
 * `services/login_backoff.h`. Lockouts run on the monotonic boot clock, so
 * they expire on schedule whether or not SNTP has set the wall clock, and
 * wall-clock corrections neither shorten nor extend them.
 * Unknown usernames share a single backoff bucket (`g_unknown_auth_runtime`)
 * to avoid revealing whether a username exists via timing. Every attempt
 * (locked-out, invalid, or successful) is written to the audit log.
 *
 * @param out_role Set to `SECURITY_ROLE_VIEWER` on entry; overwritten with
 * the user's role only on success.
 * @param out_retry_after_ms Set to 0 on entry; on `SECURITY_AUTH_RESULT_LOCKED_OUT`
 * or `SECURITY_AUTH_RESULT_INVALID_CREDENTIALS`, set to the remaining/new
 * backoff duration in milliseconds the caller should wait before retrying.
 * @return `SECURITY_AUTH_RESULT_SUCCESS`, `SECURITY_AUTH_RESULT_INVALID_CREDENTIALS`,
 * or `SECURITY_AUTH_RESULT_LOCKED_OUT`.
 */
security_auth_result_t security_service_authenticate_user(const char *username,
                                                          const uint8_t *password,
                                                          size_t password_length,
                                                          security_user_role_t *out_role,
                                                          uint32_t *out_retry_after_ms);
/**
 * @brief Looks up a user's role.
 * @return false if the user does not exist or is disabled.
 */
bool security_service_get_role(const char *username, security_user_role_t *out_role);

/**
 * @brief Identity of the account currently stored under @p username.
 *
 * RAM-only and unique for this boot: adding or deleting a user gives the slot
 * a new value, so a session that remembers the value from its login can tell
 * a recreated account of the same name from the one it authenticated as.
 * Password and role changes keep the value.
 * @return false if the store is not ready or the user does not exist.
 */
bool security_service_get_account_id(const char *username, uint32_t *out_account_id);

/**
 * @brief Reports whether @p username still has the factory password
 * (v0.6.1 P1, docs/security-operations-policy.md).
 *
 * Hashes the factory password with the account's own salt and compares in
 * constant time; nothing is cached, so the answer follows every password
 * change and every store reseed.  The OPC UA adapter refuses every Admin-only
 * method except ChangePassword while this returns true.
 * @return false if the user does not exist, is disabled, or has another password.
 */
bool security_service_user_has_factory_password(const char *username);

/**
 * @brief Audits one refusal of an Admin method because @p actor still has the
 * factory password (event `factory-password-block`, P1).  The OPC UA adapter
 * calls this; the audit text is service-owned.
 */
void security_service_audit_factory_password_block(const char *actor);

/** Bounded display copy of the certificate's first URI entry (JSON-safe). */
#define SECURITY_SERVICE_CERT_URI_MAX_LEN 128u

/** ApplicationUri follow-up (U2/U3): how the stored identity relates to the server URI. */
typedef struct
{
    bool have_identity;
    /** Only meaningful when @ref have_identity: MATCH, MISMATCH, ABSENT or MALFORMED. */
    security_cert_uri_result_t result;
    /** First URI entry of the certificate, empty if none, too long or not JSON-safe. */
    char certificate_uri[SECURITY_SERVICE_CERT_URI_MAX_LEN];
} security_service_identity_uri_status_t;

/**
 * @brief Compares the stored device certificate (PEM or DER) with
 * @p application_uri using the open62541 rule (any URI SAN equal).
 * @return false only for NULL arguments; without an identity
 * `have_identity` is false.
 */
bool security_service_get_identity_uri_status(const char *application_uri,
                                              security_service_identity_uri_status_t *out_status);

/**
 * @brief U2: called by the OPC UA task at every server (re)start.  Prints
 * one line and audits `identity-uri-mismatch` once per distinct
 * (ApplicationUri, certificate) state that does not match; a matching state
 * re-arms the report.  Never blocks the start: a mismatched identity stays
 * rotatable.  Not thread-safe: OPC UA task only.
 */
void security_service_report_identity_uri(const char *application_uri);

/**
 * @brief Creates a new local user account.
 * @param username Must be non-empty and shorter than `SECURITY_SERVICE_USERNAME_MAX_LEN`.
 * @param password `SECURITY_SERVICE_PASSWORD_MIN_LEN`..128 bytes (P2).
 * @param role Must be a valid `security_user_role_t` value.
 * @return false if arguments are invalid, the username already exists, the
 * `SECURITY_SERVICE_MAX_USERS`-slot table is full, or the Flash commit fails.
 * @note Resets any existing login-backoff state for the (possibly reused)
 * slot index.
 */
bool security_service_add_user(const char *username,
                               const uint8_t *password,
                               size_t password_length,
                               security_user_role_t role);
/**
 * @brief Changes a user's password.
 *
 * @param old_password If non-NULL/non-empty, must verify against the current
 * password before the change is applied; pass NULL/0-length to skip this
 * check (used for administrative resets).
 * @param new_password `SECURITY_SERVICE_PASSWORD_MIN_LEN`..128 bytes (P2).
 * @return false if the user does not exist, the old-password check fails,
 * @p new_password is invalid, or the Flash commit fails.
 */
bool security_service_change_password(const char *username,
                                      const uint8_t *old_password,
                                      size_t old_password_length,
                                      const uint8_t *new_password,
                                      size_t new_password_length);
/**
 * @brief Changes a user's role.
 *
 * Refuses to demote the last enabled admin account (would leave the device
 * with no admin).
 * @return false if the user does not exist, is disabled, @p role is invalid,
 * the last-admin rule blocks the change, or the Flash commit fails.
 */
bool security_service_set_role(const char *username, security_user_role_t role);
/**
 * @brief Disables (soft-deletes login capability for) a user account.
 *
 * Refuses to disable the last enabled admin account. Already-disabled users
 * return true without writing.
 * @return false if the user does not exist, the last-admin rule blocks it, or
 * the Flash commit fails.
 */
bool security_service_disable_user(const char *username);
/**
 * @brief Permanently removes a user account record.
 *
 * Refuses to delete the last enabled admin account.
 * @return false if the user does not exist, the last-admin rule blocks it, or
 * the Flash commit fails.
 */
bool security_service_delete_user(const char *username);

/** @return false if @p text does not match a known role name ("Viewer"/"Operator"/"Service"/"Admin"). */
bool security_service_role_from_string(const char *text, security_user_role_t *out_role);
/** @return Static role name string, or "Unknown" for an out-of-range value. */
const char *security_service_role_to_string(security_user_role_t role);
/**
 * @brief Registers (or clears, with `callback == NULL`) the audit-event sink
 * invoked by `security_service_audit_log()`.
 * @note Not synchronized; intended to be called once during startup wiring.
 */
void security_service_set_audit_callback(security_service_audit_callback_t callback, void *context);
/**
 * @brief Writes a structured audit-log line to stdout and forwards it to the
 * registered audit callback, if any.
 *
 * @param event Short machine-readable event name.
 * @param actor Username or NULL/"" (logged as "system").
 * @param subject Object of the action, or NULL/"" (logged as "-").
 * @param success Whether the action succeeded.
 * @param details Optional free-form detail string.
 * @note Flushes stdout after printing; called from whatever task context
 * triggered the security event (login, certificate/trust-list mutation).
 */
void security_service_audit_log(const char *event,
                                const char *actor,
                                const char *subject,
                                bool success,
                                const char *details);

#endif
