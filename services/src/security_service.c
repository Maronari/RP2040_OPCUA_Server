/**
 * @file
 * @brief Central security coordinator implementation: device identity,
 * trust list, local user accounts, commissioning mode. See header for
 * module-level docs.
 *
 * Implementation note: every mutator follows the same pattern —
 * `security_service_store()` for a read-only view of the current record,
 * `security_service_allocate_image()` to heap-copy it, patch the copy,
 * `security_service_commit_store()` to stage and commit it through the
 * transactional security backend (config_transaction_backend in identity
 * slot 1 + trust slot 0), then free the heap copy. A power loss at any point
 * leaves either the complete previous or the complete new record
 * (docs/releases/v0.6.1-rotation-design.md). The legacy v1 record in identity
 * slot 0 is read-only migration input and is never written.
 */
#include "services/security_service.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <FreeRTOS.h>

#include "drivers/config_transaction_backend.h"
#include "services/audit_journal_service.h"
#include "mbedtls/pem.h"
#include "mbedtls/sha1.h"
#include "mbedtls/x509_crt.h"
#include "ota_layout.h"
#include "pico/rand.h"
#include "services/login_backoff.h"
#include "services/ota_boot_window.h"
#include "services/security_certificate_validity.h"
#include "services/security_state_service.h"
#include "services/security_service_test_seam.h"
#include "services/security_store_format.h"
#include "pico/sha256.h"
#include "pico/stdio.h"
#include "pico/stdlib.h"
#include "services/time_service.h"

#define SECURITY_SERVICE_DEFAULT_ADMIN_USER     "admin"
#define SECURITY_SERVICE_DEFAULT_ADMIN_PASSWORD "admin"
#define SECURITY_SERVICE_COMMISSIONING_WINDOW_US \
    ((uint64_t)SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS * UINT64_C(1000000))

#define fflush(_stream) stdio_flush()

/** Persisted user account record (layout shared by v1 and v2, see security_store_format.h). */
typedef security_store_user_record_t security_service_user_record_t;

/**
 * @brief The record every accessor reads: a v2 record (security_store_format.h)
 * viewed either in the backend's RUNNING/LAST_KNOWN_GOOD role (XIP) or, during
 * an unconfirmed OTA boot before migration, in a RAM conversion of the legacy
 * v1 record. The v1 commissioning flag is not carried into v2.
 */
typedef security_store_v2_t security_service_store_t;

/** Per-user (or per-unknown-username) login-backoff bookkeeping; runtime-only, not persisted. */
typedef login_backoff_t security_service_auth_runtime_t;

/** True once `security_service_init()` has established a valid Flash store; gates every other accessor. */
static bool g_security_store_ready = false;
/** Transactional security backend (identity slot 1 + trust slot 0); driven only from InitTask, then OpcUaTask. */
static config_transaction_backend_t g_security_backend;
/** Current record view: backend XIP payload or `g_security_heap_view`; NULL until init succeeds. */
static const security_service_store_t *g_security_store_view = NULL;
/** RAM conversion of the legacy v1 record while it cannot be migrated (unconfirmed OTA boot); owned here. */
static security_service_store_t *g_security_heap_view = NULL;
/** Host-test storage override for the backend; unset in firmware. */
static config_transaction_storage_t g_security_storage_override;
static bool g_security_storage_override_set = false;
/** Boot action taken by the last `security_service_init()`, for diagnostics. */
static security_boot_action_t g_security_boot_action = SECURITY_BOOT_FAIL;
/** Login-backoff state indexed by user-record slot index (parallel array to `security_service_store_t::users`). */
static security_service_auth_runtime_t g_user_auth_runtime[SECURITY_SERVICE_MAX_USERS];
/** RAM-only account identity per user slot; see security_service_get_account_id(). */
static uint32_t g_user_account_id[SECURITY_SERVICE_MAX_USERS];
static uint32_t g_last_account_id;
/** Shared login-backoff bucket for unknown usernames, so timing does not reveal whether a username exists. */
static security_service_auth_runtime_t g_unknown_auth_runtime = {0u, 0u};
/** Total authentication failures since boot; not persisted, exposed via `security_service_get_failed_login_count()`. */
static uint32_t g_failed_login_count = 0u;
/** Epoch second of the most recent authentication failure since boot; 0 means none recorded. */
static uint32_t g_last_auth_failure_epoch_s = 0u;
/** Runtime-only commissioning authorization. It is deliberately reset by init. */
static bool g_commissioning_window_open = false;
/** Exclusive monotonic deadline for the open commissioning window. */
static uint64_t g_commissioning_deadline_us = 0u;
/** Registered audit-event sink, or NULL; see `security_service_set_audit_callback()`. */
static security_service_audit_callback_t g_audit_callback = NULL;
/** Opaque context pointer passed through to `g_audit_callback`. */
static void *g_audit_callback_context = NULL;

_Static_assert(sizeof(security_store_v1_t) <= OTA_LAYOUT_SECURITY_STORE_SIZE_BYTES,
               "legacy security store must fit in identity slot 0");
_Static_assert(sizeof(security_service_store_t) <= CONFIG_TXN_MAX_PAYLOAD_SIZE_BYTES,
               "v2 security record must fit in one transactional backend role");

/** @brief Raw pointer to the read-only legacy v1 region (identity slot 0); does not check validity. */
static const uint8_t *security_service_legacy_region(void)
{
    return (const uint8_t *)OTA_LAYOUT_SECURITY_STORE_ORIGIN;
}

/** @brief Returns the current record only if `security_service_init()` has succeeded; NULL otherwise. */
static const security_service_store_t *security_service_store(void)
{
    if (!g_security_store_ready)
    {
        return NULL;
    }

    return g_security_store_view;
}

/** @brief Drops the current view and frees an owned RAM view. */
static void security_service_release_view(void)
{
    g_security_store_ready = false;
    g_security_store_view = NULL;
    if (g_security_heap_view != NULL)
    {
        vPortFree(g_security_heap_view);
        g_security_heap_view = NULL;
    }
}

/**
 * @brief Adopts @p role's committed payload as the current view after
 * checking the backend tags and the v2 structure.
 * @return false (view unchanged) if the role holds no valid v2 record.
 */
static bool security_service_adopt_role(config_txn_role_t role)
{
    const config_transaction_record_info_t *info = config_transaction_backend_role_info(&g_security_backend, role);
    const security_service_store_t *view =
        (const security_service_store_t *)config_transaction_backend_payload_view(&g_security_backend, role);

    if (info == NULL || view == NULL || info->payload_format != SECURITY_STORE_V2_PAYLOAD_FORMAT ||
        info->schema_version != SECURITY_STORE_V2_SCHEMA_VERSION ||
        !security_store_v2_is_valid(view, info->payload_size))
    {
        return false;
    }

    if (g_security_heap_view != NULL)
    {
        vPortFree(g_security_heap_view);
        g_security_heap_view = NULL;
    }
    g_security_store_view = view;
    g_security_store_ready = true;
    return true;
}

/** @brief Maps the backend recovery classification onto the boot-decision input. */
static security_backend_state_t security_service_recover_backend(void)
{
    if (config_transaction_backend_recover(&g_security_backend) != CONFIG_TXN_BACKEND_OK)
    {
        return SECURITY_BACKEND_INDETERMINATE;
    }

    /* A RUNNING record in an unknown backend format (newer image before an
     * OTA fallback) must be neither restored over from LAST_KNOWN_GOOD nor
     * wiped: report it as unsupported. */
    if (g_security_backend.roles[CONFIG_TXN_ROLE_RUNNING].commit_state == CONFIG_TXN_COMMIT_UNKNOWN)
    {
        return SECURITY_BACKEND_UNSUPPORTED;
    }

    switch (g_security_backend.recovery)
    {
    case CONFIG_TXN_RECOVERY_EMPTY:
        return SECURITY_BACKEND_EMPTY;
    case CONFIG_TXN_RECOVERY_OK:
    case CONFIG_TXN_RECOVERY_DEGRADED:
        return SECURITY_BACKEND_OK;
    case CONFIG_TXN_RECOVERY_FALLBACK_REQUIRED:
        return SECURITY_BACKEND_FALLBACK_REQUIRED;
    case CONFIG_TXN_RECOVERY_FATAL:
        return SECURITY_BACKEND_FATAL;
    case CONFIG_TXN_RECOVERY_INDETERMINATE:
    default:
        return SECURITY_BACKEND_INDETERMINATE;
    }
}

