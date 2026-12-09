#include "services/ota_boot_window.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "pico/time.h"

static bool g_unconfirmed;
static ota_boot_health_snapshot_t g_owners[OTA_BOOT_HEALTH_OWNER_COUNT];

void ota_boot_window_enter(void)
{
    g_unconfirmed = true;
}

void ota_boot_window_release(void)
{
    taskENTER_CRITICAL();
    g_unconfirmed = false;
    taskEXIT_CRITICAL();
}

bool ota_boot_window_is_unconfirmed(void)
{
    bool pending;
    taskENTER_CRITICAL();
    pending = g_unconfirmed;
    taskEXIT_CRITICAL();
    return pending;
}

void ota_boot_window_publish(ota_boot_health_owner_t owner,
                             ota_boot_health_state_t state, uint32_t reason)
{
    if ((unsigned)owner >= OTA_BOOT_HEALTH_OWNER_COUNT)
    {
        return;
    }
    taskENTER_CRITICAL();
    if (g_unconfirmed && g_owners[owner].state != OTA_BOOT_HEALTH_FAILED)
    {
        ota_boot_health_snapshot_t *const slot = &g_owners[owner];
        slot->observed_us = time_us_64();
        if (slot->generation < UINT32_MAX)
        {
            ++slot->generation;
        }
        slot->state = state;
        slot->reason = reason;
    }
    taskEXIT_CRITICAL();
}

void ota_boot_window_snapshot(ota_boot_health_snapshot_t out[OTA_BOOT_HEALTH_OWNER_COUNT])
{
    taskENTER_CRITICAL();
    memcpy(out, g_owners, sizeof(g_owners));
    taskEXIT_CRITICAL();
}

ota_boot_window_decision_t ota_boot_window_evaluate(
    ota_boot_window_progress_t *progress, uint64_t now_us, uint64_t elapsed_us,
    const ota_boot_health_snapshot_t owners[OTA_BOOT_HEALTH_OWNER_COUNT])
{
    const uint32_t readiness_cutoff_us = 32000000u;
    const uint32_t sustained_us = 3000000u;
    const uint32_t progress_freshness_us = 2000000u;
    bool ready = true;

    for (unsigned owner = 0u; owner < OTA_BOOT_HEALTH_OWNER_COUNT; ++owner)
    {
        const ota_boot_health_snapshot_t *const snapshot = &owners[owner];
        if (snapshot->state == OTA_BOOT_HEALTH_FAILED)
        {
            return OTA_BOOT_WINDOW_FAILED;
        }
        const bool requires_progress = owner == OTA_BOOT_HEALTH_NETWORK ||
                                       owner == OTA_BOOT_HEALTH_OPCUA;
        if (snapshot->state != OTA_BOOT_HEALTH_READY || snapshot->generation == 0u ||
            snapshot->observed_us > now_us ||
            (requires_progress && now_us - snapshot->observed_us > progress_freshness_us))
        {
            ready = false;
        }
    }
    if (elapsed_us >= OTA_BOOT_WINDOW_CUTOFF_US)
    {
        return OTA_BOOT_WINDOW_TIMEOUT;
    }
    if (!ready)
    {
        if (progress->sustained_started)
        {
            return OTA_BOOT_WINDOW_FAILED;
        }
        return elapsed_us >= readiness_cutoff_us ? OTA_BOOT_WINDOW_TIMEOUT : OTA_BOOT_WINDOW_WAIT;
    }
    if (!progress->sustained_started)
    {
        if (elapsed_us > readiness_cutoff_us)
        {
            return OTA_BOOT_WINDOW_TIMEOUT;
        }
        progress->sustained_started = true;
        progress->ready_since_us = elapsed_us;
        return OTA_BOOT_WINDOW_WAIT;
    }
    if (elapsed_us < progress->ready_since_us)
    {
        return OTA_BOOT_WINDOW_FAILED;
    }
    if (elapsed_us - progress->ready_since_us < sustained_us)
    {
        return OTA_BOOT_WINDOW_WAIT;
    }
    return elapsed_us < OTA_BOOT_WINDOW_CUTOFF_US - OTA_BOOT_WINDOW_COMMIT_BUDGET_US
               ? OTA_BOOT_WINDOW_CONFIRM : OTA_BOOT_WINDOW_TIMEOUT;
}
