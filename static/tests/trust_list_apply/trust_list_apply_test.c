/*
 * Host test of the two remote trust-list paths (SetTrustList and the chunked
 * import) in security_trust_import_service.c, of the trusted-client count
 * extracted from security_service.c and of the runtime verifier refresh
 * extracted from model_security.c by test_trust_list_apply.py. Certificates
 * are parsed by the real mbedTLS sources of the firmware.
 *
 * The refresh part shows only that a failure requests a server restart. It
 * does not run the restart or rebuild a real verifier.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <FreeRTOS.h>
#include "mbedtls/pem.h"
#include "mbedtls/x509_crt.h"
#include "ota/ota_state.h"
#include "services/ota_boot_window.h"
#include "services/security_service.h"
#include "services/security_trust_import_service.h"

#define CHECK(condition) \
    do { if (!(condition)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #condition); exit(1); } } while (0)

static bool g_unconfirmed;
static bool g_commissioning;
static bool g_commit_fails;
static bool g_malloc_fails;
static int g_live_allocations;
static uint8_t g_stored[SECURITY_SERVICE_TRUST_LIST_MAX_LEN];
static size_t g_stored_length;
static unsigned g_commits;

void *pvPortMalloc(size_t size)
{
    if (g_malloc_fails)
    {
        return NULL;
    }
    ++g_live_allocations;
    return malloc(size);
}
void vPortFree(void *pointer) { --g_live_allocations; free(pointer); }
bool ota_boot_window_is_unconfirmed(void) { return g_unconfirmed; }
bool security_service_is_commissioning_mode(void) { return g_commissioning; }

bool security_service_set_trust_list(const uint8_t *trust_list, size_t length)
{
    if (g_commit_fails)
    {
        return false;
    }
    if (length > 0u)
    {
        memcpy(g_stored, trust_list, length);
    }
    g_stored_length = length;
    ++g_commits;
    return true;
}

uint32_t ota_crc32_compute(const void *data, size_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t sum = 1u;
    while (length-- > 0u)
    {
        sum = sum * 31u + *bytes++;
    }
    return sum;
}

typedef struct { const char *name; const uint8_t *data; size_t size; } fixture_t;
#include "fixtures.inc" /* GOOD_*, g_bad[], SECRET_MARKER */

bool security_service_get_trust_list(security_service_blob_view_t *out_view)
{
    out_view->data = g_stored;
    out_view->length = g_stored_length;
    return g_stored_length > 0u;
}

#include "count.inc"

static security_trust_import_service_result_t direct(fixture_t list)
{
    return security_trust_import_service_apply_direct(list.data, list.size);
}

static bool stored_is(fixture_t list)
{
    return g_stored_length == list.size && memcmp(g_stored, list.data, list.size) == 0;
}

static bool stored_contains(const char *text)
{
    const size_t length = strlen(text);
    for (size_t offset = 0u; offset + length <= g_stored_length; ++offset)
    {
        if (memcmp(&g_stored[offset], text, length) == 0)
        {
            return true;
        }
    }
    return false;
}

static security_trust_import_service_result_t staged(fixture_t list, uint32_t *out_count)
{
    security_trust_import_service_report_t report = {0};
    security_trust_import_service_result_t result;

    CHECK(security_trust_import_service_begin((uint32_t)list.size, ota_crc32_compute(list.data, list.size),
                                              SECURITY_TRUST_IMPORT_SERVICE_SCHEMA_VERSION) ==
          SECURITY_TRUST_IMPORT_RESULT_OK);
    for (size_t offset = 0u; offset < list.size;)
    {
        const size_t left = list.size - offset;
        const size_t chunk = left < SECURITY_TRUST_IMPORT_SERVICE_MAX_CHUNK_BYTES
                                 ? left : SECURITY_TRUST_IMPORT_SERVICE_MAX_CHUNK_BYTES;
        CHECK(security_trust_import_service_write_chunk(&list.data[offset], chunk) ==
              SECURITY_TRUST_IMPORT_RESULT_OK);
        offset += chunk;
    }
    result = security_trust_import_service_apply_staged(&report);
    if (out_count != NULL)
    {
        *out_count = report.certificate_count;
    }
    if (result != SECURITY_TRUST_IMPORT_RESULT_OK)
    {
        CHECK(security_trust_import_service_abort() == SECURITY_TRUST_IMPORT_RESULT_OK);
    }
    return result;
}

static void test_accepted_lists(void)
{
    static const struct { const fixture_t *list; uint32_t count; } good[] = {
        {&GOOD_DER, 1u}, {&GOOD_PEM, 1u}, {&GOOD_PEM_NO_NEWLINE, 1u}, {&GOOD_PEM_TWO, 2u}, {&GOOD_PEM_CRLF, 2u}};

    for (size_t index = 0u; index < sizeof(good) / sizeof(good[0]); ++index)
    {
        uint32_t count = 0u;
        CHECK(direct(*good[index].list) == SECURITY_TRUST_IMPORT_RESULT_OK && stored_is(*good[index].list));
        CHECK(security_service_get_trusted_client_count() == good[index].count);
        g_stored_length = 0u;
        CHECK(security_service_get_trusted_client_count() == 0u);
        CHECK(staged(*good[index].list, &count) == SECURITY_TRUST_IMPORT_RESULT_OK && count == good[index].count);
        CHECK(stored_is(*good[index].list));
    }
}

