/**
 * @file
 * @brief Server lifecycle: `opcua_model_init`/`opcua_model_task` entry points,
 *        `UA_ServerConfig` construction (transport, security, historizing),
 *        and the `OpcUaTask` run loop (`model_core_task`).
 *
 * Responsibilities:
 * - `model_core_init` performs one-time PSRAM scratch allocation (bounded
 *   maintenance-export payload and HistoryRead sample buffer), seeds
 *   `opcua_model_context_t`'s config/pending-actions/PubSub-runtime fields,
 *   and registers `model_config_service_restart_callback` with
 *   `config_service` (v0.5.0 T6).
 * - `model_core_task` is the `OpcUaTask` entry point: requires an initialized
 *   network stack and (outside the synthetic benchmark profile) does not wait
 *   for DHCP, then loops building the `UA_ServerConfig` (buffers,
 *   security policies, access control, historizing), calling
 *   `UA_Server_newWithConfig`, building the address space, starting PubSub
 *   if enabled, and running the `UA_Server_run_iterate` poll loop -- until
 *   either a scheduled reboot fires (MCU reset, task never returns) or a
 *   controlled restart is armed (v0.5.0 T6: the server is torn down and the
 *   same loop body rebuilds it against the newly-committed configuration,
 *   without exiting the task).
 * - The `#ifdef UA_ENABLE_ENCRYPTION_MBEDTLS` block builds the secure
 *   `UA_ServerConfig`: bootstrap-identity seeding, trust-list/AcceptAll PKI
 *   selection by commissioning mode, and endpoint filtering.
 *
 * Controlled restart (v0.5.0 T6): `config_service_run_commit_extensions()`
 * unconditionally invokes the registered restart callback after every
 * successful configuration commit; `model_config_service_restart_callback`
 * (below) compares the current address-space snapshot with the committed
 * RUNNING configuration and, if they differ in an address-space-relevant
 * field, arms
 * `g_pending_actions.restart_pending` rather than tearing the server down
 * inline -- see that function's doc comment for why inline teardown is
 * unsafe here. `model_core_task`'s run loop notices the flag the moment its
 * current `UA_Server_run_iterate()` call returns (before any further client
 * request can be served), gracefully shuts the old server down, and loops
 * back to rebuild -- reusing exactly the same construction code cold boot
 * uses, never a second implementation of it. Existing sessions/subscriptions
 * do not survive a restart (same reconnect contract as a full firmware
 * reboot, deliberately -- see docs/releases/v0.5.0.md scope decision 6);
 * clients must reconnect, after which they see the new configuration's
 * address space. A transaction that does not change anything
 * `model_config_requires_server_reboot()` cares about never arms the flag,
 * so the running server, its sessions, and its subscriptions are completely
 * untouched.
 *
 * Ownership: `model_core_init`/`model_core_task` are the only functions that
 * allocate/free `g_model_maintenance_export_payload` and
 * `g_model_history_read_sample_buffer` (PSRAM); every other field this file
 * touches lives in the single `opcua_model_context_t` (`g_model_config`,
 * `g_pending_actions`, `g_default_*` saved access-control callbacks).
 *
 * Concurrency: `model_core_init` runs on whichever task calls
 * `opcua_model_init` (see `app/basic_profile/main.c`) before `OpcUaTask` is
 * created -- except its one re-entrant call from within `model_core_task`
 * itself to rebuild `g_model_config` before a restart, which runs on
 * `OpcUaTask`, between two server lifetimes, with no other task touching
 * model state at that point. Everything else in this file — the entire
 * `UA_ServerConfig` build sequence and the run loop — executes exclusively
 * on `OpcUaTask`. This ordering is safety-critical: `model_core_task` must
 * observe `g_model_initialized` before touching any model state, and every
 * `UA_ServerConfig` step that fails calls `vTaskDelete(NULL)` rather than
 * continuing with a partially-configured server -- with one exception: a
 * `model_build_address_space()` failure gets a single rollback-and-retry
 * against `config_service`'s LAST_KNOWN_GOOD configuration
 * (`config_service_rollback_running_to_last_known_good()`) before giving up,
 * since that failure mode is specifically "the just-committed configuration
 * cannot be brought up" rather than a construction-infrastructure fault; see
 * `model_core_task`'s restart handling.
 */
#include "opcua_model_internal.h"
#include "services/ota_boot_window.h"
#include "services/supervision_service.h"
#include "services/mqtt_recovery.h"

#include "services/benchmark_timing.h"
#include "services/ota_measurement.h"

#include <timers.h>

static void model_sample_resource_diagnostics(UA_Server *server)
{
    uint64_t timestamp_unix_us = 0u;
    const bool timestamp_valid = time_service_get_utc_time_us(&timestamp_unix_us);
    (void)diag_service_sample(time_us_64() / 1000u,
                              timestamp_valid,
                              timestamp_unix_us);
    if (server != NULL)
    {
        UA_ServerResourceUsage usage;
        const UA_StatusCode usage_status = UA_Server_getResourceUsage(server, &usage);
        if (usage_status == UA_STATUSCODE_GOOD && usage.publishRequestsAvailable &&
            usage.publishRequestsCurrent <= UINT32_MAX &&
            usage.publishRequestsPeak <= UINT32_MAX &&
            usage.publishRequestsCapacity <= UINT32_MAX)
        {
            if (opcua_resource_service_observe(OPCUA_RESOURCE_SERVICE_PUBLISH_REQUESTS,
                                               (uint32_t)usage.publishRequestsCurrent,
                                               (uint32_t)usage.publishRequestsPeak,
                                               (uint32_t)usage.publishRequestsCapacity) !=
                OPCUA_RESOURCE_SERVICE_STATUS_OK)
            {
                (void)opcua_resource_service_invalidate(
                    OPCUA_RESOURCE_SERVICE_PUBLISH_REQUESTS);
            }
        }
        else
        {
            (void)opcua_resource_service_invalidate(OPCUA_RESOURCE_SERVICE_PUBLISH_REQUESTS);
        }
        if (usage_status == UA_STATUSCODE_GOOD && usage.eventQueueAvailable &&
            usage.eventQueueCurrent <= UINT32_MAX &&
            usage.eventQueuePeak <= UINT32_MAX &&
            usage.eventQueueCapacity <= UINT32_MAX)
        {
            if (opcua_resource_service_observe(OPCUA_RESOURCE_SERVICE_EVENT_QUEUE,
                                               (uint32_t)usage.eventQueueCurrent,
                                               (uint32_t)usage.eventQueuePeak,
                                               (uint32_t)usage.eventQueueCapacity) !=
                OPCUA_RESOURCE_SERVICE_STATUS_OK)
            {
                (void)opcua_resource_service_invalidate(OPCUA_RESOURCE_SERVICE_EVENT_QUEUE);
            }
        }
        else
        {
            (void)opcua_resource_service_invalidate(OPCUA_RESOURCE_SERVICE_EVENT_QUEUE);
        }
        if (usage_status == UA_STATUSCODE_GOOD && usage.eventQueueDropsAvailable)
        {
            const uint64_t previous = model_context_get()->opcua_event_drops_last_raw;
            const uint64_t previous_wraps =
                model_context_get()->opcua_event_drops_last_wrap_count;
            if (usage.eventQueueDropsWrapCount >= previous_wraps &&
                usage.eventQueueDropsWrapCount - previous_wraps <= 1u)
            {
                if (opcua_resource_service_add_event_queue_drops(
                        usage.eventQueueDrops - previous) != OPCUA_RESOURCE_SERVICE_STATUS_OK)
                {
                    (void)opcua_resource_service_invalidate_event_queue_drops();
                }
                model_context_get()->opcua_event_drops_last_raw = usage.eventQueueDrops;
                model_context_get()->opcua_event_drops_last_wrap_count =
                    usage.eventQueueDropsWrapCount;
            }
            else
            {
                (void)opcua_resource_service_invalidate_event_queue_drops();
            }
        }
        else
        {
            (void)opcua_resource_service_invalidate_event_queue_drops();
        }
        if (usage_status == UA_STATUSCODE_GOOD && usage.rejectedRequestsAvailable)
        {
            const uint64_t previous = model_context_get()->opcua_rejected_requests_last_raw;
            const uint64_t previous_wraps =
                model_context_get()->opcua_rejected_requests_last_wrap_count;
            if (usage.rejectedRequestsWrapCount >= previous_wraps &&
                usage.rejectedRequestsWrapCount - previous_wraps <= 1u)
            {
                if (opcua_resource_service_add_rejected_requests(
                        usage.rejectedRequests - previous) != OPCUA_RESOURCE_SERVICE_STATUS_OK)
                {
                    (void)opcua_resource_service_invalidate_rejected_requests();
                }
                model_context_get()->opcua_rejected_requests_last_raw =
                    usage.rejectedRequests;
                model_context_get()->opcua_rejected_requests_last_wrap_count =
                    usage.rejectedRequestsWrapCount;
            }
            else
            {
                (void)opcua_resource_service_invalidate_rejected_requests();
            }
        }
        else
        {
            (void)opcua_resource_service_invalidate_rejected_requests();
        }
    }
    g_model_opcua_resource_snapshot_cache_available =
        opcua_resource_service_get_snapshot(&g_model_opcua_resource_snapshot_cache);

    /* Allocation is deliberately retried on the fixed snapshot cadence.
     * Failing to reserve the adapter cache must not make the server start
     * fail or fabricate zero-valued resource telemetry. */
    if (g_model_resource_snapshot_cache == NULL)
    {
        if (psram_allocator_is_ready())
        {
            g_model_resource_snapshot_cache =
                (diag_service_snapshot_t *)psram_malloc(sizeof(*g_model_resource_snapshot_cache));
            g_model_resource_snapshot_cache_in_psram =
                g_model_resource_snapshot_cache != NULL;
        }
        if (g_model_resource_snapshot_cache == NULL)
        {
            g_model_resource_snapshot_cache =
                (diag_service_snapshot_t *)pvPortMalloc(sizeof(*g_model_resource_snapshot_cache));
            g_model_resource_snapshot_cache_in_psram = false;
        }
        g_model_resource_snapshot_cache_available = false;
    }
}

