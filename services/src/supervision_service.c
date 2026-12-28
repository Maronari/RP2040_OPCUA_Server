#include "services/supervision_service.h"

#include <stddef.h>
#include "FreeRTOS.h"
#include "task.h"

_Static_assert(configTICK_RATE_HZ == 1000 && sizeof(TickType_t) == 4,
               "Supervision requires 32-bit millisecond ticks");
_Static_assert(SUPERVISION_COUNT <= 32, "Owner masks must fit in uint32_t");

/* All access, including sampling time, is serialized by the RTOS. No
 * allocation, logging, peripheral access or worker callbacks under lock. */
static struct
{
    uint32_t due[SUPERVISION_COUNT];
    uint32_t period[SUPERVISION_COUNT];
    uint32_t critical;
    uint32_t pending;
    uint32_t degraded;
    uint32_t latched;
} state;

_Static_assert(sizeof(state) <= 384, "Supervision SRAM budget exceeded");

static bool expired(unsigned index, uint32_t now)
{
    return now - state.due[index] <= INT32_MAX;
}

static bool start(const supervision_limit_t limits[SUPERVISION_COUNT], bool opcua_enabled)
{
    if (limits == NULL)
    {
        return false;
    }
    uint32_t critical = 0;
    for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
    {
        if (i == SUPERVISION_OPCUA && !opcua_enabled)
        {
            continue;
        }
        if (!limits[i].startup_ms || limits[i].startup_ms > INT32_MAX ||
            !limits[i].deadline_ms || limits[i].deadline_ms > INT32_MAX)
        {
            return false;
        }
        if (limits[i].critical)
        {
            critical |= UINT32_C(1) << i;
        }
    }
    if (!critical)
    {
        return false;
    }

    taskENTER_CRITICAL();
    if (state.critical)
    {
        taskEXIT_CRITICAL();
        return false;
    }
    const uint32_t now = xTaskGetTickCount();
    for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
    {
        if (i == SUPERVISION_OPCUA && !opcua_enabled)
        {
            continue;
        }
        state.due[i] = now + limits[i].startup_ms;
        state.period[i] = limits[i].deadline_ms;
        state.pending |= UINT32_C(1) << i;
    }
    state.critical = critical;
    taskEXIT_CRITICAL();
    return true;
}

bool supervision_start(const supervision_limit_t limits[SUPERVISION_COUNT])
{
    return start(limits, true);
}

bool supervision_start_runtime(bool opcua_enabled)
{
    /* Provisional bounds in ms pending board measurements. Critical means
     * loss of worker progress, never loss of a link, clock or data source. */
    static const supervision_limit_t limits[SUPERVISION_COUNT] = {
        [SUPERVISION_NETWORK]     = {2000, 2000, true},
        [SUPERVISION_ACQUISITION] = {5000, 5000, true},
        [SUPERVISION_TIME]        = {5000, 5000, true},
        [SUPERVISION_ALARM]       = {3000, 3000, true},
        [SUPERVISION_HISTORY]     = {5000, 5000, true},
        [SUPERVISION_STORAGE]     = {5000, 5000, true},
        [SUPERVISION_OPCUA]       = {32000, 16000, true},
    };
    return start(limits, opcua_enabled);
}

bool supervision_begin_opcua_restart(void)
{
    const uint32_t bit = UINT32_C(1) << SUPERVISION_OPCUA;
    taskENTER_CRITICAL();
    const uint32_t now = xTaskGetTickCount();
    if (!state.period[SUPERVISION_OPCUA] || ((state.pending | state.latched) & bit))
    {
        taskEXIT_CRITICAL();
        return false;
    }
    if (expired(SUPERVISION_OPCUA, now))
    {
        state.latched |= bit;
        taskEXIT_CRITICAL();
        return false;
    }
    /* One shutdown budget (8 s) plus one server construction (32 s). */
    state.pending |= bit;
    state.degraded &= ~bit;
    state.due[SUPERVISION_OPCUA] = now + 40000u;
    taskEXIT_CRITICAL();
    return true;
}

bool supervision_report(supervision_owner_t owner, bool degraded)
{
    if ((unsigned)owner >= SUPERVISION_COUNT)
    {
        return false;
    }
    const uint32_t bit = UINT32_C(1) << owner;
    taskENTER_CRITICAL();
    const uint32_t now = xTaskGetTickCount();
    if ((state.critical & bit) && expired(owner, now))
    {
        state.latched |= bit;
    }
    if (!state.period[owner] || (state.latched & state.critical & bit))
    {
        taskEXIT_CRITICAL();
        return false;
    }
    state.latched &= ~bit;
    state.pending &= ~bit;
    state.degraded = (state.degraded & ~bit) | (degraded ? bit : 0u);
    state.due[owner] = now + state.period[owner];
    taskEXIT_CRITICAL();
    return true;
}

supervision_decision_t supervision_evaluate(void)
{
    supervision_decision_t result = {0};
    taskENTER_CRITICAL();
    if (state.critical)
    {
        const uint32_t now = xTaskGetTickCount();
        for (unsigned i = 0; i < SUPERVISION_COUNT; ++i)
        {
            if (state.period[i] && expired(i, now))
            {
                state.latched |= UINT32_C(1) << i;
            }
        }
        result.expired = state.latched;
        result.pending = state.pending & ~state.latched;
        result.degraded = state.degraded & ~state.latched;
        result.feed_permitted = !(state.latched & state.critical);
    }
    taskEXIT_CRITICAL();
    return result;
}