/** @brief Current Unix epoch second, per `time_service`'s underlying `get_system_time()`. */
static uint32_t security_service_now_epoch_s(void)
{
    return get_system_time();
}

/**
 * @brief Monotonic microseconds since boot for login-backoff arithmetic.
 *
 * Deliberately `time_us_64()`, never the wall clock (`get_system_time_us()`):
 * before SNTP the RTC is invalid and that reads a constant 0, so one failed
 * login would lock the account until the network delivered a time, and an
 * SNTP correction would shorten or stretch every running lockout.
 */
static uint64_t security_service_now_us(void)
{
    return time_us_64();
}

/** @brief Clears a login-backoff record's failure count and lockout deadline; no-op if NULL. */
static void security_service_reset_auth_runtime(security_service_auth_runtime_t *runtime)
{
    login_backoff_reset(runtime);
}

/** @brief Bumps the global failed-login counter and records the current time as the last failure. */
static void security_service_note_auth_failure(void)
{
    ++g_failed_login_count;
    g_last_auth_failure_epoch_s = security_service_now_epoch_s();
}

/** @brief Clears login-backoff state for a user slot index; silently ignores an out-of-range index. */
static void security_service_reset_user_runtime_by_index(int index)
{
    if (index < 0 || index >= (int)SECURITY_SERVICE_MAX_USERS)
    {
        return;
    }

    security_service_reset_auth_runtime(&g_user_auth_runtime[index]);
}

/** @brief Gives a user slot a new account identity, so sessions of its previous occupant lose their role. */
static void security_service_renew_account_id(int index)
{
    if (++g_last_account_id == 0u)
    {
        g_last_account_id = 1u; /* 0 means "no account" */
    }
    g_user_account_id[index] = g_last_account_id;
}

/** @brief Resets all per-user and unknown-username login-backoff state and failure counters; called from `security_service_init()`. */
static void security_service_reset_all_runtime_state(void)
{
    memset(g_user_auth_runtime, 0, sizeof(g_user_auth_runtime));
    for (int index = 0; index < (int)SECURITY_SERVICE_MAX_USERS; ++index)
    {
        security_service_renew_account_id(index);
    }
    security_service_reset_auth_runtime(&g_unknown_auth_runtime);
    g_failed_login_count = 0u;
    g_last_auth_failure_epoch_s = 0u;
    /* A boot never restores commissioning from legacy Flash/state records. */
    g_commissioning_window_open = false;
    g_commissioning_deadline_us = 0u;
}

void security_service_audit_log(const char *event,
                                const char *actor,
                                const char *subject,
                                bool success,
                                const char *details)
{
    printf("[AUDIT]\tepoch=%" PRIu32 " event=%s actor=%s subject=%s result=%s",
           security_service_now_epoch_s(),
           event != NULL ? event : "unknown",
           (actor != NULL && actor[0] != '\0') ? actor : "system",
           (subject != NULL && subject[0] != '\0') ? subject : "-",
           success ? "success" : "failure");

    if (details != NULL && details[0] != '\0')
    {
        printf(" details=%s", details);
    }

    printf("\n");
    fflush(stdout);

    /* v0.6.1 step 5: bounded persistent copy; never blocks or touches Flash here. */
    audit_journal_service_submit(event, actor, subject, success, details);

    if (g_audit_callback != NULL)
    {
        g_audit_callback(event, actor, subject, success, details, g_audit_callback_context);
    }
}

void security_service_set_audit_callback(security_service_audit_callback_t callback, void *context)
{
    g_audit_callback = callback;
    g_audit_callback_context = context;
}

/**
 * @brief Days since the civil epoch (1970-01-01) for a given Gregorian
 * calendar date, using Howard Hinnant's `days_from_civil` algorithm.
 * @note Duplicated verbatim in `security_trust_expiry_service.c` and
 * `security_identity_import_service.c`.
 * @return Negative for dates before 1970-01-01 (caller treats this as invalid).
 */
static int64_t security_service_days_from_civil(int32_t year, uint32_t month, uint32_t day)
{
    const int32_t adjusted_year = year - (month <= 2u ? 1 : 0);
    const int32_t era = (adjusted_year >= 0 ? adjusted_year : adjusted_year - 399) / 400;
    const uint32_t year_of_era = (uint32_t)(adjusted_year - era * 400);
    const uint32_t shifted_month = (month > 2u) ? (month - 3u) : (month + 9u);
    const uint32_t day_of_year = (153u * shifted_month + 2u) / 5u + day - 1u;
    const uint32_t day_of_era = year_of_era * 365u + year_of_era / 4u - year_of_era / 100u + day_of_year;

    return (int64_t)era * 146097 + (int64_t)day_of_era - 719468;
}

/**
 * @brief Converts an mbedTLS X.509 time field to a Unix epoch second.
 * @return false if any field is out of range or the resulting epoch second
 * would not fit in a `uint32_t`.
 */
static bool security_service_x509_time_to_epoch(const mbedtls_x509_time *time, uint32_t *out_epoch_s)
{
    int64_t days;
    int64_t seconds;

    if (time == NULL || out_epoch_s == NULL ||
        time->year < 1970 ||
        time->mon < 1 || time->mon > 12 ||
        time->day < 1 || time->day > 31 ||
        time->hour < 0 || time->hour > 23 ||
        time->min < 0 || time->min > 59 ||
        time->sec < 0 || time->sec > 60)
    {
        return false;
    }

    days = security_service_days_from_civil(time->year, (uint32_t)time->mon, (uint32_t)time->day);
    if (days < 0)
    {
        return false;
    }

    seconds = days * 86400 +
              (int64_t)time->hour * 3600 +
              (int64_t)time->min * 60 +
              (int64_t)time->sec;
    if (seconds < 0 || (uint64_t)seconds > UINT32_MAX)
    {
        return false;
    }

    *out_epoch_s = (uint32_t)seconds;
    return true;
}

/**
 * @brief Reads the stored device certificate and parses it into @p certificate.
 * @param certificate Initialized by this function (`mbedtls_x509_crt_init`);
 * caller must `mbedtls_x509_crt_free()` it only when this returns true.
 * @return false if no device certificate is stored or it fails to parse as
 * X.509 (in which case the mbedTLS context is freed before returning).
 */
static bool security_service_parse_device_certificate(mbedtls_x509_crt *certificate)
{
    security_service_blob_view_t view = {0};
    int rc;

    if (certificate == NULL || !security_service_get_device_certificate(&view))
    {
        return false;
    }

    /* Preserve the uploaded length for the thumbprint. mbedTLS needs the
     * terminating NUL included in the parse length for PEM only. */
    uint8_t *terminated = NULL;
    if (view.length > 0u && view.data[0] == '-' && view.data[view.length - 1u] != 0u)
    {
        terminated = pvPortMalloc(view.length + 1u);
        if (terminated == NULL)
        {
            return false;
        }
        memcpy(terminated, view.data, view.length);
        terminated[view.length] = 0u;
        view.data = terminated;
        ++view.length;
    }
    mbedtls_x509_crt_init(certificate);
    rc = mbedtls_x509_crt_parse(certificate, view.data, view.length);
    if (terminated != NULL)
    {
        vPortFree(terminated);
    }
    if (rc != 0)
    {
        mbedtls_x509_crt_free(certificate);
        return false;
    }

    return true;
}