/**
 * @brief Fallback deadline for `UA_Server_run_shutdown()` during a
 *        controlled restart (v0.5.0 T6).
 *
 * Root cause (found on hardware 2026-08-31): open62541's
 * `UA_BinaryProtocolManager` network callback accepts and fully activates
 * new incoming connections on the listening socket even after the
 * component has been told to stop (no check of its own STOPPING state
 * before creating a new SecureChannel), while `UA_Server_run_shutdown()`'s
 * drain loop waits for the SecureChannel list to become empty. Any client
 * that reconnects during the drain window -- completely normal client
 * behavior, and exactly what happens if the original client (or any
 * monitoring/SCADA client) retries after the expected disconnect --
 * keeps that list non-empty forever, so the call never returns. This is
 * upstream open62541 behavior, present in both v1.5.3 and v1.5.7; not a
 * version-specific regression.
 *
 * `UA_Server_run_shutdown()` is a single blocking call on OpcUaTask, which
 * cannot time itself out of its own blocking call. `model_shutdown_deadline_timer_cb()`
 * runs on the independent Timer Service Task instead: armed for
 * `MODEL_SHUTDOWN_TIMEOUT_MS` right before the call, disarmed right after
 * it returns. If it fires, the call is presumed stuck in the livelock
 * above and `diag_service_reboot()` (the same hardware-watchdog-based hard
 * reset already used for `g_pending_actions.reboot_pending`) is used as a
 * fallback -- it works via `watchdog_reboot()`'s countdown in silicon, so
 * it fires regardless of what OpcUaTask is doing.
 */
#define MODEL_SHUTDOWN_TIMEOUT_MS 8000u

static void model_shutdown_deadline_timer_cb(TimerHandle_t timer)
{
    (void)timer;
    printf("[OPC UA]\tUA_Server_run_shutdown did not complete within %u ms "
           "(a reconnecting client likely kept a SecureChannel open through "
           "the shutdown drain) -- falling back to a hard reboot\n",
           (unsigned)MODEL_SHUTDOWN_TIMEOUT_MS);
    fflush(stdout);
    diag_service_reboot(10u);
}

/** @brief Lazily-created, reused across every controlled restart. */
static TimerHandle_t model_get_shutdown_deadline_timer(void)
{
    static TimerHandle_t timer = NULL;
    if (timer == NULL)
    {
        timer = xTimerCreate("RestartDeadline",
                             pdMS_TO_TICKS(MODEL_SHUTDOWN_TIMEOUT_MS),
                             pdFALSE, NULL, model_shutdown_deadline_timer_cb);
        if (timer == NULL)
        {
            printf("[OPC UA]\tFailed to create restart-deadline timer; "
                   "a stuck UA_Server_run_shutdown() will hang indefinitely\n");
            fflush(stdout);
        }
    }
    return timer;
}

#ifdef UA_ENABLE_ENCRYPTION_MBEDTLS
/**
 * @brief Compiled-in, non-secret placeholder TLS server identity
 *        (`TEST_SRV_CRT_RSA_SHA256_DER`/`TEST_SRV_KEY_RSA_PEM`, from
 *        `test_certs.h`), used only by `model_seed_bootstrap_identity_if_needed`
 *        to give a freshly-flashed device *some* identity to start a secure
 *        server with before a real one is provisioned.
 * @note Same key material on every device running this firmware image; not
 *       a production-quality identity. Never used once
 *       `security_service_has_device_identity()` reports a real,
 *       non-bootstrap identity.
 */
static const uint8_t g_bootstrap_device_certificate[] = TEST_SRV_CRT_RSA_SHA256_DER;
/** @brief Private key half of `g_bootstrap_device_certificate`. Same
 *         non-production caveat applies. */
static const uint8_t g_bootstrap_device_private_key[] = TEST_SRV_KEY_RSA_PEM;
#endif

/**
 * @brief `config_service_restart_fn` registered with `config_service` (v0.5.0
 * T6): decides, via the address-space snapshot and the service-owned RUNNING
 * configuration, whether the active OPC UA namespace needs rebuilding, and
 * if so arms a deferred, in-place server restart.
 *
 * Cannot rebuild `UA_Server` synchronously from here. This function runs
 * inside `config_service_apply()`/`config_service_replace_and_save()`,
 * which — for every caller in this codebase today
 * (`model_apply_config`/`model_apply_imported_config` in
 * `model_configuration.c`, the replace-and-save path in `model_ota.c`,
 * `config_reset_service_execute` reached from `model_factory_reset`) —
 * executes from an OPC UA method callback: already nested inside the very
 * `UA_Server_run_iterate()` call that owns the live `server` pointer's call
 * stack (`model_core_task`'s run loop is the only thing that calls
 * `UA_Server_run_iterate`, on `OpcUaTask`). Deleting/rebuilding `UA_Server`
 * from here would free memory that outer call frame is still using once
 * this callback returns (e.g. `model_apply_config` itself dereferences
 * `server` again immediately after `config_service_apply()` returns, via
 * `model_refresh_amb_locations`). Instead this arms
 * `g_pending_actions.restart_pending`, mirroring the existing
 * `reboot_pending` deferral pattern (`model_schedule_reboot`);
 * `model_core_task`'s run loop notices it the moment the current
 * `UA_Server_run_iterate()` call returns — before any further client
 * request can be served — and performs the actual teardown/rebuild there.
 * Single-tasked execution is what keeps this equivalent, from a
 * client-observable standpoint, to doing it inline: no request can be
 * served against the old namespace in the gap.
 *
 * @param new_config The just-committed configuration.
 * @param previous_config The configuration @p new_config replaced.
 */
static void model_config_service_restart_callback(const device_profile_config_t *new_config,
                                                   const device_profile_config_t *previous_config)
{
    /* The callback parameters are useful to config_service's generic contract,
     * but the authoritative lifecycle comparison is the snapshot that built
     * the live namespace against the now-committed RUNNING configuration. This
     * also recovers deterministically if a prior restart notification was
     * missed and the snapshot was already stale before this commit. */
    bool requires_restart;
    (void)new_config;
    (void)previous_config;

    requires_restart = model_address_space_snapshot_requires_server_restart();
    if (!requires_restart)
    {
        return;
    }

    g_pending_actions.restart_pending = true;
}

#ifdef UA_ENABLE_PUBSUB
/* OpcUaTask only. Never rebuild a partial object graph or reconnect from
 * a transport callback. Reuse the same writer ids after the loop drains. */
static void model_poll_mqtt(UA_Server *server, mqtt_recovery_t *retry, uint32_t now, bool online)
{
    if (!g_model_pubsub.configured)
        return;
    if (g_model_pubsub.active && (!online || g_model_pubsub.failed))
    {
        g_model_pubsub.active = false;
        UA_Server_disableAllPubSubComponents(server);
        mqtt_recovery_failed(retry, now);
    }
    if (g_model_pubsub.active || !online || !mqtt_recovery_due(retry, now))
        return;
    g_model_pubsub.failed = false;
    const UA_StatusCode status = UA_Server_enableAllPubSubComponents(server);
    if (status != UA_STATUSCODE_GOOD || g_model_pubsub.failed)
    {
        UA_Server_disableAllPubSubComponents(server);
        mqtt_recovery_failed(retry, now);
        printf("[OPC UA]\tFailed to enable PubSub components: 0x%x (%s)\n",
               status, UA_StatusCode_name(status));
        return;
    }
    g_model_pubsub.active = true;
    mqtt_recovery_started(retry, now);
    log_opcua_heap("PubSub enabled");
    ua_port_alloc_log_stats("PubSub enabled");
}
#endif

