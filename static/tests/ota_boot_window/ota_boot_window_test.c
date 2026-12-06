#include "services/ota_boot_window.h"

#include <assert.h>

static uint64_t now_us;

uint64_t time_us_64(void)
{
    return now_us;
}

static ota_boot_window_decision_t evaluate(ota_boot_window_progress_t *progress)
{
    ota_boot_health_snapshot_t snapshot[OTA_BOOT_HEALTH_OWNER_COUNT];
    ota_boot_window_snapshot(snapshot);
    return ota_boot_window_evaluate(progress, now_us, now_us, snapshot);
}

static void publish_progress(void)
{
    ota_boot_window_publish(OTA_BOOT_HEALTH_NETWORK, OTA_BOOT_HEALTH_READY, 0u);
    ota_boot_window_publish(OTA_BOOT_HEALTH_OPCUA, OTA_BOOT_HEALTH_READY, 0u);
}

int main(void)
{
    ota_boot_window_progress_t progress = {0};
    assert(!ota_boot_window_is_unconfirmed());
    ota_boot_window_enter();
    assert(ota_boot_window_is_unconfirmed());

    now_us = 31999999u;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_WAIT);
    ++now_us;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_TIMEOUT);

    for (unsigned owner = 0u; owner < OTA_BOOT_HEALTH_OWNER_COUNT; ++owner)
    {
        ota_boot_window_publish((ota_boot_health_owner_t)owner, OTA_BOOT_HEALTH_READY, 0u);
    }
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_WAIT);
    assert(progress.sustained_started);
    now_us = 34000001u;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_FAILED);
    publish_progress();
    now_us = 34999999u;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_WAIT);
    ++now_us;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_CONFIRM);
    now_us = 35500000u;
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_TIMEOUT);

    progress = (ota_boot_window_progress_t){0};
    publish_progress();
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_TIMEOUT);
    ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_FAILED, 4u);
    ota_boot_window_publish(OTA_BOOT_HEALTH_STORAGE, OTA_BOOT_HEALTH_READY, 0u);
    assert(evaluate(&progress) == OTA_BOOT_WINDOW_FAILED);
    assert(ota_boot_window_is_unconfirmed());
    ota_boot_window_release();
    assert(!ota_boot_window_is_unconfirmed());
    return 0;
}