/**
 * @brief Computes `SHA-256(salt || password)` using the RP2350 hardware
 * SHA-256 peripheral (`pico_sha256_*`, blocking).
 * @param salt Fixed `SECURITY_SERVICE_SALT_LEN`-byte salt, hashed first.
 * @param password May be NULL/zero-length (hashes the salt alone).
 * @param out_hash Receives the `SECURITY_SERVICE_PASSWORD_HASH_LEN`-byte digest.
 * @return false if @p salt or @p out_hash is NULL, or the hardware engine
 * failed to start.
 * @note Blocks the calling task while the hardware SHA-256 engine runs.
 */
static bool security_service_hash_password(const uint8_t salt[SECURITY_SERVICE_SALT_LEN],
                                           const uint8_t *password,
                                           size_t password_length,
                                           uint8_t out_hash[SECURITY_SERVICE_PASSWORD_HASH_LEN])
{
    pico_sha256_state_t state;
    sha256_result_t result;

    if (salt == NULL || out_hash == NULL)
    {
        return false;
    }

    if (pico_sha256_start_blocking(&state, SHA256_BIG_ENDIAN, true) != PICO_OK)
    {
        return false;
    }

    pico_sha256_update_blocking(&state, salt, SECURITY_SERVICE_SALT_LEN);
    if (password != NULL && password_length > 0u)
    {
        pico_sha256_update_blocking(&state, password, password_length);
    }
    pico_sha256_finish(&state, &result);

    memcpy(out_hash, result.bytes, SECURITY_SERVICE_PASSWORD_HASH_LEN);
    return true;
}

/**
 * @brief Fills @p buffer with hardware TRNG output (RP2350's `get_rand_32()`),
 * used to generate a fresh per-user password salt.
 */
static void security_service_fill_random(uint8_t *buffer, size_t size)
{
    size_t offset = 0u;

    while (offset < size)
    {
        uint32_t value = get_rand_32();
        const size_t remaining = size - offset;
        const size_t chunk = remaining < sizeof(value) ? remaining : sizeof(value);

        memcpy(&buffer[offset], &value, chunk);
        offset += chunk;
    }
}

/** @brief Fills @p store with a zeroed, freshly-initialized v2 record. */
static void security_service_reset_defaults(security_service_store_t *store)
{
    security_store_v2_init(store);
}

/** @return Slot index of the user record matching @p username (case-sensitive, exact), or -1 if not found/invalid input. */
static int security_service_find_user_index(const security_service_store_t *store, const char *username)
{
    if (store == NULL || username == NULL || username[0] == '\0')
    {
        return -1;
    }

    for (size_t i = 0u; i < SECURITY_SERVICE_MAX_USERS; ++i)
    {
        if (store->users[i].in_use != 0u && strcmp(store->users[i].username, username) == 0)
        {
            return (int)i;
        }
    }

    return -1;
}

/** @return Index of the first unused (`in_use == 0`) user slot, or -1 if the table is full/NULL. */
static int security_service_find_free_user_index(const security_service_store_t *store)
{
    if (store == NULL)
    {
        return -1;
    }

    for (size_t i = 0u; i < SECURITY_SERVICE_MAX_USERS; ++i)
    {
        if (store->users[i].in_use == 0u)
        {
            return (int)i;
        }
    }

    return -1;
}

/**
 * @brief Counts in-use, enabled user records with role `SECURITY_ROLE_ADMIN`.
 * Used to enforce the "at least one enabled admin must remain" rule in
 * `set_role`/`disable_user`/`delete_user`.
 */
static size_t security_service_count_enabled_admins(const security_service_store_t *store)
{
    size_t count = 0u;

    if (store == NULL)
    {
        return 0u;
    }

    for (size_t i = 0u; i < SECURITY_SERVICE_MAX_USERS; ++i)
    {
        if (store->users[i].in_use != 0u &&
            store->users[i].enabled != 0u &&
            store->users[i].role == (uint8_t)SECURITY_ROLE_ADMIN)
        {
            ++count;
        }
    }

    return count;
}

/** @return false if @p username is NULL, empty, or not shorter than `SECURITY_SERVICE_USERNAME_MAX_LEN`. */
static bool security_service_username_is_valid(const char *username)
{
    size_t length;

    if (username == NULL)
    {
        return false;
    }

    length = strlen(username);
    if (length == 0u || length >= SECURITY_SERVICE_USERNAME_MAX_LEN)
    {
        return false;
    }

    return true;
}

/** @return false if @p password is NULL, empty, or longer than 128 bytes. */
static bool security_service_password_is_valid(const uint8_t *password, size_t password_length)
{
    return password != NULL && password_length > 0u && password_length <= SECURITY_SERVICE_PASSWORD_MAX_LEN;
}

/**
 * @brief v0.6.1 P2: a password being set by a client (AddUser, ChangePassword)
 * must be at least `SECURITY_SERVICE_PASSWORD_MIN_LEN` bytes.  Verification
 * keeps accepting any stored length, so existing records are unaffected.
 */
static bool security_service_new_password_is_acceptable(const uint8_t *password, size_t password_length)
{
    return security_service_password_is_valid(password, password_length) &&
           password_length >= SECURITY_SERVICE_PASSWORD_MIN_LEN;
}

/**
 * @brief Generates a fresh random salt and stores the salted SHA-256 hash
 * of @p password into @p record, overwriting any prior salt/hash.
 * @return false if @p record is NULL or @p password is invalid (see
 * `security_service_password_is_valid()`).
 */
static bool security_service_set_password_record(security_service_user_record_t *record,
                                                 const uint8_t *password,
                                                 size_t password_length)
{
    if (record == NULL || !security_service_password_is_valid(password, password_length))
    {
        return false;
    }

    security_service_fill_random(record->salt, sizeof(record->salt));
    return security_service_hash_password(record->salt,
                                          password,
                                          password_length,
                                          record->password_hash);
}

/**
 * @brief Verifies @p password against @p record's stored salt/hash using a
 * constant-time comparison (`diff |=` accumulator, not short-circuited).
 * @return false if @p record is NULL, not in use, disabled, or the password
 * is invalid/does not match.
 */
static bool security_service_verify_password_record(const security_service_user_record_t *record,
                                                    const uint8_t *password,
                                                    size_t password_length)
{
    uint8_t candidate_hash[SECURITY_SERVICE_PASSWORD_HASH_LEN];
    uint8_t diff = 0u;

    if (record == NULL || record->in_use == 0u || record->enabled == 0u)
    {
        return false;
    }

    if (!security_service_password_is_valid(password, password_length))
    {
        return false;
    }

    if (!security_service_hash_password(record->salt, password, password_length, candidate_hash))
    {
        return false;
    }

    for (size_t i = 0u; i < sizeof(candidate_hash); ++i)
    {
        diff |= (uint8_t)(candidate_hash[i] ^ record->password_hash[i]);
    }

    return diff == 0u;
}

/**
 * @brief Heap-allocates a full `security_service_store_t`-sized staging
 * image, either copied from @p source or (if NULL) freshly defaulted via
 * `security_service_reset_defaults()`.
 * @return NULL on allocation failure. Caller owns and must `vPortFree()`
 * the result (typically after `security_service_commit_store()`).
 */
static security_service_store_t *security_service_allocate_image(const security_service_store_t *source)
{
    security_service_store_t *image =
        (security_service_store_t *)pvPortMalloc(sizeof(security_service_store_t));

    if (image == NULL)
    {
        return NULL;
    }

    if (source != NULL)
    {
        memcpy(image, source, sizeof(*image));
    }
    else
    {
        security_service_reset_defaults(image);
    }

    return image;
}

/**
 * @brief Re-selects the current view after a failed commit. A failure during
 * the RUNNING write leaves RUNNING torn, so the old XIP view may no longer be
 * valid: re-classify, restore LAST_KNOWN_GOOD into RUNNING when required, and
 * fall back to a read-only LAST_KNOWN_GOOD view if even that write fails.
 * An owned RAM view is untouched by backend writes and stays current.
 */