static bool model_prepare_optional_buffers(void)
{
    if (!psram_allocator_is_ready())
    {
        printf("[OPC UA]\tMaintenance export scratch requires PSRAM\n");
        return false;
    }
    if (!g_model_maintenance_export_payload)
    {
        g_model_maintenance_export_payload =
            (char *)psram_malloc(MODEL_MAINTENANCE_EXPORT_PAYLOAD_CAPACITY);
        if (!g_model_maintenance_export_payload)
            printf("[OPC UA]\tMaintenance export scratch allocation failed (%u bytes)\n",
                   (unsigned)MODEL_MAINTENANCE_EXPORT_PAYLOAD_CAPACITY);
    }
#ifdef UA_ENABLE_HISTORIZING
    if (!g_model_history_read_sample_buffer)
        g_model_history_read_sample_buffer = (history_service_channel_sample_t *)psram_malloc(
            HISTORY_SERVICE_MAX_RETURN_COUNT * sizeof(*g_model_history_read_sample_buffer));
    if (!g_model_history_read_sample_buffer)
        return false;
#endif
    return g_model_maintenance_export_payload != NULL;
}

bool model_core_init(const opcua_model_config_t *config)
{
    if (config == NULL)
        return false;
    /* Missing scratch is local to the corresponding adapter. The
     * candidate must still meet the original OTA health requirements. */
    if (!model_prepare_optional_buffers() && ota_boot_window_is_unconfirmed())
    {
        ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA, OTA_BOOT_HEALTH_FAILED, 1u);
        return false;
    }

    g_model_config = *config;
    g_pending_actions.reboot_pending = false;
    g_pending_actions.reboot_due_tick = 0;
    g_pending_actions.restart_pending = false;
    g_pending_actions.identify_blink_active = false;
    g_pending_actions.identify_next_tick = 0;
    g_pending_actions.identify_toggles_remaining = 0u;
    g_pending_actions.identify_led_on = false;
#ifdef UA_ENABLE_PUBSUB
    model_pubsub_reset_runtime();
#endif
    g_model_initialized = true;
    /* Idempotent: re-registering the same pointer on every call (including
     * the T6 restart re-init below) is a harmless no-op. */
    config_service_set_restart_callback(model_config_service_restart_callback);
    return true;
}

#ifdef UA_ENABLE_ENCRYPTION_MBEDTLS
void model_clear_runtime_security_config(UA_ServerConfig *config)
{
    if (config == NULL)
    {
        return;
    }

    if (config->accessControl.clear != NULL)
    {
        config->accessControl.clear(&config->accessControl);
        memset(&config->accessControl, 0, sizeof(config->accessControl));
    }

    if (config->secureChannelPKI.clear != NULL)
    {
        config->secureChannelPKI.clear(&config->secureChannelPKI);
        memset(&config->secureChannelPKI, 0, sizeof(config->secureChannelPKI));
    }

    if (config->sessionPKI.clear != NULL)
    {
        config->sessionPKI.clear(&config->sessionPKI);
        memset(&config->sessionPKI, 0, sizeof(config->sessionPKI));
    }

    for (size_t i = 0u; i < config->endpointsSize; ++i)
    {
        UA_EndpointDescription_clear(&config->endpoints[i]);
    }
    UA_free(config->endpoints);
    config->endpoints = NULL;
    config->endpointsSize = 0u;

    for (size_t i = 0u; i < config->securityPoliciesSize; ++i)
    {
        config->securityPolicies[i].clear(&config->securityPolicies[i]);
    }
    UA_free(config->securityPolicies);
    config->securityPolicies = NULL;
    config->securityPoliciesSize = 0u;

}

void model_clear_server_urls(UA_ServerConfig *config)
{
    if (config == NULL)
    {
        return;
    }

    for (size_t i = 0u; i < config->serverUrlsSize; ++i)
    {
        UA_String_clear(&config->serverUrls[i]);
    }
    UA_free(config->serverUrls);
    config->serverUrls = NULL;
    config->serverUrlsSize = 0u;
}

static const char k_model_opc_tcp_url_format[] = "opc.tcp://%s:%u/";

UA_StatusCode model_configure_server_url(UA_ServerConfig *config,
                                                const char *hostname,
                                                uint16_t port)
{
    char endpoint_url[160];
    UA_String url;
    UA_StatusCode status;

    if (config == NULL || hostname == NULL || hostname[0] == '\0')
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    snprintf(endpoint_url, sizeof(endpoint_url), k_model_opc_tcp_url_format,
             hostname, (unsigned)port);
    url = UA_STRING(endpoint_url);

    model_clear_server_urls(config);
    config->serverUrls = (UA_String *)UA_Array_new(1u, &UA_TYPES[UA_TYPES_STRING]);
    if (config->serverUrls == NULL)
    {
        return UA_STATUSCODE_BADOUTOFMEMORY;
    }

    status = UA_String_copy(&url, &config->serverUrls[0]);
    if (status != UA_STATUSCODE_GOOD)
    {
        model_clear_server_urls(config);
        return status;
    }

    config->serverUrlsSize = 1u;
    return UA_STATUSCODE_GOOD;
}

/* Publish a late DHCP lease for discovery without rebuilding the server or
 * touching the live endpoint/listener configuration. The replacement is fully
 * allocated before the application description is changed, so allocation or
 * copy failure preserves the prior discovery URL array. */
static UA_StatusCode model_publish_discovery_url(UA_ServerConfig *config,
                                                  const network_manager_status_t *network_status,
                                                  uint16_t port)
{
    char endpoint_url[160];
    UA_String endpoint_string;
    UA_String *replacement_urls;
    UA_String *previous_urls;
    size_t previous_urls_size;
    UA_StatusCode status;

    if (config == NULL || network_status == NULL || !network_status->initialized ||
        !network_status->has_ipv4 || network_status->ipv4_address[0] == '\0')
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    const int written = snprintf(endpoint_url, sizeof(endpoint_url),
                                 k_model_opc_tcp_url_format,
                                 network_status->ipv4_address, (unsigned)port);
    if (written < 0 || (size_t)written >= sizeof(endpoint_url))
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }
    endpoint_string = UA_STRING(endpoint_url);

    replacement_urls = (UA_String *)UA_Array_new(1u, &UA_TYPES[UA_TYPES_STRING]);
    if (replacement_urls == NULL)
    {
        return UA_STATUSCODE_BADOUTOFMEMORY;
    }

    status = UA_String_copy(&endpoint_string, &replacement_urls[0]);
    if (status != UA_STATUSCODE_GOOD)
    {
        UA_String_clear(&replacement_urls[0]);
        UA_free(replacement_urls);
        return status;
    }

    previous_urls = config->applicationDescription.discoveryUrls;
    previous_urls_size = config->applicationDescription.discoveryUrlsSize;
    config->applicationDescription.discoveryUrls = replacement_urls;
    config->applicationDescription.discoveryUrlsSize = 1u;

    for (size_t index = 0u; index < previous_urls_size; ++index)
    {
        UA_String_clear(&previous_urls[index]);
    }
    UA_free(previous_urls);
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode model_configure_application_uri(UA_ServerConfig *config)
{
    const device_profile_config_t *device_config = config_service_get();
    const char *configured_uri = MODEL_BOOTSTRAP_APPLICATION_URI;
    UA_String application_uri;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    if (device_config != NULL && device_config->product_instance_uri[0] != '\0')
    {
        configured_uri = device_config->product_instance_uri;
    }

    application_uri = UA_STRING((char *)configured_uri);

    UA_String_clear(&config->applicationDescription.applicationUri);
    return UA_String_copy(&application_uri, &config->applicationDescription.applicationUri);
}

