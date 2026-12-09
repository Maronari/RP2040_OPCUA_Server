/*
 * Host fixture appended to the production commissioning-window functions by
 * test_security_commissioning_window.py. The runner supplies the tiny service
 * dependencies and extracts the functions directly from security_service.c.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

extern bool security_service_is_commissioning_mode(void);
extern bool security_service_set_commissioning_mode(bool enabled);
extern bool security_service_expire_commissioning_window(void);

extern uint64_t g_test_now_us;
extern bool g_test_store_ready;
extern bool g_test_ota_unconfirmed;

#define WINDOW_US (UINT64_C(900) * UINT64_C(1000000))

static void reset_fixture(void)
{
    g_test_now_us = 0u;
    g_test_store_ready = true;
    g_test_ota_unconfirmed = false;
    (void)security_service_set_commissioning_mode(false);
}

static void test_default_is_closed_and_expiry_is_an_edge(void)
{
    reset_fixture();
    assert(!security_service_is_commissioning_mode());
    assert(!security_service_expire_commissioning_window());
}

static void test_exact_fifteen_minute_window(void)
{
    reset_fixture();
    g_test_now_us = UINT64_C(123);
    assert(security_service_set_commissioning_mode(true));
    assert(security_service_is_commissioning_mode());

    g_test_now_us += WINDOW_US - 1u;
    assert(!security_service_expire_commissioning_window());
    assert(security_service_is_commissioning_mode());

    ++g_test_now_us;
    assert(security_service_expire_commissioning_window());
    assert(!security_service_is_commissioning_mode());
    assert(!security_service_expire_commissioning_window());
}

static void test_repeated_enable_does_not_extend_deadline(void)
{
    reset_fixture();
    assert(security_service_set_commissioning_mode(true));
    g_test_now_us = WINDOW_US - 1u;
    assert(security_service_set_commissioning_mode(true));
    assert(!security_service_expire_commissioning_window());
    ++g_test_now_us;
    assert(security_service_expire_commissioning_window());
}

static void test_explicit_close_and_ota_guard(void)
{
    reset_fixture();
    assert(security_service_set_commissioning_mode(true));
    assert(security_service_set_commissioning_mode(false));
    assert(!security_service_is_commissioning_mode());

    g_test_ota_unconfirmed = true;
    assert(!security_service_set_commissioning_mode(true));
    assert(!security_service_is_commissioning_mode());

    g_test_ota_unconfirmed = false;
    assert(security_service_set_commissioning_mode(true));
    g_test_ota_unconfirmed = true;
    g_test_now_us = WINDOW_US;
    assert(security_service_expire_commissioning_window());
    assert(!security_service_is_commissioning_mode());
}

static void test_store_and_clock_fail_closed(void)
{
    reset_fixture();
    g_test_store_ready = false;
    assert(!security_service_set_commissioning_mode(true));
    assert(!security_service_is_commissioning_mode());

    g_test_store_ready = true;
    g_test_now_us = UINT64_MAX - WINDOW_US + 1u;
    assert(!security_service_set_commissioning_mode(true));
    assert(!security_service_is_commissioning_mode());
}

int main(void)
{
    test_default_is_closed_and_expiry_is_an_edge();
    test_exact_fifteen_minute_window();
    test_repeated_enable_does_not_extend_deadline();
    test_explicit_close_and_ota_guard();
    test_store_and_clock_fail_closed();
    return 0;
}