static void security_service_reselect_view_after_failure(void)
{
    if (g_security_heap_view != NULL)
    {
        return;
    }

    g_security_store_ready = false;
    g_security_store_view = NULL;
    switch (security_service_recover_backend())
    {
    case SECURITY_BACKEND_OK:
        (void)security_service_adopt_role(CONFIG_TXN_ROLE_RUNNING);
        break;
    case SECURITY_BACKEND_FALLBACK_REQUIRED:
        if (config_transaction_backend_recover_fallback_to_last_known_good(&g_security_backend, NULL) ==
                CONFIG_TXN_BACKEND_OK &&
            security_service_adopt_role(CONFIG_TXN_ROLE_RUNNING))
        {
            break;
        }
        (void)security_service_recover_backend();
        (void)security_service_adopt_role(CONFIG_TXN_ROLE_LAST_KNOWN_GOOD);
        break;
    default:
        break;
    }
}

/**
 * @brief Stamps v2 magic/version onto @p image and commits it atomically:
 * stage into STAGED, then promote (RUNNING copied to LAST_KNOWN_GOOD first,
 * then RUNNING rewritten). On success the view moves to the new RUNNING
 * payload and any owned RAM view is freed.
 *
 * @note Refused while the OTA boot window is unconfirmed (persistent security
 * mutations are blocked there, v0.6.0 policy). Invalidates every borrowed
 * blob view obtained before the call.
 * @return false on NULL/invalid image, refused mutation, or backend failure;
 * on failure the view is re-selected from what Flash actually holds.
 */
static bool security_service_commit_store(security_service_store_t *image)
{
    if (image == NULL || ota_boot_window_is_unconfirmed())
    {
        return false;
    }

    image->magic = SECURITY_STORE_V2_MAGIC;
    image->version = SECURITY_STORE_V2_VERSION;
    if (!security_store_v2_is_valid(image, sizeof(*image)))
    {
        return false;
    }

    if (config_transaction_backend_stage(&g_security_backend, image, sizeof(*image),
                                         SECURITY_STORE_V2_PAYLOAD_FORMAT, SECURITY_STORE_V2_SCHEMA_VERSION,
                                         NULL) != CONFIG_TXN_BACKEND_OK ||
        config_transaction_backend_commit(&g_security_backend, NULL) != CONFIG_TXN_BACKEND_OK ||
        !security_service_adopt_role(CONFIG_TXN_ROLE_RUNNING))
    {
        security_service_reselect_view_after_failure();
        return false;
    }

    return true;
}

/**
 * @brief Ensures the separate security-state region exists and keeps its
 * legacy commissioning snapshot closed.
 *
 * Commissioning is runtime-only in v0.6.1, so this persisted legacy snapshot
 * is always synchronized closed. Generations and the trust-list version are
 * owned by the v2 record and are no longer written here;
 * `security_state_service_get_snapshot()` reads them through.
 *
 * @return false if any of the underlying `security_state_service_*` calls fail.
 * @note Performs Flash writes in `security_state_service` (its own reserved
 * region, separate from this module's store).
 */
static bool security_service_sync_state_store(const security_service_store_t *store)
{
    const uint32_t trust_list_version = (store != NULL) ? store->trust_list_version : 0u;

    if (!security_state_service_init(false, trust_list_version))
    {
        return false;
    }

    return security_state_service_set_commissioning_mode(false);
}

/**
 * @brief Overwrites (or creates, in the first free slot) an `admin` user
 * record in @p store with the bootstrap default password, resetting its
 * role to `SECURITY_ROLE_ADMIN` and enabling it.
 *
 * Called from `security_service_init()` when the existing store has no
 * enabled admin account (fresh store or all admins disabled/deleted) —
 * this is the mechanism that guarantees the device is never left without
 * any way to administratively log in.
 *
 * @return false only if no free slot is available (table full with a
 * differently-named non-admin user occupying every slot) or password
 * hashing fails.
 * @note Does not commit to Flash; caller is responsible for calling
 * `security_service_commit_store()`.
 */
static bool security_service_ensure_admin_account(security_service_store_t *store)
{
    security_service_user_record_t *record;
    const int existing_index = security_service_find_user_index(store, SECURITY_SERVICE_DEFAULT_ADMIN_USER);
    int index = existing_index;

    if (index < 0)
    {
        index = security_service_find_free_user_index(store);
        if (index < 0)
        {
            return false;
        }
    }

    record = &store->users[index];
    memset(record, 0, sizeof(*record));
    record->in_use = 1u;
    record->enabled = 1u;
    record->role = (uint8_t)SECURITY_ROLE_ADMIN;
    strcpy(record->username, SECURITY_SERVICE_DEFAULT_ADMIN_USER);

    return security_service_set_password_record(record,
                                                (const uint8_t *)SECURITY_SERVICE_DEFAULT_ADMIN_PASSWORD,
                                                strlen(SECURITY_SERVICE_DEFAULT_ADMIN_PASSWORD));
}

/**
 * @brief Builds the RAM v2 image for a seed/reseed/migration boot action.
 * @return Heap image owned by the caller, or NULL on allocation/conversion failure.
 */
static security_service_store_t *security_service_build_boot_image(security_boot_action_t action)
{
    security_service_store_t *image = security_service_allocate_image(NULL);
    security_state_service_snapshot_t legacy_generations = {0};

    if (image == NULL)
    {
        return NULL;
    }

    if (action == SECURITY_BOOT_MIGRATE_LEGACY || action == SECURITY_BOOT_SERVE_LEGACY_READ_ONLY ||
        action == SECURITY_BOOT_RESET_AND_MIGRATE)
    {
        /* Not ready yet, so the snapshot still holds the generations the
         * pre-v0.6.1 security-state region recorded. */
        (void)security_state_service_get_snapshot(&legacy_generations);
        if (!security_store_v2_from_v1(image,
                                       (const security_store_v1_t *)(const void *)security_service_legacy_region(),
                                       legacy_generations.active_identity_generation,
                                       legacy_generations.pending_identity_generation,
                                       legacy_generations.active_trust_generation,
                                       legacy_generations.pending_trust_generation))
        {
            vPortFree(image);
            return NULL;
        }
    }

    return image;
}

void security_service_set_backend_storage(const config_transaction_storage_t *storage)
{
    g_security_storage_override_set = storage != NULL;
    if (storage != NULL)
    {
        g_security_storage_override = *storage;
    }
}

/* ApplicationUri follow-up U2 report state: one report per distinct
 * non-matching state.  Volatile: cleared by every init (boot). */
static bool g_identity_uri_reported;
static uint32_t g_identity_uri_reported_key;