UA_StatusCode model_seed_bootstrap_identity_if_needed(void)
{
    /* The mbedTLS policy loads both PEM and DER into its own DER copy.
     * Preserve the stored bytes, thumbprint and pending fallback on restart. */
    if (security_service_has_device_identity())
    {
        return UA_STATUSCODE_GOOD;
    }

    if (!security_service_seed_device_identity_if_missing(g_bootstrap_device_certificate,
                                                          sizeof(g_bootstrap_device_certificate),
                                                          g_bootstrap_device_private_key,
                                                          sizeof(g_bootstrap_device_private_key) - 1u))
    {
        return UA_STATUSCODE_BADINTERNALERROR;
    }

    printf("[OPC UA]\tSeeded bootstrap device certificate into security store\n");
    fflush(stdout);
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode model_configure_secure_access_control(UA_ServerConfig *config)
{
    UA_UsernamePasswordLogin placeholder_login;
    UA_StatusCode status;
    const UA_String *username_policy_uri = &UA_SECURITY_POLICY_NONE_URI;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    placeholder_login.username = UA_STRING((char *)"bootstrap");
    placeholder_login.password = UA_STRING((char *)"bootstrap");

    status = UA_AccessControl_defaultWithLoginCallback(config,
                                                       true,
                                                       username_policy_uri,
                                                       1u,
                                                       &placeholder_login,
                                                       model_login_callback,
                                                       NULL);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    g_default_activate_session = config->accessControl.activateSession;
    g_default_close_session = config->accessControl.closeSession;
    g_default_get_user_executable = config->accessControl.getUserExecutable;
    g_default_get_user_executable_on_object = config->accessControl.getUserExecutableOnObject;
    g_default_get_user_access_level = config->accessControl.getUserAccessLevel;
    g_default_allow_browse_node = config->accessControl.allowBrowseNode;

    config->accessControl.activateSession = model_activate_session_secure_wrapper;
    config->accessControl.closeSession = model_close_session_secure_wrapper;
    config->accessControl.getUserExecutable = model_get_user_executable_wrapper;
    config->accessControl.getUserExecutableOnObject = model_get_user_executable_on_object_wrapper;
    config->accessControl.getUserAccessLevel = model_get_user_access_level_wrapper;
    config->accessControl.allowBrowseNode = model_allow_browse_node_wrapper;
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode model_keep_only_none_and_signandencrypt_endpoints(UA_ServerConfig *config)
{
    UA_EndpointDescription *filtered = NULL;
    size_t keep_count = 0u;
    size_t out_index = 0u;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        const UA_EndpointDescription *endpoint = &config->endpoints[i];
        if (endpoint->securityMode == UA_MESSAGESECURITYMODE_NONE ||
            endpoint->securityMode == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT)
        {
            ++keep_count;
        }
    }

    if (keep_count == 0u || keep_count == config->endpointsSize)
    {
        return UA_STATUSCODE_GOOD;
    }

    filtered = (UA_EndpointDescription *)UA_Array_new(keep_count,
                                                      &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
    if (filtered == NULL)
    {
        return UA_STATUSCODE_BADOUTOFMEMORY;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        const UA_EndpointDescription *endpoint = &config->endpoints[i];
        UA_StatusCode status;

        if (endpoint->securityMode != UA_MESSAGESECURITYMODE_NONE &&
            endpoint->securityMode != UA_MESSAGESECURITYMODE_SIGNANDENCRYPT)
        {
            continue;
        }

        status = UA_EndpointDescription_copy(endpoint, &filtered[out_index]);
        if (status != UA_STATUSCODE_GOOD)
        {
            UA_Array_delete(filtered, keep_count, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
            return status;
        }
        ++out_index;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        UA_EndpointDescription_clear(&config->endpoints[i]);
    }
    UA_free(config->endpoints);
    config->endpoints = filtered;
    config->endpointsSize = keep_count;
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode model_keep_only_signandencrypt_endpoints(UA_ServerConfig *config)
{
    UA_EndpointDescription *filtered = NULL;
    size_t keep_count = 0u;
    size_t out_index = 0u;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        if (config->endpoints[i].securityMode == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT)
        {
            ++keep_count;
        }
    }

    if (keep_count == 0u || keep_count == config->endpointsSize)
    {
        return UA_STATUSCODE_GOOD;
    }

    filtered = (UA_EndpointDescription *)UA_Array_new(keep_count,
                                                      &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
    if (filtered == NULL)
    {
        return UA_STATUSCODE_BADOUTOFMEMORY;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        UA_StatusCode status;

        if (config->endpoints[i].securityMode != UA_MESSAGESECURITYMODE_SIGNANDENCRYPT)
        {
            continue;
        }

        status = UA_EndpointDescription_copy(&config->endpoints[i], &filtered[out_index]);
        if (status != UA_STATUSCODE_GOOD)
        {
            UA_Array_delete(filtered, keep_count, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
            return status;
        }
        ++out_index;
    }

    for (size_t i = 0; i < config->endpointsSize; ++i)
    {
        UA_EndpointDescription_clear(&config->endpoints[i]);
    }
    UA_free(config->endpoints);
    config->endpoints = filtered;
    config->endpointsSize = keep_count;
    return UA_STATUSCODE_GOOD;
}

#if RP2_BENCHMARK_PROFILE_ENABLED && RP2_BENCHMARK_SECURITY_NONE
/* The security-off benchmark image is deliberately an endpoint-level test
 * mode.  It installs no Basic256Sha256 endpoint or policy, but reuses the
 * normal username-login callback and every role wrapper.  This keeps
 * authentication and authorization observable while making the plaintext
 * transport explicit in the build profile. */
static UA_StatusCode model_configure_benchmark_none_server(UA_ServerConfig *config)
{
    UA_StatusCode status;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    model_clear_runtime_security_config(config);
    status = model_configure_secure_access_control(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    /* open62541 suppresses Username token policies on a None endpoint unless
     * this explicit test-only exception is enabled. The normal access-control
     * callback and role checks remain in force; credentials are deliberately
     * sent in clear text only by the selected benchmark image. */
    config->allowNonePolicyPassword = true;

    status = UA_ServerConfig_addSecurityPolicyNone(config, NULL);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    return UA_ServerConfig_addEndpoint(config,
                                       UA_SECURITY_POLICY_NONE_URI,
                                       UA_MESSAGESECURITYMODE_NONE);
}
#endif

UA_StatusCode model_limit_insecure_endpoints_to_anonymous(UA_ServerConfig *config)
{
    size_t endpoint_index;

    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

    for (endpoint_index = 0; endpoint_index < config->endpointsSize; ++endpoint_index)
    {
        UA_EndpointDescription *endpoint = &config->endpoints[endpoint_index];
        size_t token_index;
        UA_UserTokenPolicy *anonymous_only = NULL;
        UA_StatusCode status;

        if (endpoint->securityMode != UA_MESSAGESECURITYMODE_NONE)
        {
            continue;
        }

        for (token_index = 0; token_index < endpoint->userIdentityTokensSize; ++token_index)
        {
            if (endpoint->userIdentityTokens[token_index].tokenType == UA_USERTOKENTYPE_ANONYMOUS)
            {
                break;
            }
        }

        if (token_index >= endpoint->userIdentityTokensSize || endpoint->userIdentityTokensSize == 1u)
        {
            continue;
        }

        anonymous_only = (UA_UserTokenPolicy *)UA_Array_new(1u, &UA_TYPES[UA_TYPES_USERTOKENPOLICY]);
        if (anonymous_only == NULL)
        {
            return UA_STATUSCODE_BADOUTOFMEMORY;
        }

        status = UA_UserTokenPolicy_copy(&endpoint->userIdentityTokens[token_index], &anonymous_only[0]);
        if (status != UA_STATUSCODE_GOOD)
        {
            UA_Array_delete(anonymous_only, 1u, &UA_TYPES[UA_TYPES_USERTOKENPOLICY]);
            return status;
        }

        UA_Array_delete(endpoint->userIdentityTokens,
                        endpoint->userIdentityTokensSize,
                        &UA_TYPES[UA_TYPES_USERTOKENPOLICY]);
        endpoint->userIdentityTokens = anonymous_only;
        endpoint->userIdentityTokensSize = 1u;

        /* Keep the compatibility discovery endpoint strictly "None":
           some clients are sensitive to a non-empty serverCertificate
           on SecurityPolicy#None / MessageSecurityMode=None. */
        UA_ByteString_clear(&endpoint->serverCertificate);
    }

    return UA_STATUSCODE_GOOD;
}

UA_StatusCode model_configure_secure_server(UA_ServerConfig *config)
{
    if (config == NULL)
    {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }

#if RP2_BENCHMARK_PROFILE_ENABLED && RP2_BENCHMARK_SECURITY_NONE
    /* Test-only: do not seed or load the production certificate/trust
     * lifecycle for an image which intentionally has exactly one None
     * endpoint.  model_configure_benchmark_none_server retains the normal
     * username identity and role authorization callbacks. */
    return model_configure_benchmark_none_server(config);
#else
    security_service_blob_view_t certificate = {0};
    security_service_blob_view_t private_key = {0};
    security_service_blob_view_t trust_list = {0};
    /* Consume an expiry edge that elapsed before this rebuild: the endpoints
     * built below already reflect it, so the loop poll must not schedule a
     * second restart for the same transition. */
    const bool expired_before_rebuild = security_service_expire_commissioning_window();
    const bool commissioning_mode =
        !expired_before_rebuild && security_service_is_commissioning_mode();
    const bool have_trust_list = security_service_get_trust_list(&trust_list);
    UA_ByteString local_certificate = UA_BYTESTRING_NULL;
    UA_ByteString local_private_key = UA_BYTESTRING_NULL;
    UA_NodeId default_application_group =
        UA_NS0ID(SERVERCONFIGURATION_CERTIFICATEGROUPS_DEFAULTAPPLICATIONGROUP);
    UA_NodeId default_user_token_group =
        UA_NS0ID(SERVERCONFIGURATION_CERTIFICATEGROUPS_DEFAULTUSERTOKENGROUP);
    UA_StatusCode status;

    status = model_seed_bootstrap_identity_if_needed();
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    if (!security_service_get_device_certificate(&certificate) ||
        !security_service_get_device_private_key(&private_key))
    {
        return UA_STATUSCODE_BADINTERNALERROR;
    }

    local_certificate.data = (UA_Byte *)certificate.data;
    local_certificate.length = certificate.length;
    local_private_key.data = (UA_Byte *)private_key.data;
    local_private_key.length = private_key.length;

    model_clear_runtime_security_config(config);

    /* No silent downgrade: if the device is already out of commissioning
     * mode but has no trust list, startup fails hard here rather than
     * falling back to commissioning/AcceptAll on its own. Leaving strict
     * mode requires an explicit, audited model_enter_commissioning_mode
     * call (model_security.c) — see docs/code/modules/opcua_model.md#access-control. */
    if (!commissioning_mode && !have_trust_list)
    {
        printf("[OPC UA]\tStrict security mode requires a provisioned trust list\n");
        fflush(stdout);
        return UA_STATUSCODE_BADCONFIGURATIONERROR;
    }

    if (!commissioning_mode && have_trust_list)
    {
        status = security_certificate_group_service_configure(&config->secureChannelPKI,
                                                              &default_application_group,
                                                              config->logging);
        if (status == UA_STATUSCODE_GOOD)
        {
            status = security_certificate_group_service_configure(&config->sessionPKI,
                                                                  &default_user_token_group,
                                                                  config->logging);
        }

        if (status == UA_STATUSCODE_GOOD)
        {
            printf("[OPC UA]\tStrict mode enabled: using flash-backed trust list backend\n");
            fflush(stdout);
        }
    }
    else
    {
        UA_CertificateGroup_AcceptAll(&config->secureChannelPKI);
        UA_CertificateGroup_AcceptAll(&config->sessionPKI);
        status = UA_STATUSCODE_GOOD;
        printf("[OPC UA]\tCommissioning mode enabled: using AcceptAll client certificate verification\n");
        fflush(stdout);
    }

    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    status = UA_ServerConfig_addSecurityPolicyBasic256Sha256(config,
                                                             &local_certificate,
                                                             &local_private_key);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    status = model_configure_secure_access_control(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    if (commissioning_mode)
    {
        status = UA_ServerConfig_addSecurityPolicyNone(config, &local_certificate);
        if (status != UA_STATUSCODE_GOOD)
        {
            return status;
        }
    }

    status = UA_ServerConfig_addAllEndpoints(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

#if RP2_BENCHMARK_PROFILE_ENABLED && !RP2_BENCHMARK_SECURITY_NONE
    /* The secure benchmark axis is exact even on a freshly provisioned board:
     * retain the existing certificate-verification state, but expose only the
     * declared Basic256Sha256/SignAndEncrypt endpoint. */
    status = model_keep_only_signandencrypt_endpoints(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }
#else
    if (commissioning_mode)
    {
        status = model_keep_only_none_and_signandencrypt_endpoints(config);
        if (status != UA_STATUSCODE_GOOD)
        {
            return status;
        }

        status = model_limit_insecure_endpoints_to_anonymous(config);
        if (status != UA_STATUSCODE_GOOD)
        {
            return status;
        }
    }
    else
    {
        status = model_keep_only_signandencrypt_endpoints(config);
        if (status != UA_STATUSCODE_GOOD)
        {
            return status;
        }
    }
#endif

    printf("[OPC UA]\tSecurity mode: %s\n",
           commissioning_mode ? "Commissioning" : "Strict");
    fflush(stdout);
    return UA_STATUSCODE_GOOD;
#endif
}
#endif

/* ApplicationUri follow-up U2: after the identity for this server lifetime is
 * settled, let the security service report a certificate whose URI SAN does
 * not carry the server's ApplicationUri.  Reporting never stops the start, so
 * a mismatched identity can still be rotated remotely. */
static void model_report_identity_application_uri(const UA_ServerConfig *config)
{
    char application_uri[CONFIG_SERVICE_URI_MAX_LEN];
    const UA_String *configured = &config->applicationDescription.applicationUri;

    if (configured->data == NULL || configured->length == 0u || configured->length >= sizeof(application_uri))
    {
        return;
    }

    memcpy(application_uri, configured->data, configured->length);
    application_uri[configured->length] = '\0';
    security_service_report_identity_uri(application_uri);
}

void model_bind_open62541_allocators(void)
{
#ifdef UA_ENABLE_MALLOC_SINGLETON
    UA_mallocSingleton = ua_port_malloc;
    UA_callocSingleton = ua_port_calloc;
    UA_reallocSingleton = ua_port_realloc;
    UA_freeSingleton = ua_port_free;
    ua_port_alloc_log_stats("open62541 allocator bound");
#endif
}

/* Implementation note: this is the FreeRTOS `OpcUaTask` entry function
 * (installed via xTaskCreate in app/basic_profile/main.c, not in this file).
 * Every fatal step below follows the same fail-fast pattern: log the
 * open62541 UA_StatusCode, release whatever has been allocated so far
 * (UA_ServerConfig_clear(config) before UA_Server_newWithConfig succeeds,
 * model_context_delete_server(server) after), then vTaskDelete(NULL). Optional
 * scratch buffers and PubSub failures degrade independently. This
 * applies identically whether construction is cold boot's or a v0.5.0 T6
 * restart's rebuild -- see the `for (;;)` loop below: it is the same code
 * either way, so a rebuild failure is handled the same way a cold-boot
 * failure always has been (logged, task exits) rather than left undefined --
 * with one deliberate exception: `model_build_address_space()` failing gets
 * one rollback-and-retry against LAST_KNOWN_GOOD
 * (`address_space_rollback_attempted`, below) before falling through to the
 * same fail-fast `vTaskDelete(NULL)`, since that specific failure means "the
 * configuration just committed cannot be brought up" and a known-good
 * configuration may still exist to fall back to -- not a construction- or
 * memory-infrastructure fault, where no such fallback would make sense. */
void model_core_task(void *argument)
{
    UA_Server *server = NULL;
    UA_ServerConfig *config = NULL;
    UA_StatusCode status = UA_STATUSCODE_GOOD;
    network_manager_status_t network_status = {0};
    bool discovery_url_update_pending = false;
    opcua_resource_service_init();
#if FIRMWARE_OTA_MEASUREMENT
    bool server_created_reported = false;
    bool address_space_reported = false;
    bool server_startup_reported = false;
    bool opcua_stack_reported = false;
    bool first_iteration_completed = false;
    bool ipv4_ready_reported = false;
#endif
    /* v0.5.0 T6: true from the second and every later pass through the
     * `for (;;)` loop below, i.e. every controlled-restart rebuild; false
     * only for the initial cold-boot pass. */
    bool is_restart = false;
    /* Guards the one-shot address-space-build rollback below: true only for
     * the single retry pass immediately after a LAST_KNOWN_GOOD rollback, so
     * a LAST_KNOWN_GOOD that itself fails to build cannot loop forever. Reset
     * to false the moment a build succeeds, so a later, unrelated failure
     * still gets its own retry. */
    bool address_space_rollback_attempted = false;
    TickType_t last_psram_stats_tick = 0;
    TickType_t last_diag_snapshot_tick = 0;
    model_event_runtime_state_t event_runtime_state = {0};
    (void)argument;

    OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_OPCUA_TASK,
                          OTA_MEASUREMENT_STATE_OK);

    if (!g_model_initialized)
    {
        printf("[OPC UA]\tModel is not initialized\n");
        fflush(stdout);
        vTaskDelete(NULL);
    }

    log_opcua_heap("Task started");
#if RP2_BENCHMARK_PROFILE_ENABLED
    /* Preserve the established lease-inclusive synthetic benchmark timing.
     * Production and measurement builds intentionally proceed without DHCP. */
    while (!network_manager_is_ready())
    {
        (void)supervision_report(SUPERVISION_OPCUA, true);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    /* End benchmark-only lease waiting with one bounded build interval. */
    (void)supervision_begin_opcua_restart();
#endif
    network_manager_get_status(&network_status);
    if (!network_status.initialized)
    {
        printf("[OPC UA]\tNetwork manager is not initialized\n");
        fflush(stdout);
        vTaskDelete(NULL);
    }
    if (!network_status.has_ipv4)
    {
        OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_WAITING_IPV4,
                              OTA_MEASUREMENT_STATE_UNAVAILABLE);
    }
    else
    {
        printf("[OPC UA]\tIPv4 is ready, continuing startup\n");
        fflush(stdout);
        OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_IPV4_READY,
                              OTA_MEASUREMENT_STATE_OK);
#if FIRMWARE_OTA_MEASUREMENT
        ipv4_ready_reported = true;
#endif
    }
    model_bind_open62541_allocators();
    model_sample_resource_diagnostics(NULL);
    last_diag_snapshot_tick = xTaskGetTickCount();

    /* v0.5.0 T6: everything from here through the run loop below is one
     * "server lifetime". Cold boot runs it once; a controlled restart
     * (g_pending_actions.restart_pending, armed by
     * model_config_service_restart_callback) loops back and runs the exact
     * same construction code again against the newly-committed
     * configuration, rather than a second, parallel implementation of it. */
    for (;;)
    {
    UA_ServerConfig server_config;
    memset(&server_config, 0, sizeof(server_config));
    discovery_url_update_pending = false;
    config = &server_config;
    config->logging = &g_model_ua_logger;

    if (is_restart)
    {
        /* Rebuild g_model_config from the configuration that was just
         * committed -- app_init_task()'s one-time opcua_model_init() call
         * only ever reflected whatever was running at cold boot, so
         * hostname/port/PubSub adapter settings must be re-derived here or
         * a restart triggered by one of those fields changing would rebuild
         * the server with stale values. Reusing model_core_init() (rather
         * than poking g_model_config directly) also resets PubSub runtime
         * state and pending-actions, matching a real cold boot exactly. */
        const device_profile_config_t *restarted_profile = config_service_get();

        if (restarted_profile != NULL)
        {
            opcua_model_config_t restarted_config = {0};
            /* model_core_init() unconditionally zeroes every field of
             * g_pending_actions, including reboot_pending/reboot_due_tick --
             * correct for a cold boot, but this call is re-entrant during a
             * controlled restart (v0.5.0 T6) and a hard reboot can
             * legitimately be scheduled (model_schedule_reboot()) around the
             * same time a restart is armed (see the due-tick re-check below
             * this loop). Save and restore across the call so a real
             * scheduled reboot survives a restart's rebuild instead of being
             * silently cancelled. */
            const bool saved_reboot_pending = g_pending_actions.reboot_pending;
            const TickType_t saved_reboot_due_tick = g_pending_actions.reboot_due_tick;

            restarted_config.application_name = restarted_profile->device_name;
            restarted_config.hostname = restarted_profile->opcua_hostname;
            restarted_config.mqtt_broker_url = restarted_profile->mqtt_broker_url;
            restarted_config.mqtt_topic_root = restarted_profile->mqtt_topic_root;
            restarted_config.port = restarted_profile->opcua_port;
            restarted_config.enable_alarm_methods = restarted_profile->enable_alarm_ack_method;
            restarted_config.enable_heap_diagnostics = restarted_profile->enable_heap_diagnostics;
            restarted_config.enable_task_diagnostics = restarted_profile->enable_task_diagnostics;
            restarted_config.enable_mqtt_pubsub = restarted_profile->enable_mqtt_pubsub;
            restarted_config.mqtt_pubsub_use_json = restarted_profile->mqtt_pubsub_use_json;
            (void)model_core_init(&restarted_config);

            g_pending_actions.reboot_pending = saved_reboot_pending;
            g_pending_actions.reboot_due_tick = saved_reboot_due_tick;
        }
    }

    status = UA_ServerConfig_setMinimalCustomBuffer(config,
                                                    g_model_config.port,
                                                    0,
                                                    OPCUA_SEND_BUFFER_SIZE,
                                                    OPCUA_RECV_BUFFER_SIZE);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tUA_ServerConfig_setMinimalCustomBuffer failed: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        vTaskDelete(NULL);
    }

    /* A configuration export can own almost 12 KiB until its CallResponse is
     * encoded. Bound the full CallRequest, not only each individual method,
     * so batched calls cannot multiply transient PSRAM without limit. */
    config->maxNodesPerMethodCall = OPCUA_MAX_METHODS_PER_CALL;

    log_opcua_heap("Network layer configured");

    status = model_configure_application_uri(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tFailed to configure ApplicationUri: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        UA_ServerConfig_clear(config);
        vTaskDelete(NULL);
    }

    /* PSRAM profile: keep connection counts bounded, but allow a realistic
       number of monitored items now that open62541 long-lived allocations live
       outside the internal SRAM heap.
       maxSecureChannels below must stay within the real TCP-connection
       budget lwIP was actually given -- see port/lwip/lwipopts.h's
       MEMP_NUM_TCP_PCB comment (MEM-01) before raising this value. */
    config->maxSecureChannels = 4;
    config->maxSessions = 4;
    config->maxSubscriptions = 4;
    config->maxSubscriptionsPerSession = 4;
    config->maxMonitoredItems = 128;
    config->maxMonitoredItemsPerSubscription = 64;
    config->maxMonitoredItemsPerCall = 32;
    config->maxNotificationsPerPublish = 32;
    config->enableRetransmissionQueue = false;
    config->queueSizeLimits.min = 1;
    config->queueSizeLimits.max = 8;
    config->maxPublishReqPerSession = 4;
    config->monitoredItemRegisterCallback = model_monitored_item_register_callback;
    config->secureChannelNotificationCallback = model_server_notification_callback;
    config->sessionNotificationCallback = model_server_notification_callback;
    config->subscriptionNotificationCallback = model_server_notification_callback;
#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
    config->maxEventsPerNode = 8;
#endif
#ifdef UA_ENABLE_PUBSUB
    config->pubsubEnabled = model_pubsub_requested();
    config->pubSubConfig.enableDeltaFrames = false;
    if (config->pubsubEnabled)
    {
        config->pubSubConfig.stateChangeCallback = model_pubsub_state_change_callback;
        status = model_pubsub_register_mqtt_manager(config);
        if (status != UA_STATUSCODE_GOOD)
        {
            printf("[OPC UA]\tFailed to register MQTT connection manager: 0x%x (%s)\n",
                   status,
                   UA_StatusCode_name(status));
            fflush(stdout);
            config->pubsubEnabled = false;
            g_model_pubsub.failed = true;
        }
    }
#endif

    network_manager_get_status(&network_status);
    discovery_url_update_pending = !network_status.has_ipv4;
    if (!network_status.has_ipv4)
    {
        printf("[OPC UA]\tNo IPv4 address at server creation; using wildcard endpoint\n");
        fflush(stdout);
    }
#if FIRMWARE_OTA_MEASUREMENT
    else if (!ipv4_ready_reported)
    {
        OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_IPV4_READY,
                              OTA_MEASUREMENT_STATE_OK);
        ipv4_ready_reported = true;
    }
#endif

    if (network_status.has_ipv4 && network_status.ipv4_address[0] != '\0' &&
        g_model_config.hostname != NULL && g_model_config.hostname[0] != '\0')
    {
        const char *hostname_text = network_status.ipv4_address;

        status = model_configure_server_url(config, hostname_text, g_model_config.port);
        if (status != UA_STATUSCODE_GOOD)
        {
            printf("[OPC UA]\tFailed to configure endpoint URL: 0x%x (%s)\n",
                   status,
                   UA_StatusCode_name(status));
            fflush(stdout);
            UA_ServerConfig_clear(config);
            vTaskDelete(NULL);
        }

        printf("[OPC UA]\tUsing endpoint host %s\n", hostname_text);
        fflush(stdout);
        discovery_url_update_pending = false;
    }

#ifdef UA_ENABLE_ENCRYPTION_MBEDTLS
    status = model_configure_secure_server(config);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tSecure server configuration failed: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        UA_ServerConfig_clear(config);
        /* v0.6.1 one-shot identity recovery: a pending rotated identity that
         * cannot configure the secure server is replaced by its confirmed
         * fallback and this server lifetime is rebuilt once. The restored
         * record is confirmed, so a second failure ends here as before.
         * is_restart is deliberately left unchanged: on a cold boot the
         * boot-only steps after this point (maintenance_service_init) have
         * not run yet and must still run on the rebuilt pass. */
        if (security_service_revert_unconfirmed_identity())
        {
            continue;
        }
        vTaskDelete(NULL);
    }
    log_opcua_heap("Secure policies and access control configured");
    model_report_identity_application_uri(config);
#else
    if (config->accessControl.clear != NULL)
    {
        config->accessControl.clear(&config->accessControl);
        memset(&config->accessControl, 0, sizeof(config->accessControl));
    }

    status = UA_AccessControl_default(config,
                                      true,
                                      NULL,
                                      &UA_SECURITY_POLICY_NONE_URI,
                                      0,
                                      NULL);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tUA_AccessControl_default failed: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        UA_ServerConfig_clear(config);
        vTaskDelete(NULL);
    }

    log_opcua_heap("Access control configured");
#endif

#ifdef UA_ENABLE_HISTORIZING
    if (config->historyDatabase.clear != NULL)
    {
        config->historyDatabase.clear(&config->historyDatabase);
    }
    memset(&config->historyDatabase, 0, sizeof(config->historyDatabase));
    config->historyDatabase.context = &g_history_backend_context;
    config->historyDatabase.clear = model_history_database_clear;
    config->historyDatabase.readRaw = model_history_read_raw;
    config->accessHistoryDataCapability = true;
    /* Advertise the actual enforced per-call cap (see model_history.c),
     * not the larger per-channel retention capacity: a client that reads
     * this capability and sets numValuesPerNode accordingly should never be
     * surprised by a continuation point on the first call. */
    config->maxReturnDataValues = HISTORY_SERVICE_MAX_RETURN_COUNT;
    log_opcua_heap("Historizing configured");
#endif

    printf("[OPC UA]\tCreating server with configured namespace\n");
    fflush(stdout);
    server = UA_Server_newWithConfig(config);
    if (server == NULL)
    {
#if FIRMWARE_OTA_MEASUREMENT
        if (!server_created_reported)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_SERVER_CREATED,
                                  OTA_MEASUREMENT_STATE_FAILED);
            server_created_reported = true;
        }
#endif
        printf("[OPC UA]\tUA_Server_newWithConfig returned NULL\n");
        fflush(stdout);
        vTaskDelete(NULL);
    }
    else
    {
#if FIRMWARE_OTA_MEASUREMENT
        if (!server_created_reported)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_SERVER_CREATED,
                                  OTA_MEASUREMENT_STATE_OK);
            server_created_reported = true;
        }
#endif
    }

    log_opcua_heap("UA_Server_newWithConfig completed");
    ua_port_alloc_log_stats("UA_Server_newWithConfig completed");
    config = UA_Server_getConfig(server);
    model_context_set_server_handles(server, config);
    {
        const opcua_resource_service_server_config_t resource_config = {
            .capacities = {
                [OPCUA_RESOURCE_SERVICE_SESSIONS] = config->maxSessions,
                [OPCUA_RESOURCE_SERVICE_SECURE_CHANNELS] = config->maxSecureChannels,
                [OPCUA_RESOURCE_SERVICE_SUBSCRIPTIONS] = config->maxSubscriptions,
                [OPCUA_RESOURCE_SERVICE_MONITORED_ITEMS] = config->maxMonitoredItems,
                [OPCUA_RESOURCE_SERVICE_PUBLISH_REQUESTS] =
                    config->maxSessions * config->maxPublishReqPerSession,
                [OPCUA_RESOURCE_SERVICE_EVENT_QUEUE] = 0u,
            },
            .supported_gauges_mask =
                OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_SESSIONS) |
                OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_SECURE_CHANNELS) |
                OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_SUBSCRIPTIONS) |
                OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_MONITORED_ITEMS) |
                OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_PUBLISH_REQUESTS)
