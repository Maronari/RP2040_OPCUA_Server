/*
 * Host harness for services/src/config_package_service.c.
 *
 * Linked for real: config_package_service, config_package_format,
 * config_validate_service, config_export_service, config_import_service,
 * config_compat, ota_state (CRC32) and ota_verifier with the private mbedTLS
 * namespace. Stubbed: running/persisted configuration, the security-store
 * floor, the signing policy, the commissioning window and the verifier arena.
 *
 * Usage:
 *   harness export OUT.json
 *   harness run PUBLIC.bin KEY_ID PACKAGE SCHEMA FLOOR COMMISSIONING BUSY APPLY FAIL_FLOOR FAIL_CONFIG
 * Prints: validate=<RESULT> seq=<n> commit=<n|-> floor=<n> saved=<0|1> uri=<running uri>
 */
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "ota/ota_verifier.h"
#include "ota_verifier_platform.h"
#include "services/config_export_service.h"
#include "services/config_import_service.h"
#include "services/config_package_service.h"
#include "services/config_signing_policy.h"
#include "services/config_store_service.h"
#include "services/driver_catalog.h"
#include "ota/ota_state.h"

#define RUNNING_URI "urn:rp2:test-device-17"

static device_profile_config_t g_running;
static bool g_policy_present;
static config_signing_policy_t g_policy;
static uint32_t g_floor;
static bool g_commissioning;
static bool g_arena_busy;
static bool g_fail_floor;
static bool g_fail_config;
static bool g_saved;
static int g_order; /* 1 = floor advanced before save, -1 = save first */
static uint8_t g_arena[65536] __attribute__((aligned(16)));

/* ---- configuration service stubs ---- */
const device_profile_config_t *config_service_get(void) { return &g_running; }
const device_profile_config_t *config_service_get_staged(void) { return &g_running; }
uint32_t config_service_get_running_revision(void) { return 1u; }
uint32_t config_service_get_staged_revision(void) { return 1u; }
bool config_store_get_active_info(config_store_record_info_t *out_info) { (void)out_info; return false; }
bool config_service_location_path_is_valid(const char *value) { return value != NULL && value[0] == '\0'; }
bool config_service_replace_and_save(const device_profile_config_t *config, bool apply_running)
{
    if (config == NULL || !apply_running || g_fail_config)
    {
        return false;
    }
    if (g_order == 0)
    {
        g_order = -1;
    }
    g_running = *config;
    g_saved = true;
    return true;
}
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_profile.h"
#include "services/telemetry_driver.h"
static computed_table_t test_table;
const telemetry_driver_vtbl_t computed_driver = {0};
static unsigned remaining, outstanding;
void *psram_calloc(size_t count, size_t size)
{
    if (remaining && !--remaining)
        return NULL;
    void *p = calloc(count, size);
    if (p) ++outstanding;
    return p;
}
void psram_free(void *memory)
{
    assert(memory && outstanding);
    --outstanding;
    free(memory);
}
const computed_table_t *config_service_definitions(const device_profile_config_t *p)
{
    return computed_profile_uses(p, COMPUTED_DRIVER_ID) ? &test_table : NULL;
}
uint32_t config_service_computed_identity(const device_profile_config_t *profile, unsigned slot,
                                         const computed_record_t *record, const uint32_t inputs[2])
{
    (void)profile; (void)record; (void)inputs;
    return slot + 1;
}
bool config_service_apply_computed(const device_profile_config_t *p, const computed_table_t *table,
                                    uint32_t sequence, bool (*advance)(uint32_t))
{
    uint8_t bytes[COMPUTED_WIRE_BYTES];
    device_profile_config_t decoded;
    computed_table_t records;
    assert(computed_profile_encode(p, table, bytes, sizeof(bytes)));
    assert(computed_profile_decode(bytes, sizeof(bytes), &decoded, &records));
    assert(!memcmp(p, &decoded, sizeof(decoded)) && !memcmp(table, &records, sizeof(records)));
#if !FIRMWARE_ENABLE_MODBUS_RTU
    bytes[5616] = 1;
    assert(!computed_profile_decode(bytes, sizeof(bytes), &decoded, &records));
    bytes[5616] = 0;
#endif
#if !FIRMWARE_ENABLE_MODBUS_TCP
    bytes[5767] = 1;
    assert(!computed_profile_decode(bytes, sizeof(bytes), &decoded, &records));
#endif
    if (!advance(sequence) || !config_service_replace_and_save(p, true))
        return false;
    test_table = *table;
    return true;
}
#endif
void *pvPortMalloc(size_t size) { return malloc(size); }
void vPortFree(void *pointer) { free(pointer); }