bool security_service_init(void)
{
    const bool unconfirmed = ota_boot_window_is_unconfirmed();
    security_legacy_state_t legacy =
        security_store_v1_classify(security_service_legacy_region(), sizeof(security_store_v1_t));
    bool legacy_migrated = false;
    security_service_store_t *image = NULL;
    security_boot_action_t action;
    bool recovery_retried = false;
    bool reseeded = false;

    g_identity_uri_reported = false;
    security_service_reset_all_runtime_state();
    security_service_release_view();
    if (g_security_storage_override_set)
    {
        config_transaction_backend_init(&g_security_backend, &g_security_storage_override);
    }
    else
    {
        config_transaction_backend_init_security_flash(&g_security_backend);
    }

    /* Creates the state region on a confirmed boot; on an unconfirmed boot a
     * missing region fails init exactly as before v0.6.1. */
    if (!security_state_service_init(false, 0u))
    {
        g_security_boot_action = SECURITY_BOOT_FAIL;
        return false;
    }

    /* Once migrated, the legacy record is stale (credentials may have been
     * changed since): an empty backend is then a lost record, never a reason
     * to restore it. */
    if (legacy == SECURITY_LEGACY_VALID && security_state_service_get_legacy_migrated(&legacy_migrated) &&
        legacy_migrated)
    {
        legacy = SECURITY_LEGACY_INVALID;
    }

    for (;;)
    {
        action = security_store_boot_decide(security_service_recover_backend(), legacy, unconfirmed,
                                            recovery_retried);
        if (action != SECURITY_BOOT_RETRY_RECOVERY)
        {
            break;
        }
        recovery_retried = true;
    }
    g_security_boot_action = action;
    printf("[SECURITY]\tStore boot action: %s\n", security_store_boot_action_to_string(action));
    fflush(stdout);

    switch (action)
    {
    case SECURITY_BOOT_USE_RUNNING:
        if (!security_service_adopt_role(CONFIG_TXN_ROLE_RUNNING))
        {
            /* Committed but not a v2 record this image understands (for
             * example written by a newer image before an OTA fallback):
             * never reseed over it. */
            return false;
        }
        break;
    case SECURITY_BOOT_RESTORE_LKG:
        if (config_transaction_backend_recover_fallback_to_last_known_good(&g_security_backend, NULL) !=
                CONFIG_TXN_BACKEND_OK ||
            !security_service_adopt_role(CONFIG_TXN_ROLE_RUNNING))
        {
            return false;
        }
        security_service_audit_log("security-store", "system", "security-store", true,
                                   "restored from last-known-good after interrupted write");
        break;
    case SECURITY_BOOT_SERVE_LKG_READ_ONLY:
        if (!security_service_adopt_role(CONFIG_TXN_ROLE_LAST_KNOWN_GOOD))
        {
            return false;
        }
        break;
    case SECURITY_BOOT_SERVE_LEGACY_READ_ONLY:
        g_security_heap_view = security_service_build_boot_image(action);
        if (g_security_heap_view == NULL)
        {
            return false;
        }
        g_security_store_view = g_security_heap_view;
        g_security_store_ready = true;
        break;
    case SECURITY_BOOT_RESET_AND_RESEED:
        /* Mark before erasing, so an interrupted reset can never fall back
         * to migrating the stale legacy record. */
        if (!security_state_service_mark_legacy_migrated() ||
            config_transaction_backend_reset_all(&g_security_backend) != CONFIG_TXN_BACKEND_OK)
        {
            return false;
        }
        reseeded = true;
        image = security_service_build_boot_image(action);
        break;
    case SECURITY_BOOT_RESET_AND_MIGRATE:
        /* No marker yet: an interrupted reset or migration retries next boot. */
        if (config_transaction_backend_reset_all(&g_security_backend) != CONFIG_TXN_BACKEND_OK)
        {
            return false;
        }
        image = security_service_build_boot_image(action);
        break;
    case SECURITY_BOOT_RESEED_CORRUPT:
        reseeded = true;
        image = security_service_build_boot_image(action);
        break;
    case SECURITY_BOOT_MIGRATE_LEGACY:
    case SECURITY_BOOT_SEED_FACTORY:
        image = security_service_build_boot_image(action);
        break;
    case SECURITY_BOOT_RETRY_RECOVERY:
    case SECURITY_BOOT_FAIL:
    default:
        return false;
    }

    if (image == NULL)
    {
        const security_service_store_t *store = security_service_store();

        if (store == NULL)
        {
            return false;
        }
        if (unconfirmed)
        {
            return true;
        }
        if (!security_state_service_mark_legacy_migrated())
        {
            printf("[SECURITY]\tLegacy-migrated marker could not be stored\n");
            fflush(stdout);
        }
        if (security_service_count_enabled_admins(store) > 0u)
        {
            return security_service_sync_state_store(store);
        }
        image = security_service_allocate_image(store);
        if (image == NULL)
        {
            return false;
        }
    }

    if (security_service_count_enabled_admins(image) == 0u)
    {
        if (!security_service_ensure_admin_account(image))
        {
            vPortFree(image);
            return false;
        }

        printf("[SECURITY]\tInitialized default security store with bootstrap admin user\n");
        fflush(stdout);
    }

    if (!security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    /* The transactional record now exists: the legacy record is stale. A
     * failed mark only matters if this record is later lost entirely. */
    if (!security_state_service_mark_legacy_migrated())
    {
        printf("[SECURITY]\tLegacy-migrated marker could not be stored\n");
        fflush(stdout);
    }

    if (!security_service_sync_state_store(image))
    {
        vPortFree(image);
        return false;
    }

    if (action == SECURITY_BOOT_MIGRATE_LEGACY || action == SECURITY_BOOT_RESET_AND_MIGRATE)
    {
        security_service_audit_log("security-store", "system", "security-store", true,
                                   "migrated legacy store to transactional record");
    }
    else
    {
        security_service_audit_log("security-store", "system", "security-store", !reseeded,
                                   reseeded ? "corrupt store replaced by bootstrap store"
                                            : "bootstrap store created");
    }
    vPortFree(image);
    return true;
}

bool security_service_has_device_identity(void)
{
    const security_service_store_t *store = security_service_store();

    return store != NULL &&
           store->local_certificate_length > 0u &&
           store->private_key_length > 0u;
}

bool security_service_seed_device_identity_if_missing(const uint8_t *certificate,
                                                      size_t certificate_length,
                                                      const uint8_t *private_key,
                                                      size_t private_key_length)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;

    if (ota_boot_window_is_unconfirmed())
    {
        return false;
    }

    if (security_service_has_device_identity())
    {
        return true;
    }

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        certificate == NULL || private_key == NULL ||
        certificate_length == 0u || certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        private_key_length == 0u || private_key_length > SECURITY_SERVICE_KEY_MAX_LEN)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    /* No identity exists, so this installs it CONFIRMED (no fallback). */
    if (!security_store_v2_install_identity(image, certificate, certificate_length,
                                            private_key, private_key_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    vPortFree(image);
    return true;
}

bool security_service_set_device_identity(const uint8_t *certificate,
                                          size_t certificate_length,
                                          const uint8_t *private_key,
                                          size_t private_key_length)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;

    if (store == NULL || ota_boot_window_is_unconfirmed() ||
        certificate == NULL || private_key == NULL ||
        certificate_length == 0u || certificate_length > SECURITY_SERVICE_CERT_MAX_LEN ||
        private_key_length == 0u || private_key_length > SECURITY_SERVICE_KEY_MAX_LEN)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    /* One transaction: the new identity, the retained fallback identity and
     * the pending generation land together or not at all. */
    if (!security_store_v2_install_identity(image, certificate, certificate_length,
                                            private_key, private_key_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_audit_log("certificate-update",
                               "system",
                               "device-identity",
                               true,
                               image->identity_state == SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION
                                   ? "local certificate/private key updated; pending confirmation"
                                   : "local certificate/private key updated");
    vPortFree(image);
    return true;
}

bool security_service_provision_device_identity(const uint8_t *certificate,
                                                size_t certificate_length,
                                                const uint8_t *private_key,
                                                size_t private_key_length)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;

    if (store == NULL || ota_boot_window_is_unconfirmed())
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    if (!security_store_v2_provision_identity(image, certificate, certificate_length,
                                              private_key, private_key_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_audit_log("certificate-update", "system", "device-identity", true,
                               "local certificate/private key provisioned");
    vPortFree(image);
    return true;
}

bool security_service_get_device_certificate(security_service_blob_view_t *out_view)
{
    const security_service_store_t *store = security_service_store();

    if (out_view == NULL || store == NULL || store->local_certificate_length == 0u)
    {
        return false;
    }

    out_view->data = store->local_certificate;
    out_view->length = store->local_certificate_length;
    return true;
}

bool security_service_get_device_private_key(security_service_blob_view_t *out_view)
{
    const security_service_store_t *store = security_service_store();

    if (out_view == NULL || store == NULL || store->private_key_length == 0u)
    {
        return false;
    }

    out_view->data = store->private_key;
    out_view->length = store->private_key_length;
    return true;
}

bool security_service_get_trust_list(security_service_blob_view_t *out_view)
{
    const security_service_store_t *store = security_service_store();

    if (out_view == NULL || store == NULL)
    {
        return false;
    }

    out_view->data = store->trust_list;
    out_view->length = store->trust_list_length;
    return store->trust_list_length > 0u;
}

bool security_service_set_trust_list(const uint8_t *trust_list, size_t trust_list_length)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    const bool clearing = (trust_list == NULL || trust_list_length == 0u);
    const bool unchanged =
        store != NULL &&
        store->trust_list_length == trust_list_length &&
        ((trust_list_length == 0u) ||
         (trust_list != NULL && memcmp(store->trust_list, trust_list, trust_list_length) == 0));

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        trust_list_length > SECURITY_SERVICE_TRUST_LIST_MAX_LEN)
    {
        return false;
    }

    if (unchanged)
    {
        return true;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    /* Trust list, version and trust generations commit as one record. */
    if (!security_store_v2_set_trust_list(image, clearing ? NULL : trust_list, clearing ? 0u : trust_list_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_audit_log("trust-list-update",
                               "system",
                               "trust-list",
                               true,
                               clearing ? "trust list cleared" : "trust list updated");
    vPortFree(image);
    return true;
}

bool security_service_get_config_sequence_floor(uint32_t *out_floor)
{
    const security_service_store_t *store = security_service_store();

    if (out_floor == NULL || store == NULL)
    {
        return false;
    }

    *out_floor = store->config_package_sequence_floor;
    return true;
}

bool security_service_advance_config_sequence_floor(uint32_t sequence)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        sequence <= store->config_package_sequence_floor)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    if (!security_store_v2_advance_config_sequence(image, sequence) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_audit_log("config-package-sequence",
                               "system",
                               "device-configuration",
                               true,
                               "signed configuration sequence floor advanced");
    vPortFree(image);
    return true;
}

bool security_service_seed_trust_list_if_empty(const uint8_t *trust_list, size_t trust_list_length)
{
    const security_service_store_t *store = security_service_store();

    if (store == NULL || ota_boot_window_is_unconfirmed() ||
        trust_list == NULL || trust_list_length == 0u)
    {
        return false;
    }

    if (store->trust_list_length > 0u)
    {
        return true;
    }

    return security_service_set_trust_list(trust_list, trust_list_length);
}

bool security_service_get_trust_list_version(uint32_t *out_version)
{
    const security_service_store_t *store = security_service_store();

    if (out_version == NULL || store == NULL)
    {
        return false;
    }

    *out_version = store->trust_list_version;
    return true;
}

bool security_service_get_generations(security_service_generations_t *out_generations)
{
    const security_service_store_t *store = security_service_store();

    if (out_generations == NULL || store == NULL)
    {
        return false;
    }

    memset(out_generations, 0, sizeof(*out_generations));
    out_generations->trust_list_version = store->trust_list_version;
    out_generations->active_identity_generation = store->active_identity_generation;
    out_generations->pending_identity_generation = store->pending_identity_generation;
    out_generations->active_trust_generation = store->active_trust_generation;
    out_generations->pending_trust_generation = store->pending_trust_generation;
    out_generations->identity_pending_confirmation =
        store->identity_state == SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION;
    out_generations->identity_rotation_result = store->identity_rotation_result;
    out_generations->store_read_only = g_security_heap_view != NULL ||
                                       store != config_transaction_backend_payload_view(&g_security_backend,
                                                                                        CONFIG_TXN_ROLE_RUNNING);
    return true;
}

bool security_service_confirm_device_identity(void)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    const bool was_pending =
        store != NULL && store->identity_state == SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION;

    if (store == NULL)
    {
        return false;
    }

    /* Nothing to confirm on an ordinary start: no allocation, no write. */
    if (!was_pending && !(store->active_identity_generation == 0u && store->pending_identity_generation == 0u &&
                          store->local_certificate_length > 0u && store->private_key_length > 0u))
    {
        return true;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    if (!security_store_v2_confirm_identity(image))
    {
        vPortFree(image);
        return true;
    }

    if (!security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    if (was_pending)
    {
        security_service_audit_log("certificate-update", "system", "device-identity", true,
                                   "rotated identity confirmed by secure server start");
    }
    vPortFree(image);
    return true;
}

bool security_service_revert_unconfirmed_identity(void)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;

    if (store == NULL || store->identity_state != SECURITY_IDENTITY_STATE_PENDING_CONFIRMATION)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    if (!security_store_v2_revert_identity(image) || !security_service_commit_store(image))
    {
        vPortFree(image);
        security_service_audit_log("certificate-update", "system", "device-identity", false,
                                   "rotated identity failed; fallback restore failed");
        return false;
    }

    security_service_audit_log("certificate-update", "system", "device-identity", false,
                               "rotated identity failed secure server start; previous identity restored");
    vPortFree(image);
    return true;
}

const char *security_service_store_boot_action_to_string(void)
{
    return security_store_boot_action_to_string(g_security_boot_action);
}

bool security_service_is_commissioning_mode(void)
{
    /* Report the deadline itself, not only the flag, so diagnostics and
     * endpoint rebuilds never see an expired window as open while the
     * server loop has not consumed the expiry edge yet. */
    return g_commissioning_window_open &&
           security_service_now_us() < g_commissioning_deadline_us;
}

security_commissioning_result_t security_service_request_commissioning(bool open)
{
    const uint64_t now_us = security_service_now_us();

    if (!open)
    {
        /* Closing only removes permissive endpoint state and writes no
         * Flash, so it is allowed in every service/OTA state. */
        if (!g_commissioning_window_open)
        {
            return SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED;
        }

        g_commissioning_window_open = false;
        g_commissioning_deadline_us = 0u;
        return SECURITY_COMMISSIONING_RESULT_CLOSED;
    }

    if (g_commissioning_window_open)
    {
        /* Repeated administrative calls cannot extend a finite window. An
         * expired window whose endpoint closure has not been applied yet is
         * not reopened either: the request fails until the expiry edge has
         * rebuilt strict endpoints, so no call can bridge two windows. */
        return now_us < g_commissioning_deadline_us
                   ? SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN
                   : SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING;
    }

    if (security_service_store() == NULL)
    {
        return SECURITY_COMMISSIONING_RESULT_STORE_UNAVAILABLE;
    }

    if (ota_boot_window_is_unconfirmed())
    {
        return SECURITY_COMMISSIONING_RESULT_OTA_UNCONFIRMED;
    }

    if (now_us > UINT64_MAX - SECURITY_SERVICE_COMMISSIONING_WINDOW_US)
    {
        return SECURITY_COMMISSIONING_RESULT_CLOCK_LIMIT;
    }

    g_commissioning_deadline_us = now_us + SECURITY_SERVICE_COMMISSIONING_WINDOW_US;
    g_commissioning_window_open = true;
    return SECURITY_COMMISSIONING_RESULT_OPENED;
}

bool security_service_commissioning_result_changed(security_commissioning_result_t result)
{
    return result == SECURITY_COMMISSIONING_RESULT_OPENED ||
           result == SECURITY_COMMISSIONING_RESULT_CLOSED;
}

bool security_service_commissioning_result_succeeded(security_commissioning_result_t result)
{
    return security_service_commissioning_result_changed(result) ||
           result == SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN ||
           result == SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED;
}

const char *security_service_commissioning_result_to_string(security_commissioning_result_t result)
{
    switch (result)
    {
    case SECURITY_COMMISSIONING_RESULT_OPENED:
        return "opened";
    case SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN:
        return "already open; deadline unchanged";
    case SECURITY_COMMISSIONING_RESULT_CLOSED:
        return "closed";
    case SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED:
        return "already closed";
    case SECURITY_COMMISSIONING_RESULT_STORE_UNAVAILABLE:
        return "security store unavailable";
    case SECURITY_COMMISSIONING_RESULT_OTA_UNCONFIRMED:
        return "ota boot unconfirmed";
    case SECURITY_COMMISSIONING_RESULT_CLOCK_LIMIT:
        return "monotonic clock limit";
    case SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING:
        return "previous window expiry pending";
    default:
        return "unknown";
    }
}

bool security_service_expire_commissioning_window(void)
{
    if (!g_commissioning_window_open)
    {
        return false;
    }

    if (security_service_now_us() < g_commissioning_deadline_us)
    {
        return false;
    }

    g_commissioning_window_open = false;
    g_commissioning_deadline_us = 0u;
    return true;
}

bool security_service_get_last_auth_failure(uint32_t *out_epoch_s)
{
    if (out_epoch_s == NULL || g_last_auth_failure_epoch_s == 0u)
    {
        return false;
    }

    *out_epoch_s = g_last_auth_failure_epoch_s;
    return true;
}

uint32_t security_service_get_failed_login_count(void)
{
    return g_failed_login_count;
}

uint32_t security_service_get_trusted_client_count(void)
{
    static uint32_t last_count = 0u;
    security_service_blob_view_t trust_list = {0};
    mbedtls_x509_crt certificates;
    uint8_t *terminated = NULL;
    uint32_t count = 0u;
    int rc;

    if (!security_service_get_trust_list(&trust_list) || trust_list.length == 0u)
    {
        last_count = 0u;
        return 0u;
    }

    /* mbedTLS recognizes PEM only with its terminating NUL in the length; the
     * running verifiers add it in the same way. */
    if (trust_list.data[0] == '-' && trust_list.data[trust_list.length - 1u] != 0u)
    {
        terminated = pvPortMalloc(trust_list.length + 1u);
        if (terminated == NULL)
        {
            return last_count;
        }
        memcpy(terminated, trust_list.data, trust_list.length);
        terminated[trust_list.length] = 0u;
        trust_list.data = terminated;
        ++trust_list.length;
    }

    mbedtls_x509_crt_init(&certificates);
    rc = mbedtls_x509_crt_parse(&certificates, trust_list.data, trust_list.length);
    if (rc == 0)
    {
        for (const mbedtls_x509_crt *cursor = &certificates; cursor != NULL; cursor = cursor->next)
        {
            if (cursor->raw.len > 0u)
            {
                ++count;
            }
        }
    }
    mbedtls_x509_crt_free(&certificates);
    if (terminated != NULL)
    {
        vPortFree(terminated);
    }

    /* A memory shortage says nothing about the list: keep the last result. */
    if (rc != MBEDTLS_ERR_X509_ALLOC_FAILED && rc != MBEDTLS_ERR_PEM_ALLOC_FAILED)
    {
        last_count = count;
    }
    return last_count;
}

bool security_service_get_device_certificate_thumbprint(char *buffer, size_t buffer_size)
{
    security_service_blob_view_t certificate = {0};
    unsigned char digest[20];
    static const char hex[] = "0123456789ABCDEF";

    if (buffer == NULL || buffer_size < (SECURITY_SERVICE_CERT_THUMBPRINT_LEN + 1u) ||
        !security_service_get_device_certificate(&certificate) || certificate.length == 0u)
    {
        return false;
    }

    if (certificate.data[0] == '-')
    {
        /* A legacy PEM identity is no longer migrated to DER at boot: hash
         * the DER that clients receive on the secure channel, not the text. */
        mbedtls_x509_crt parsed;
        int rc;

        if (!security_service_parse_device_certificate(&parsed))
        {
            return false;
        }
        rc = mbedtls_sha1(parsed.raw.p, parsed.raw.len, digest);
        mbedtls_x509_crt_free(&parsed);
        if (rc != 0)
        {
            return false;
        }
    }
    else if (mbedtls_sha1(certificate.data, certificate.length, digest) != 0)
    {
        return false;
    }

    for (size_t i = 0u; i < sizeof(digest); ++i)
    {
        buffer[i * 2u] = hex[(digest[i] >> 4u) & 0x0Fu];
        buffer[i * 2u + 1u] = hex[digest[i] & 0x0Fu];
    }
    buffer[SECURITY_SERVICE_CERT_THUMBPRINT_LEN] = '\0';
    return true;
}

bool security_service_get_identity_uri_status(const char *application_uri,
                                              security_service_identity_uri_status_t *out_status)
{
    mbedtls_x509_crt certificate;

    if (application_uri == NULL || out_status == NULL)
    {
        return false;
    }

    memset(out_status, 0, sizeof(*out_status));
    out_status->result = SECURITY_CERT_URI_MALFORMED;
    if (!security_service_has_device_identity())
    {
        return true;
    }

    out_status->have_identity = true;
    /* Stored identities may be PEM: let mbedTLS decode, then read its DER. */
    if (security_service_parse_device_certificate(&certificate))
    {
        out_status->result = security_certificate_check_uri(certificate.raw.p,
                                                            certificate.raw.len,
                                                            application_uri,
                                                            out_status->certificate_uri,
                                                            sizeof(out_status->certificate_uri));
        mbedtls_x509_crt_free(&certificate);
    }
    return true;
}

void security_service_report_identity_uri(const char *application_uri)
{
    security_service_identity_uri_status_t status;
    security_service_blob_view_t certificate = {0};
    uint32_t key;

    if (!security_service_get_identity_uri_status(application_uri, &status) || !status.have_identity ||
        !security_service_get_device_certificate(&certificate))
    {
        return;
    }

    key = security_store_crc32((const uint8_t *)application_uri, strlen(application_uri)) ^
          security_store_crc32(certificate.data, certificate.length);
    if (status.result == SECURITY_CERT_URI_MATCH)
    {
        g_identity_uri_reported = false;
        return;
    }
    if (g_identity_uri_reported && g_identity_uri_reported_key == key)
    {
        return;
    }

    g_identity_uri_reported = true;
    g_identity_uri_reported_key = key;
    printf("[SECURITY]\tDevice certificate URI (%s, \"%s\") does not match ApplicationUri \"%s\"; "
           "rotate the identity\n",
           security_cert_uri_result_to_string(status.result),
           status.certificate_uri,
           application_uri);
    security_service_audit_log("identity-uri-mismatch",
                               "system",
                               "device-identity",
                               false,
                               security_cert_uri_result_to_string(status.result));
}

bool security_service_get_device_certificate_not_before(uint32_t *out_epoch_s)
{
    mbedtls_x509_crt certificate;
    bool ok = false;

    if (out_epoch_s == NULL)
    {
        return false;
    }

    if (!security_service_parse_device_certificate(&certificate))
    {
        return false;
    }

    ok = security_service_x509_time_to_epoch(&certificate.valid_from, out_epoch_s);
    mbedtls_x509_crt_free(&certificate);
    return ok;
}

bool security_service_get_device_certificate_not_after(uint32_t *out_epoch_s)
{
    mbedtls_x509_crt certificate;
    bool ok = false;

    if (out_epoch_s == NULL)
    {
        return false;
    }

    if (!security_service_parse_device_certificate(&certificate))
    {
        return false;
    }

    ok = security_service_x509_time_to_epoch(&certificate.valid_to, out_epoch_s);
    mbedtls_x509_crt_free(&certificate);
    return ok;
}

bool security_service_verify_password(const char *username,
                                      const uint8_t *password,
                                      size_t password_length)
{
    const security_service_store_t *store = security_service_store();
    int index;

    if (store == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    return security_service_verify_password_record(&store->users[index],
                                                   password,
                                                   password_length);
}

security_auth_result_t security_service_authenticate_user(const char *username,
                                                          const uint8_t *password,
                                                          size_t password_length,
                                                          security_user_role_t *out_role,
                                                          uint32_t *out_retry_after_ms)
{
    const security_service_store_t *store = security_service_store();
    const uint64_t now_us = security_service_now_us();
    security_service_auth_runtime_t *runtime = &g_unknown_auth_runtime;
    uint32_t retry_after_ms = 0u;
    int index;
    const char *audit_actor;

    if (out_role != NULL)
    {
        *out_role = SECURITY_ROLE_VIEWER;
    }

    if (out_retry_after_ms != NULL)
    {
        *out_retry_after_ms = 0u;
    }

    if (store == NULL || username == NULL || username[0] == '\0')
    {
        return SECURITY_AUTH_RESULT_INVALID_CREDENTIALS;
    }

    index = security_service_find_user_index(store, username);
    if (index >= 0)
    {
        runtime = &g_user_auth_runtime[index];
    }
    /* v0.6.1 D8: an unknown name may be a mistyped password; it is never
     * logged, persisted or published. */
    audit_actor = (index >= 0) ? username : AUDIT_JOURNAL_REDACTED_ACTOR;

    retry_after_ms = login_backoff_remaining_ms(runtime, now_us);
    if (retry_after_ms > 0u)
    {
        char details[64];

        if (out_retry_after_ms != NULL)
        {
            *out_retry_after_ms = retry_after_ms;
        }

        snprintf(details, sizeof(details), "locked retry_after_ms=%" PRIu32, retry_after_ms);
        security_service_note_auth_failure();
        security_service_audit_log("login", audit_actor, "session", false, details);
        return SECURITY_AUTH_RESULT_LOCKED_OUT;
    }

    if (index < 0 ||
        !security_service_verify_password_record(&store->users[index], password, password_length))
    {
        uint32_t backoff_ms;
        char details[64];

        backoff_ms = login_backoff_record_failure(runtime, now_us);

        if (out_retry_after_ms != NULL)
        {
            *out_retry_after_ms = backoff_ms;
        }

        snprintf(details, sizeof(details), "invalid-credentials retry_after_ms=%" PRIu32, backoff_ms);
        security_service_note_auth_failure();
        security_service_audit_log("login", audit_actor, "session", false, details);
        return SECURITY_AUTH_RESULT_INVALID_CREDENTIALS;
    }

    security_service_reset_auth_runtime(runtime);
    if (out_role != NULL)
    {
        *out_role = (security_user_role_t)store->users[index].role;
    }

    security_service_audit_log("login",
                               username,
                               "session",
                               true,
                               security_service_role_to_string((security_user_role_t)store->users[index].role));
    return SECURITY_AUTH_RESULT_SUCCESS;
}

bool security_service_get_role(const char *username, security_user_role_t *out_role)
{
    const security_service_store_t *store = security_service_store();
    int index;

    if (store == NULL || out_role == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0 || store->users[index].enabled == 0u)
    {
        return false;
    }

    *out_role = (security_user_role_t)store->users[index].role;
    return true;
}

bool security_service_get_account_id(const char *username, uint32_t *out_account_id)
{
    const security_service_store_t *store = security_service_store();
    int index;

    if (store == NULL || username == NULL || out_account_id == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    *out_account_id = g_user_account_id[index];
    return true;
}

bool security_service_user_has_factory_password(const char *username)
{
    const security_service_store_t *store = security_service_store();
    int index;

    if (store == NULL || username == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    return security_service_verify_password_record(&store->users[index],
                                                   (const uint8_t *)SECURITY_SERVICE_DEFAULT_ADMIN_PASSWORD,
                                                   strlen(SECURITY_SERVICE_DEFAULT_ADMIN_PASSWORD));
}

void security_service_audit_factory_password_block(const char *actor)
{
    security_service_audit_log("factory-password-block",
                               actor,
                               "admin-method",
                               false,
                               "change the factory password first");
}

bool security_service_add_user(const char *username,
                               const uint8_t *password,
                               size_t password_length,
                               security_user_role_t role)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    security_service_user_record_t *record = NULL;
    int index;

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        !security_service_username_is_valid(username) ||
        !security_service_new_password_is_acceptable(password, password_length) ||
        role < SECURITY_ROLE_VIEWER || role > SECURITY_ROLE_ADMIN)
    {
        return false;
    }

    index = security_service_find_free_user_index(store);
    if (security_service_find_user_index(store, username) >= 0 || index < 0)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    record = &image->users[index];
    memset(record, 0, sizeof(*record));
    record->in_use = 1u;
    record->enabled = 1u;
    record->role = (uint8_t)role;
    strcpy(record->username, username);

    if (!security_service_set_password_record(record, password, password_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_reset_user_runtime_by_index(index);
    security_service_renew_account_id(index);
    vPortFree(image);
    return true;
}

bool security_service_change_password(const char *username,
                                      const uint8_t *old_password,
                                      size_t old_password_length,
                                      const uint8_t *new_password,
                                      size_t new_password_length)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    int index;

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        !security_service_new_password_is_acceptable(new_password, new_password_length))
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    if (old_password != NULL && old_password_length > 0u &&
        !security_service_verify_password_record(&store->users[index],
                                                 old_password,
                                                 old_password_length))
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    if (!security_service_set_password_record(&image->users[index], new_password, new_password_length) ||
        !security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_reset_user_runtime_by_index(index);
    vPortFree(image);
    return true;
}

bool security_service_set_role(const char *username, security_user_role_t role)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    int index;
    const security_service_user_record_t *current_record;

    if (ota_boot_window_is_unconfirmed() || store == NULL ||
        role < SECURITY_ROLE_VIEWER || role > SECURITY_ROLE_ADMIN)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    current_record = &store->users[index];
    if (current_record->enabled == 0u)
    {
        return false;
    }

    if (current_record->role == (uint8_t)SECURITY_ROLE_ADMIN &&
        role != SECURITY_ROLE_ADMIN &&
        security_service_count_enabled_admins(store) <= 1u)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    image->users[index].role = (uint8_t)role;
    if (!security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_reset_user_runtime_by_index(index);
    vPortFree(image);
    return true;
}

bool security_service_disable_user(const char *username)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    int index;
    const security_service_user_record_t *current_record;

    if (ota_boot_window_is_unconfirmed() || store == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    current_record = &store->users[index];
    if (current_record->enabled == 0u)
    {
        return true;
    }

    if (current_record->role == (uint8_t)SECURITY_ROLE_ADMIN &&
        security_service_count_enabled_admins(store) <= 1u)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    image->users[index].enabled = 0u;
    if (!security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_reset_user_runtime_by_index(index);
    vPortFree(image);
    return true;
}

bool security_service_delete_user(const char *username)
{
    const security_service_store_t *store = security_service_store();
    security_service_store_t *image = NULL;
    int index;
    const security_service_user_record_t *current_record;

    if (ota_boot_window_is_unconfirmed() || store == NULL)
    {
        return false;
    }

    index = security_service_find_user_index(store, username);
    if (index < 0)
    {
        return false;
    }

    current_record = &store->users[index];
    if (current_record->role == (uint8_t)SECURITY_ROLE_ADMIN &&
        current_record->enabled != 0u &&
        security_service_count_enabled_admins(store) <= 1u)
    {
        return false;
    }

    image = security_service_allocate_image(store);
    if (image == NULL)
    {
        return false;
    }

    memset(&image->users[index], 0, sizeof(image->users[index]));
    if (!security_service_commit_store(image))
    {
        vPortFree(image);
        return false;
    }

    security_service_reset_user_runtime_by_index(index);
    security_service_renew_account_id(index);
    vPortFree(image);
    return true;
}

bool security_service_role_from_string(const char *text, security_user_role_t *out_role)
{
    if (text == NULL || out_role == NULL)
    {
        return false;
    }

    if (strcmp(text, "Viewer") == 0)
    {
        *out_role = SECURITY_ROLE_VIEWER;
        return true;
    }

    if (strcmp(text, "Operator") == 0)
    {
        *out_role = SECURITY_ROLE_OPERATOR;
        return true;
    }

    if (strcmp(text, "Service") == 0)
    {
        *out_role = SECURITY_ROLE_SERVICE;
        return true;
    }

    if (strcmp(text, "Admin") == 0)
    {
        *out_role = SECURITY_ROLE_ADMIN;
        return true;
    }

    return false;
}

const char *security_service_role_to_string(security_user_role_t role)
{
    switch (role)
    {
    case SECURITY_ROLE_VIEWER:
        return "Viewer";
    case SECURITY_ROLE_OPERATOR:
        return "Operator";
    case SECURITY_ROLE_SERVICE:
        return "Service";
    case SECURITY_ROLE_ADMIN:
        return "Admin";
    default:
        return "Unknown";
    }
}
