/*
 * Host fixture appended to the production commissioning-window functions by
 * test_security_commissioning_window.py. The runner supplies the tiny service
 * dependencies and extracts the functions and result enum directly from
 * security_service.c / security_service.h.
 *
 * The fixture plays the server loop: a result for which
 * security_service_commissioning_result_changed() is true, or a true return
 * from security_service_expire_commissioning_window(), is the only event that
 * may schedule a controlled server restart.  A "server restart" in this
 * fixture therefore touches no service state, which models the production
 * guarantee that the rebuild preserves the original monotonic deadline.  An
 * MCU reboot is modelled by the service init reset (window closed).
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

extern uint64_t g_test_now_us;
extern bool g_test_store_ready;
extern bool g_test_ota_unconfirmed;
extern bool g_commissioning_window_open;
extern uint64_t g_commissioning_deadline_us;

#define WINDOW_US (UINT64_C(900) * UINT64_C(1000000))

static unsigned g_restart_requests;

static void reset_fixture(void)
{
    g_test_now_us = 0u;
    g_test_store_ready = true;
    g_test_ota_unconfirmed = false;
    g_restart_requests = 0u;
    /* Equivalent to security_service_reset_all_runtime_state() on boot. */
    g_commissioning_window_open = false;
    g_commissioning_deadline_us = 0u;
}

static security_commissioning_result_t request(bool open)
{
    const security_commissioning_result_t result = security_service_request_commissioning(open);
    if (security_service_commissioning_result_changed(result))
    {
        ++g_restart_requests;
    }
    return result;
}

static void poll_server_loop(void)
{
    if (security_service_expire_commissioning_window())
    {
        ++g_restart_requests;
    }
}

static void test_default_is_closed_and_expiry_is_an_edge(void)
{
    reset_fixture();
    assert(!security_service_is_commissioning_mode());
    assert(!security_service_expire_commissioning_window());
    assert(request(false) == SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED);
    assert(g_restart_requests == 0u);
}

static void test_exact_fifteen_minute_window(void)
{
    reset_fixture();
    g_test_now_us = UINT64_C(123);
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    assert(g_restart_requests == 1u);
    assert(security_service_is_commissioning_mode());

    g_test_now_us += WINDOW_US - 1u;
    poll_server_loop();
    assert(security_service_is_commissioning_mode());
    assert(g_restart_requests == 1u);

    ++g_test_now_us;
    /* Truthful before the loop consumes the edge. */
    assert(!security_service_is_commissioning_mode());
    poll_server_loop();
    assert(g_restart_requests == 2u);
    assert(!security_service_is_commissioning_mode());
    poll_server_loop();
    assert(g_restart_requests == 2u);
}

static void test_repeated_enter_neither_extends_nor_restarts(void)
{
    reset_fixture();
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    g_test_now_us = WINDOW_US - 1u;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN);
    assert(security_service_commissioning_result_succeeded(SECURITY_COMMISSIONING_RESULT_ALREADY_OPEN));
    assert(g_restart_requests == 1u);
    assert(g_commissioning_deadline_us == WINDOW_US);
    ++g_test_now_us;
    poll_server_loop();
    assert(!security_service_is_commissioning_mode());
    assert(g_restart_requests == 2u);
}

static void test_expired_unconsumed_window_is_not_reopened(void)
{
    reset_fixture();
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    g_test_now_us = WINDOW_US;
    /* A method call inside the same iterate pass as expiry cannot bridge
     * the old window into a new one without a strict rebuild. */
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING);
    assert(!security_service_commissioning_result_succeeded(SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING));
    assert(g_commissioning_deadline_us == WINDOW_US);
    poll_server_loop();
    assert(g_restart_requests == 2u);
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    assert(g_commissioning_deadline_us == 2u * WINDOW_US);
}