#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
                | OPCUA_RESOURCE_SERVICE_GAUGE_BIT(OPCUA_RESOURCE_SERVICE_EVENT_QUEUE)
#endif
                ,
            .rejected_requests_supported = true,
#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
            .event_queue_drops_supported = true,
#else
            .event_queue_drops_supported = false,
#endif
        };
        if (opcua_resource_service_begin_server(&resource_config) !=
            OPCUA_RESOURCE_SERVICE_STATUS_OK)
        {
            model_context_delete_server(server);
            vTaskDelete(NULL);
        }
        model_context_get()->opcua_event_drops_last_raw = 0u;
        model_context_get()->opcua_event_drops_last_wrap_count = 0u;
        model_context_get()->opcua_rejected_requests_last_raw = 0u;
        model_context_get()->opcua_rejected_requests_last_wrap_count = 0u;
        /* Replace the pre-server BadNoData cache before any address-space
         * publication. Otherwise fresh nodes could expose an uninitialized
         * Good zero capacity until the first one-second sample. */
        model_sample_resource_diagnostics(server);
    }

    /* Boot-only: maintenance_service owns its own independent Flash journal
     * with its own recovery scan (drivers/maintenance_journal_backend.c),
     * unrelated to the OPC UA namespace this loop rebuilds -- re-running its
     * boot-time recovery mid-uptime on every restart would be both wrong and
     * out of scope for a namespace-only rebuild. */
    if (!is_restart && !ota_boot_window_is_unconfirmed() &&
        maintenance_service_init() != MAINTENANCE_SERVICE_RESULT_OK)
    {
        printf("[OPC UA]\tMaintenance service initialization failed\n");
        fflush(stdout);
        model_context_delete_server(server);
        vTaskDelete(NULL);
    }

    status = model_build_address_space(server);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tFailed to build address space: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        model_context_delete_server(server);
        server = NULL;

        if (!address_space_rollback_attempted)
        {
            config_service_rollback_result_t rollback_result =
                config_service_rollback_running_to_last_known_good();

            address_space_rollback_attempted = true;

            if (rollback_result == CONFIG_SERVICE_ROLLBACK_OK)
            {
                printf("[OPC UA]\tRolled back to the last-known-good configuration; "
                       "retrying address-space build\n");
                fflush(stdout);
                is_restart = true;
                continue;
            }

            if (rollback_result == CONFIG_SERVICE_ROLLBACK_FLASH_CHANGED_INCOMPLETE)
            {
                /* Flash RUNNING now holds LAST_KNOWN_GOOD's bytes, but this
                 * task's own config/channel/driver state was left on the
                 * failed candidate -- a split this task cannot reconcile in
                 * place (see config_service_rollback_result_t). Force a
                 * reboot so a fresh boot re-derives every layer from the
                 * now-recovered Flash state instead of continuing to run
                 * split. */
                printf("[OPC UA]\tLast-known-good configuration restored on Flash "
                       "but this task's own state could not be reconciled to it; "
                       "forcing a reboot to recover\n");
                fflush(stdout);
                diag_service_reboot(10u);
                while (1)
                {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            }
        }

        printf("[OPC UA]\tNo usable last-known-good configuration to fall back "
               "to; giving up\n");
        fflush(stdout);
        vTaskDelete(NULL);
    }
    else
    {
#if FIRMWARE_OTA_MEASUREMENT
        if (!address_space_reported)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_ADDRESS_SPACE,
                                  OTA_MEASUREMENT_STATE_OK);
            address_space_reported = true;
        }
