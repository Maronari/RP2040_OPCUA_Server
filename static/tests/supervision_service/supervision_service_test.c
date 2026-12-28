#include "services/supervision_service.h"
#include "task.h"
#include <assert.h>
#include <pthread.h>
#include <string.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool held;
static uint32_t tick;

void test_enter(void)
{
    assert(!held && pthread_mutex_lock(&lock) == 0);
    held = true;
}

void test_exit(void)
{
    assert(held);
    held = false;
    assert(pthread_mutex_unlock(&lock) == 0);
}

TickType_t xTaskGetTickCount(void)
{
    assert(held);
    return tick;
}

static void *worker(void *arg)
{
    const supervision_owner_t owner = *(supervision_owner_t *)arg;
    for (unsigned n = 0; n < 2000; ++n)
    {
        assert(supervision_report(owner, (n & 1u) != 0));
        supervision_decision_t d = supervision_evaluate();
        assert(d.feed_permitted && !d.expired && !(d.pending & d.degraded));
    }
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const uint32_t all = (1u << SUPERVISION_COUNT) - 1u;
    const uint32_t history = 1u << SUPERVISION_HISTORY;
    const uint32_t network = 1u << SUPERVISION_NETWORK;
    supervision_limit_t limits[SUPERVISION_COUNT];
    for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
    {
        limits[i] = (supervision_limit_t){10, 5, false};
    }
    assert(!supervision_evaluate().feed_permitted);
    assert(!supervision_report(SUPERVISION_NETWORK, false));
    assert(!supervision_start(NULL));
    assert(!supervision_start(limits));
    limits[SUPERVISION_NETWORK].critical = true;
    limits[SUPERVISION_OPCUA].startup_ms = 0;
    assert(!supervision_start(limits));
    limits[SUPERVISION_OPCUA].startup_ms = INT32_MAX + 1u;
    assert(!supervision_start(limits));
    limits[SUPERVISION_OPCUA].startup_ms = 10;
    limits[SUPERVISION_OPCUA].deadline_ms = 0;
    assert(!supervision_start(limits));
    limits[SUPERVISION_OPCUA].deadline_ms = UINT32_MAX;
    assert(!supervision_start(limits));
    limits[SUPERVISION_OPCUA].deadline_ms = 5;
    tick = UINT32_MAX - 6;
    assert(supervision_start(limits));
    assert(!supervision_report((supervision_owner_t)-1, false));
    assert(!supervision_report(SUPERVISION_COUNT, false));
    assert(supervision_evaluate().pending == all);
    if (!strcmp(argv[1], "threads"))
    {
        pthread_t threads[SUPERVISION_COUNT];
        supervision_owner_t ids[SUPERVISION_COUNT];
        for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
        {
            ids[i] = (supervision_owner_t)i;
            assert(!pthread_create(&threads[i], NULL, worker, &ids[i]));
        }
        for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
        {
            assert(!pthread_join(threads[i], NULL));
        }
        assert(supervision_evaluate().degraded == all);
        return 0;
    }
    if (!strcmp(argv[1], "missing"))
    {
        tick += 9;
        assert(supervision_evaluate().feed_permitted);
        assert(!supervision_start(limits));
        ++tick;
        supervision_decision_t d = supervision_evaluate();
        assert(!d.feed_permitted && d.expired == all && !d.pending);
    }
    else if (!strcmp(argv[1], "poll"))
    {
        tick += 4;
        assert(supervision_report(SUPERVISION_NETWORK, false));
        tick += 4;
        assert(supervision_evaluate().feed_permitted);
        ++tick;
        supervision_decision_t d = supervision_evaluate();
        assert(!d.feed_permitted && d.expired == network);
        assert(d.pending == (all & ~network));
    }
    else if (!strcmp(argv[1], "late"))
    {
        tick += 10;
        assert(!supervision_report(SUPERVISION_NETWORK, false));
    }
    else
    {
        assert(!strcmp(argv[1], "runtime"));
        limits[SUPERVISION_NETWORK].deadline_ms = 100;
        assert(supervision_report(SUPERVISION_HISTORY, false));
        tick += 2;
        assert(supervision_report(SUPERVISION_NETWORK, true));
        tick += 3;
        supervision_decision_t d = supervision_evaluate();
        assert(d.feed_permitted && d.expired == history && d.degraded == network);
        assert(supervision_report(SUPERVISION_HISTORY, false));
        assert(!supervision_evaluate().expired);
        ++tick;
        assert(supervision_report(SUPERVISION_NETWORK, false));
        assert(!supervision_evaluate().degraded);
        tick += 4;
        for (unsigned i = 1; i < SUPERVISION_COUNT; ++i)
        {
            assert(supervision_report((supervision_owner_t)i, false));
        }
        assert(supervision_evaluate().feed_permitted);
        ++tick;
        assert(!supervision_report(SUPERVISION_NETWORK, true));
        assert(supervision_evaluate().expired == network);
    }
    assert(!supervision_evaluate().feed_permitted);
    assert(!supervision_start(limits));
    assert(!supervision_report(SUPERVISION_NETWORK, false));
    assert(!supervision_evaluate().feed_permitted);
    return 0;
}