#include "drivers/native_channel_driver.h"
bool native_internal_temperature_source_is_valid(uint8_t index, uint8_t flags) { return !index && !flags; }
telemetry_driver_result_t native_internal_temperature_start(telemetry_channel_t *c) { (void)c; abort(); }
telemetry_driver_result_t native_internal_temperature_stop(telemetry_channel_t *c) { (void)c; abort(); }
telemetry_driver_result_t native_internal_temperature_read(telemetry_channel_t *c, uint32_t now)
{
    (void)c; (void)now; abort();
}

/* Real RTU catalog, no physical bus during package validation. */
#include "drivers/modbus_rtu_channel_driver.h"
bool modbus_rtu_port_open(uart_bus_t *bus, uint32_t baud, uint8_t parity, uint8_t stops)
{
    (void)bus; (void)baud; (void)parity; (void)stops;
    abort();
}
void modbus_rtu_port_close(uart_bus_t *bus) { (void)bus; abort(); }

/* ---- security service stubs ---- */
bool security_service_is_commissioning_mode(void) { return g_commissioning; }
bool security_service_get_config_sequence_floor(uint32_t *out_floor)
{
    if (out_floor == NULL) return false;
    *out_floor = g_floor;
    return true;
}
bool security_service_advance_config_sequence_floor(uint32_t sequence)
{
    if (g_fail_floor || sequence <= g_floor) return false;
    g_floor = sequence;
    if (g_order == 0 && !g_saved) g_order = 1;
    return true;
}

/* ---- policy and verifier arena ---- */
bool config_signing_policy_get(config_signing_policy_t *out_policy)
{
    memset(out_policy, 0, sizeof(*out_policy));
    if (!g_policy_present) return false;
    *out_policy = g_policy;
    return true;
}
ota_verifier_platform_result_t ota_verifier_platform_acquire(uint8_t **out_arena, size_t *out_bytes)
{
    *out_arena = NULL;
    *out_bytes = 0u;
    if (g_arena_busy) return OTA_VERIFIER_PLATFORM_BUSY;
    *out_arena = g_arena;
    *out_bytes = sizeof(g_arena);
    return OTA_VERIFIER_PLATFORM_READY;
}
void ota_verifier_platform_release(uint8_t *arena, size_t bytes) { memset(arena, 0, bytes); }

static void running_defaults(void)
{
    memset(&g_running, 0, sizeof(g_running));
    g_running.opcua_port = 4840u;
    g_running.network_mode = NETWORK_MODE_DHCP;
    strcpy(g_running.product_instance_uri, RUNNING_URI);
    strcpy(g_running.device_name, "rp2-test");
    strcpy(g_running.mqtt_broker_url, "opc.mqtt://127.0.0.1:1883");
}

static uint8_t *read_file(const char *path, size_t *out_size)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data;
    long size;
    if (file == NULL) return NULL;
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    data = malloc((size_t)size + 1u);
    if (data == NULL || fread(data, 1u, (size_t)size, file) != (size_t)size) { fclose(file); free(data); return NULL; }
    fclose(file);
    *out_size = (size_t)size;
    return data;
}

/* Exercise the actual Apply callback with the UA boundary stubbed. */
typedef unsigned UA_StatusCode;
typedef bool UA_Boolean;
typedef bool UA_Variant;
typedef struct UA_Server UA_Server;
typedef struct UA_NodeId UA_NodeId;
#define UA_STATUSCODE_GOOD 0u
#define UA_TRUE true
static struct { bool restart_pending; } g_pending_actions;
static bool g_fail_refresh;
static bool g_audit_success;
static UA_StatusCode model_require_method_role(void *context, const UA_NodeId *method,
                                               size_t count, UA_Variant *output)
{
    (void)context;
    (void)method;
    return count == 1u && output != NULL ? UA_STATUSCODE_GOOD : 1u;
}

static UA_StatusCode model_refresh_amb_locations(UA_Server *server, const device_profile_config_t *config)
{
    (void)server;
    if (!g_saved || config != &g_running) abort();
    return g_fail_refresh ? 1u : UA_STATUSCODE_GOOD;
}

static void model_audit_session_event(void *session, const char *event, const char *subject,
                                      bool success, const char *details)
{
    (void)session;
    (void)event;
    (void)subject;
    if (details == NULL) abort();
    g_audit_success = success;
}

static void model_set_boolean_method_output(size_t count, UA_Variant *output, bool value)
{
    if (count != 1u) abort();
    *output = value;
}

#include "apply_adapter.inc"