#endif
    }
    address_space_rollback_attempted = false;

    /* The first sample predates address-space construction. Publish it now
     * that dynamic task-object mutation is legal and exclusively owned by
     * this OpcUaTask. */
    model_refresh_resource_diagnostics(server);

    {
        const device_profile_config_t *running_config = config_service_get();

        if (running_config != NULL)
        {
            g_model_address_space_config_snapshot = *running_config;
            g_model_address_space_config_snapshot_valid = true;
        }
    }

    log_opcua_heap("Address space ready");
    ua_port_alloc_log_stats("Address space ready");

#ifdef UA_ENABLE_PUBSUB
    if (config->pubsubEnabled)
    {
        status = model_configure_pubsub_publishers(server, config);
        if (status != UA_STATUSCODE_GOOD)
        {
            printf("[OPC UA]\tFailed to configure PubSub publishers: 0x%x (%s)\n",
                   status,
                   UA_StatusCode_name(status));
            fflush(stdout);
            UA_Server_disableAllPubSubComponents(server);
            g_model_pubsub.failed = true;
        }
        else
            log_opcua_heap("PubSub configured");
    }
#endif

    printf("[OPC UA]\tStarting server on port %u\n", (unsigned)g_model_config.port);
    fflush(stdout);

    status = UA_Server_run_startup(server);
    if (status != UA_STATUSCODE_GOOD)
    {
#if FIRMWARE_OTA_MEASUREMENT
        if (!server_startup_reported)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_SERVER_STARTUP,
                                  OTA_MEASUREMENT_STATE_FAILED);
            server_startup_reported = true;
        }