static void test_refused_lists(void)
{
    static uint8_t oversized[SECURITY_SERVICE_TRUST_LIST_MAX_LEN + 1u];
    unsigned commits;

    CHECK(direct(GOOD_DER) == SECURITY_TRUST_IMPORT_RESULT_OK);
    commits = g_commits;
    for (size_t index = 0u; index < sizeof(g_bad) / sizeof(g_bad[0]); ++index)
    {
        const security_trust_import_service_result_t by_call = direct(g_bad[index]);
        const security_trust_import_service_result_t by_chunks = staged(g_bad[index], NULL);

        if (by_call != SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED ||
            by_chunks != SECURITY_TRUST_IMPORT_RESULT_PARSE_FAILED)
        {
            fprintf(stderr, "FAIL %s: direct %d, chunked %d\n", g_bad[index].name, (int)by_call, (int)by_chunks);
            exit(1);
        }
    }
    CHECK(security_trust_import_service_apply_direct(oversized, sizeof(oversized)) ==
          SECURITY_TRUST_IMPORT_RESULT_TOO_LARGE);
    CHECK(security_trust_import_service_apply_direct(NULL, 4u) == SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT);
    /* ExportTrustList returns these bytes: nothing foreign may be in them. */
    CHECK(g_commits == commits && stored_is(GOOD_DER) && !stored_contains(SECRET_MARKER));
}

static void test_count_of_unusable_list(void)
{
    memcpy(g_stored, "-----BEGIN garbage", 18u);
    g_stored_length = 18u;
    CHECK(security_service_get_trusted_client_count() == 0u);
    CHECK(direct(GOOD_PEM_TWO) == SECURITY_TRUST_IMPORT_RESULT_OK);
    CHECK(security_service_get_trusted_client_count() == 2u);
    g_malloc_fails = true; /* unknown is not zero */
    CHECK(security_service_get_trusted_client_count() == 2u);
    g_malloc_fails = false;
}

static void test_empty_list(void)
{
    const fixture_t empty = {"empty", (const uint8_t *)"", 0u};

    CHECK(direct(GOOD_DER) == SECURITY_TRUST_IMPORT_RESULT_OK);
    CHECK(direct(empty) == SECURITY_TRUST_IMPORT_RESULT_INVALID_ARGUMENT && stored_is(GOOD_DER));
    g_commissioning = true;
    CHECK(direct(empty) == SECURITY_TRUST_IMPORT_RESULT_OK && g_stored_length == 0u);
    g_commissioning = false;
}

static void test_failures(void)
{
    CHECK(direct(GOOD_DER) == SECURITY_TRUST_IMPORT_RESULT_OK);
    g_unconfirmed = true;
    CHECK(direct(GOOD_PEM) == SECURITY_TRUST_IMPORT_RESULT_BUSY);
    g_unconfirmed = false;
    g_malloc_fails = true;
    CHECK(direct(GOOD_PEM) == SECURITY_TRUST_IMPORT_RESULT_OUT_OF_MEMORY);
    g_malloc_fails = false;
    g_commit_fails = true;
    CHECK(direct(GOOD_PEM) == SECURITY_TRUST_IMPORT_RESULT_APPLY_FAILED);
    g_commit_fails = false;
    CHECK(stored_is(GOOD_DER));
    CHECK(g_live_allocations == 0);
}

/* ---- model_refresh_runtime_trust_backends ---- */
typedef enum { UA_STATUSCODE_GOOD, UA_STATUSCODE_BADINTERNALERROR, UA_STATUSCODE_BADOUTOFMEMORY } UA_StatusCode;
typedef struct { bool managed; UA_StatusCode result; unsigned refreshes; } UA_CertificateGroup;
typedef struct { UA_CertificateGroup secureChannelPKI; UA_CertificateGroup sessionPKI; } UA_ServerConfig;
typedef struct { UA_ServerConfig *config; } UA_Server;
static struct { bool restart_pending; } g_pending_actions;

static UA_ServerConfig *UA_Server_getConfig(UA_Server *server) { return server->config; }
static bool security_certificate_group_service_manages(const UA_CertificateGroup *group) { return group->managed; }
static UA_StatusCode security_certificate_group_service_refresh(UA_CertificateGroup *group)
{
    ++group->refreshes;
    return group->result;
}

#include "refresh.inc"

static void test_refresh_failure_restarts(void)
{
    for (unsigned failing = 0u; failing < 3u; ++failing) /* 0: none, 1: channel, 2: session */
    {
        UA_ServerConfig config = {{true, UA_STATUSCODE_GOOD, 0u}, {true, UA_STATUSCODE_GOOD, 0u}};
        UA_Server server = {&config};

        config.secureChannelPKI.result = failing == 1u ? UA_STATUSCODE_BADOUTOFMEMORY : UA_STATUSCODE_GOOD;
        config.sessionPKI.result = failing == 2u ? UA_STATUSCODE_BADOUTOFMEMORY : UA_STATUSCODE_GOOD;
        g_pending_actions.restart_pending = false;
        CHECK((model_refresh_runtime_trust_backends(&server) == UA_STATUSCODE_GOOD) == (failing == 0u));
        CHECK(g_pending_actions.restart_pending == (failing != 0u));
        CHECK(config.secureChannelPKI.refreshes == 1u);
    }
    {
        /* A restart that something else already requested is never cancelled. */
        UA_ServerConfig open = {{false, UA_STATUSCODE_GOOD, 0u}, {false, UA_STATUSCODE_GOOD, 0u}};
        UA_Server server = {&open};
        g_pending_actions.restart_pending = true;
        CHECK(model_refresh_runtime_trust_backends(&server) == UA_STATUSCODE_GOOD);
        CHECK(g_pending_actions.restart_pending && open.secureChannelPKI.refreshes == 0u);
    }
}

int main(void)
{
    security_trust_import_service_init();
    test_accepted_lists();
    test_refused_lists();
    test_count_of_unusable_list();
    test_empty_list();
    test_failures();
    test_refresh_failure_restarts();
    puts("trust list apply: PASS");
    return 0;
}