int main(int argc, char **argv)
{
    static char json[32768];
    size_t key_size = 0u;
    size_t package_size = 0u;
    uint8_t *key;
    uint8_t *package;
    config_validate_service_report_t report;
    device_profile_config_t candidate;
    config_validate_service_result_t validate_result;
    uint32_t sequence = 99u;
    uint32_t crc;

    running_defaults();
    if (argc == 3 && strcmp(argv[1], "export") == 0)
    {
        FILE *out;
        if (!config_export_service_write_running_json(json, sizeof(json))) return 4;
        out = fopen(argv[2], "wb");
        if (out == NULL) return 5;
        fputs(json, out);
        fclose(out);
        /* D6: a broker URL with credentials must never be exported. */
        strcpy(g_running.mqtt_broker_url, "mqtt://user:secret@broker:1883");
        if (config_export_service_write_running_json(json, sizeof(json)) || json[0] != '\0') return 6;
        return 0;
    }
    if (argc != 12 || strcmp(argv[1], "run") != 0) return 2;

    key = read_file(argv[2], &key_size);
    package = read_file(argv[4], &package_size);
    if (key == NULL || package == NULL || key_size != 65u) return 3;
    g_policy_present = strtoul(argv[3], NULL, 0) != 0u;
    g_policy.key_count = 1u;
    g_policy.key_id[0] = (uint32_t)strtoul(argv[3], NULL, 0);
    memcpy(g_policy.public_key_sec1[0], key, 65u);
    strcpy(g_policy.hardware_profile_id, "waveshare_core2350b_16m8m");
    strcpy(g_policy.firmware_profile_id, "device_profile_basic");
    g_floor = (uint32_t)strtoul(argv[6], NULL, 0);
    g_commissioning = strtoul(argv[7], NULL, 0) != 0u;
    g_arena_busy = strtoul(argv[8], NULL, 0) != 0u;
    g_fail_floor = strtoul(argv[10], NULL, 0) != 0u;
    g_fail_config = strtoul(argv[11], NULL, 0) != 0u;

    config_import_service_init();
    crc = ota_crc32_compute(package, package_size);
    if (config_import_service_begin((uint32_t)package_size, crc, (uint32_t)strtoul(argv[5], NULL, 0)) !=
        CONFIG_IMPORT_RESULT_OK)
    {
        printf("begin-rejected\n");
        return 0;
    }
    for (size_t offset = 0u; offset < package_size; offset += CONFIG_IMPORT_SERVICE_MAX_CHUNK_BYTES)
    {
        size_t chunk = package_size - offset;
        if (chunk > CONFIG_IMPORT_SERVICE_MAX_CHUNK_BYTES) chunk = CONFIG_IMPORT_SERVICE_MAX_CHUNK_BYTES;
        if (config_import_service_write_chunk(package + offset, chunk) != CONFIG_IMPORT_RESULT_OK) return 7;
    }

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    const char *fault = getenv("TEST_PACKAGE_FAIL_NTH");
    remaining = fault ? (unsigned)strtoul(fault, NULL, 10) : 0;
#endif
    memset(&candidate, 0, sizeof(candidate));
    validate_result = config_package_service_validate_imported(&report, &candidate, &sequence);
    if (report.result != validate_result || report.valid != (validate_result == CONFIG_VALIDATE_RESULT_OK))
    {
        return 8; /* report must describe the returned result */
    }
    if (validate_result != CONFIG_VALIDATE_RESULT_OK && sequence != 0u)
    {
        return 9; /* no sequence leaks out of a rejection */
    }
    if (g_saved || g_floor != (uint32_t)strtoul(argv[6], NULL, 0))
    {
        return 10; /* validation never writes */
    }
    printf("validate=%s seq=%lu", config_validate_service_result_to_string(validate_result),
           (unsigned long)sequence);
    const unsigned long apply = strtoul(argv[9], NULL, 0);
    if (apply == 2u || apply == 3u)
    {
        config_import_service_status_t status;
        UA_Variant applied = false;
        g_fail_refresh = apply == 2u;
        if (model_apply_imported_config(NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0u, NULL, 1u,
                                        &applied) != UA_STATUSCODE_GOOD || applied != g_audit_success)
        {
            return 13;
        }
        config_import_service_get_status(&status);
        printf(" applied=%d active=%d restart=%d", applied, status.session_active, g_pending_actions.restart_pending);
    }
    else if (apply == 1u && validate_result == CONFIG_VALIDATE_RESULT_OK)
    {
        const config_package_commit_result_t commit = config_package_service_commit(&candidate, sequence);
        printf(" commit=%d order=%d", (int)commit, g_order);
        if (commit == CONFIG_PACKAGE_COMMIT_OK)
        {
            /* Round trip: re-export the applied configuration next to the package. */
            char path[512];
            FILE *out;
            (void)snprintf(path, sizeof(path), "%s.after.json", argv[4]);
            if (!config_export_service_write_running_json(json, sizeof(json))) return 11;
            out = fopen(path, "wb");
            if (out == NULL) return 12;
            fputs(json, out);
            fclose(out);
        }
    }
    else
    {
        printf(" commit=-");
    }
    printf(" floor=%lu saved=%d uri=%s\n", (unsigned long)g_floor, g_saved ? 1 : 0, g_running.product_instance_uri);
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    assert(!remaining && !outstanding);
#endif
    free(key);
    free(package);
    return 0;
}