#endif
        printf("[OPC UA]\tUA_Server_run_startup failed: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
        model_context_delete_server(server);
        server = NULL;
        /* v0.6.1 one-shot identity recovery, second site: a pending rotated
         * identity is only confirmed after a successful startup, so a failed
         * startup restores the confirmed fallback and rebuilds once. Unlike
         * the configure-failure site, boot-only steps (maintenance_service_init)
         * already ran on this pass, so the rebuild is a restart, as for the
         * address-space rollback above. The restored record is confirmed, so
         * a second failure ends here as before. */
        if (security_service_revert_unconfirmed_identity())
        {
            is_restart = true;
            continue;
        }
        vTaskDelete(NULL);
    }
    else
    {
#if FIRMWARE_OTA_MEASUREMENT
        if (!server_startup_reported)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_SERVER_STARTUP,
                                  OTA_MEASUREMENT_STATE_OK);
            server_startup_reported = true;
        }
        if (!opcua_stack_reported)
        {
            OTA_MEASUREMENT_STACK_EVENT(OTA_MEASUREMENT_PHASE_OPCUA_STACK,
                                        (uint64_t)uxTaskGetStackHighWaterMark(NULL) *
                                            sizeof(StackType_t));
            opcua_stack_reported = true;
        }
#endif
    }

    benchmark_timing_note_opcua_ready();

    model_finalize_identity_generation_after_startup();

    log_opcua_heap("Server startup complete");
    ua_port_alloc_log_stats("Server startup complete");
    ua_port_alloc_log_stats("Runtime allocation mode");
    last_psram_stats_tick = xTaskGetTickCount();

#ifdef UA_ENABLE_PUBSUB
    mqtt_recovery_t mqtt = {0};
    model_poll_mqtt(server, &mqtt, xTaskGetTickCount(), network_status.has_ipv4);
#endif

#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
    security_service_set_audit_callback(model_security_audit_callback, NULL);
    model_event_runtime_state_init(&event_runtime_state);
    {
        char startup_message[128];
        const device_profile_config_t *device_config = config_service_get();

        /* v0.5.0 T6: intentionally the same message/event on a restart's
         * rebuild as on cold boot (not a distinct string) -- this keeps
         * opcua_model's reviewed public-inventory string-literal set
         * (static/tools/verify_opcua_public_contract.py) byte-for-byte
         * unchanged; the printf lines a few lines below (already
         * unconditional, already inside this per-lifetime block) log
         * "Creating server..."/"Starting server..." on every pass, restart
         * included, which is enough operator-visible signal. */
        snprintf(startup_message,
                 sizeof(startup_message),
                 "Firmware startup complete (%s)",
                 device_config != NULL ? device_config->fw_revision : "unknown");
        model_emit_firmware_event(server, startup_message, 200u);
        firmware_update_service_status_t ota;
        firmware_update_service_get_status(&ota);
        if (ota.boot_state_valid && ota.boot_state.phase == OTA_BOOT_STATE_V2_PHASE_LAUNCH_CONSUMED)
        {
            model_emit_firmware_event(server, "OTA candidate launch attempt consumed", 300u);
        }
        else if (ota.boot_state_valid && ota.boot_state.failure_reason != OTA_BOOT_STATE_V2_REASON_NONE)
        {
            snprintf(startup_message, sizeof(startup_message), "OTA recovery reason %lu",
                     (unsigned long)ota.boot_state.failure_reason);
            model_emit_firmware_event(server, startup_message, 700u);
        }
    }