static void test_server_restart_preserves_and_reboot_closes(void)
{
    reset_fixture();
    g_test_now_us = UINT64_C(1000);
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    /* Controlled server rebuild: no service call, deadline unchanged. */
    g_test_now_us += WINDOW_US / 2u;
    assert(security_service_is_commissioning_mode());
    assert(g_commissioning_deadline_us == UINT64_C(1000) + WINDOW_US);

    /* MCU reboot: monotonic time restarts and init closes the window. */
    reset_fixture();
    assert(!security_service_is_commissioning_mode());
    assert(!security_service_expire_commissioning_window());
}

/* model_configure_secure_server() consumes an expiry edge before choosing
 * endpoints; the loop poll afterwards must not request a second restart. */
static void rebuild_endpoints(void)
{
    (void)security_service_expire_commissioning_window();
}

static void test_expiry_during_rebuild_restarts_once(void)
{
    reset_fixture();
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    assert(g_restart_requests == 1u);
    g_test_now_us = WINDOW_US; /* Deadline passes while the server rebuilds. */
    rebuild_endpoints();
    assert(!security_service_is_commissioning_mode());
    poll_server_loop();
    assert(g_restart_requests == 1u);
}

static void test_explicit_close_and_ota_guard(void)
{
    reset_fixture();
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    assert(request(false) == SECURITY_COMMISSIONING_RESULT_CLOSED);
    assert(g_restart_requests == 2u);
    assert(!security_service_is_commissioning_mode());
    assert(request(false) == SECURITY_COMMISSIONING_RESULT_ALREADY_CLOSED);
    assert(g_restart_requests == 2u);

    g_test_ota_unconfirmed = true;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OTA_UNCONFIRMED);
    assert(!security_service_is_commissioning_mode());

    g_test_ota_unconfirmed = false;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    /* Closing never depends on OTA confirmation or the store. */
    g_test_ota_unconfirmed = true;
    g_test_store_ready = false;
    assert(request(false) == SECURITY_COMMISSIONING_RESULT_CLOSED);
    assert(!security_service_is_commissioning_mode());

    g_test_ota_unconfirmed = false;
    g_test_store_ready = true;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_OPENED);
    g_test_ota_unconfirmed = true;
    g_test_now_us += WINDOW_US;
    poll_server_loop();
    assert(!security_service_is_commissioning_mode());
}

static void test_store_and_clock_fail_closed(void)
{
    reset_fixture();
    g_test_store_ready = false;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_STORE_UNAVAILABLE);
    assert(!security_service_is_commissioning_mode());

    g_test_store_ready = true;
    g_test_now_us = UINT64_MAX - WINDOW_US + 1u;
    assert(request(true) == SECURITY_COMMISSIONING_RESULT_CLOCK_LIMIT);
    assert(!security_service_is_commissioning_mode());
    assert(g_restart_requests == 0u);
}

static void test_result_text_is_stable_and_bounded(void)
{
    security_commissioning_result_t result;
    for (result = SECURITY_COMMISSIONING_RESULT_OPENED;
         result <= SECURITY_COMMISSIONING_RESULT_EXPIRY_PENDING;
         result = (security_commissioning_result_t)(result + 1))
    {
        const char *text = security_service_commissioning_result_to_string(result);
        assert(text != NULL);
        assert(strcmp(text, "unknown") != 0);
        assert(strlen(text) < 48u);
    }
    assert(strcmp(security_service_commissioning_result_to_string(
                      (security_commissioning_result_t)99), "unknown") == 0);
}

int main(void)
{
    test_default_is_closed_and_expiry_is_an_edge();
    test_exact_fifteen_minute_window();
    test_repeated_enter_neither_extends_nor_restarts();
    test_expired_unconsumed_window_is_not_reopened();
    test_server_restart_preserves_and_reboot_closes();
    test_expiry_during_rebuild_restarts_once();
    test_explicit_close_and_ota_guard();
    test_store_and_clock_fail_closed();
    test_result_text_is_stable_and_bounded();
    return 0;
}