#endif

    while (1)
    {
        /* Close permissive endpoint/PKI state before another iterate call.
         * Service owns the monotonic deadline; rebuilding keeps it intact. */
        if (security_service_expire_commissioning_window())
        {
            g_pending_actions.restart_pending = true;
        }

        if (g_pending_actions.reboot_pending &&
            xTaskGetTickCount() >= g_pending_actions.reboot_due_tick)
        {
            break;
        }

        if (g_pending_actions.restart_pending)
        {
            break;
        }

        if (g_pending_actions.identify_blink_active &&
            xTaskGetTickCount() >= g_pending_actions.identify_next_tick)
        {
            g_pending_actions.identify_led_on = !g_pending_actions.identify_led_on;
            led_driver_set(g_pending_actions.identify_led_on);

            if (g_pending_actions.identify_toggles_remaining > 0u)
            {
                g_pending_actions.identify_toggles_remaining--;
            }

            if (g_pending_actions.identify_toggles_remaining == 0u)
            {
                g_pending_actions.identify_blink_active = false;
                g_pending_actions.identify_led_on = false;
                led_driver_set(false);
            }
            else
            {
                g_pending_actions.identify_next_tick = xTaskGetTickCount() + pdMS_TO_TICKS(200u);
            }
        }

        model_process_runtime_events(server, &event_runtime_state);

        const TickType_t diag_now = xTaskGetTickCount();
        if ((TickType_t)(diag_now - last_diag_snapshot_tick) >=
            pdMS_TO_TICKS(DIAG_SERVICE_SNAPSHOT_PERIOD_MS))
        {
            model_sample_resource_diagnostics(server);
            model_refresh_resource_diagnostics(server);
            network_manager_status_t late_network_status = {0};
            network_manager_get_status(&late_network_status);
#ifdef UA_ENABLE_PUBSUB
            model_poll_mqtt(server, &mqtt, diag_now, late_network_status.has_ipv4);
#endif
            if (!late_network_status.has_ipv4 ||
                strcmp(network_status.ipv4_address, late_network_status.ipv4_address) != 0)
                discovery_url_update_pending = true;
            if (discovery_url_update_pending)
            {
                if (late_network_status.initialized && late_network_status.has_ipv4 &&
                    late_network_status.ipv4_address[0] != '\0')
                {
#if FIRMWARE_OTA_MEASUREMENT
                    if (!ipv4_ready_reported)
                    {
                        OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_IPV4_READY,
                                              OTA_MEASUREMENT_STATE_OK);
                        ipv4_ready_reported = true;
                    }
#endif
                    if (model_publish_discovery_url(config,
                                                    &late_network_status,
                                                    g_model_config.port) == UA_STATUSCODE_GOOD)
                    {
                        network_status = late_network_status;
                        discovery_url_update_pending = false;
                    }
                }
            }
            last_diag_snapshot_tick = diag_now;
        }

        if ((TickType_t)(diag_now - last_psram_stats_tick) >= pdMS_TO_TICKS(30000u))
        {
            log_opcua_heap("Periodic runtime");
            ua_port_alloc_log_stats("Periodic runtime");
            last_psram_stats_tick = diag_now;
            (void)model_prepare_optional_buffers();
        }

        /* Fail closed if a committed RUNNING configuration has diverged from
         * the snapshot that built this server. The normal commit callback arms
         * restart_pending while nested in UA_Server_run_iterate(); this check
         * also covers a missed or late callback and runs before another client
         * request can be served against the stale namespace. Staged-only data
         * is deliberately ignored: it has not become the running model. */
        {
            const bool fail_closed = model_address_space_snapshot_requires_server_restart();
            if (fail_closed)
            {
                g_pending_actions.restart_pending = true;
                break;
            }
        }

        UA_UInt16 wait_ms = UA_Server_run_iterate(server, false);
        bool degraded = !g_model_maintenance_export_payload;
#ifdef UA_ENABLE_HISTORIZING
        degraded |= !g_model_history_read_sample_buffer;
#endif
#ifdef UA_ENABLE_PUBSUB
        degraded |= model_pubsub_requested() && (!g_model_pubsub.active || g_model_pubsub.failed);
#endif
        (void)supervision_report(SUPERVISION_OPCUA, degraded);
        ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA, OTA_BOOT_HEALTH_READY, 0u);
#if FIRMWARE_OTA_MEASUREMENT
        if (!first_iteration_completed)
        {
            OTA_MEASUREMENT_EVENT(OTA_MEASUREMENT_PHASE_SERVER_ITERATE,
                                  OTA_MEASUREMENT_STATE_OK);
            first_iteration_completed = true;
        }
#endif
        if (wait_ms == 0u)
        {
            wait_ms = 10u;
        }
        else if (wait_ms > 100u)
        {
            wait_ms = 100u;
        }

        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }

    if (g_pending_actions.reboot_pending &&
        xTaskGetTickCount() >= g_pending_actions.reboot_due_tick)
    {
        /* Re-check the due-tick here, not just `reboot_pending` -- the loop
         * above can also break on `restart_pending` (v0.5.0 T6) while a
         * reboot is scheduled but not yet due (e.g. model_factory_reset()
         * arms both: config_service_apply()'s restart callback fires
         * synchronously, then model_schedule_reboot() gives the stack a
         * short grace period to flush the method's own response before the
         * MCU resets). Without this check, that early, unrelated break would
         * be misread as "the reboot is due" and fire the hard reset
         * immediately, cutting the grace period short and dropping the
         * response. Falling through instead lets the controlled-restart path
         * below run first; reboot_pending/reboot_due_tick are preserved
         * across it (see the is_restart branch above) and this check fires
         * for real on a later pass once the tick is actually reached. */

        /* Hard MCU reset: the whole address space, PSRAM scratch, and this
         * task itself disappear with it, so there is nothing to gracefully
         * shut down first -- unlike the controlled-restart path below, which
         * keeps the firmware running and must tear the server down cleanly
         * before rebuilding. */
        printf("[OPC UA]\tExecuting scheduled reboot\n");
        fflush(stdout);
        diag_service_reboot(10u);
        while (1)
        {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    /* Reached for a controlled restart (v0.5.0 T6) -- existing
     * sessions/subscriptions are lost here and clients must reconnect; once
     * the loop below rebuilds, a reconnecting client sees the
     * newly-committed configuration's address space. Not reached for a
     * normal exit today (the only two break conditions above are
     * reboot_pending, handled above, and restart_pending, handled below). */
    {
        /* See model_shutdown_deadline_timer_cb()'s doc comment: a hard
         * fallback for UA_Server_run_shutdown()'s open62541-internal
         * reconnect livelock. */
        (void)supervision_begin_opcua_restart();
        TimerHandle_t shutdown_deadline = model_get_shutdown_deadline_timer();
        if (shutdown_deadline != NULL)
        {
            xTimerStart(shutdown_deadline, 0);
        }

        status = UA_Server_run_shutdown(server);

        if (shutdown_deadline != NULL)
        {
            xTimerStop(shutdown_deadline, 0);
        }
    }
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[OPC UA]\tUA_Server_run_shutdown failed: 0x%x (%s)\n",
               status,
               UA_StatusCode_name(status));
        fflush(stdout);
    }

    /* Capture final owner counters before teardown resets the server object;
     * boot-lifetime drop totals must survive a controlled rebuild. */
    model_sample_resource_diagnostics(server);
    model_context_delete_server(server);
    server = NULL;

#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
    security_service_set_audit_callback(NULL, NULL);
#endif

    if (g_pending_actions.restart_pending)
    {
        /* v0.5.0 T6: no new printf string here -- see the startup-message
         * comment above the run loop for why: this keeps opcua_model's
         * reviewed public-inventory string-literal set byte-for-byte
         * unchanged. The "Creating server..."/"Starting server..." lines
         * below, already unconditional and already inside this per-lifetime
         * block, print again on this pass and are the operator-visible
         * signal that a rebuild happened. */
        g_pending_actions.restart_pending = false;
        is_restart = true;
        continue;
    }

    break;
    }

    if (g_model_maintenance_export_payload != NULL)
    {
        psram_free(g_model_maintenance_export_payload);
        g_model_maintenance_export_payload = NULL;
    }

    if (g_model_resource_snapshot_cache != NULL)
    {
        if (g_model_resource_snapshot_cache_in_psram)
        {
            psram_free(g_model_resource_snapshot_cache);
        }
        else
        {
            vPortFree(g_model_resource_snapshot_cache);
        }
        g_model_resource_snapshot_cache = NULL;
        g_model_resource_snapshot_cache_in_psram = false;
        g_model_resource_snapshot_cache_available = false;
    }

#ifdef UA_ENABLE_HISTORIZING
    if (g_model_history_read_sample_buffer != NULL)
    {
        psram_free(g_model_history_read_sample_buffer);
        g_model_history_read_sample_buffer = NULL;
    }
#endif

    vTaskDelete(NULL);
}
