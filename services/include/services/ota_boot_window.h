#ifndef SERVICES_OTA_BOOT_WINDOW_H
#define SERVICES_OTA_BOOT_WINDOW_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    OTA_BOOT_HEALTH_SCHEDULER,
    OTA_BOOT_HEALTH_CONFIGURATION,
    OTA_BOOT_HEALTH_STORAGE,
    OTA_BOOT_HEALTH_NETWORK,
    OTA_BOOT_HEALTH_OPCUA,
    OTA_BOOT_HEALTH_OWNER_COUNT,
} ota_boot_health_owner_t;

typedef enum {
    OTA_BOOT_HEALTH_UNAVAILABLE,
    OTA_BOOT_HEALTH_READY,
    OTA_BOOT_HEALTH_FAILED,
} ota_boot_health_state_t;

typedef enum {
    OTA_BOOT_WINDOW_WAIT,
    OTA_BOOT_WINDOW_CONFIRM,
    OTA_BOOT_WINDOW_TIMEOUT,
    OTA_BOOT_WINDOW_FAILED,
} ota_boot_window_decision_t;

typedef struct {
    uint64_t observed_us;
    uint32_t generation;
    ota_boot_health_state_t state;
    uint32_t reason;
} ota_boot_health_snapshot_t;

typedef struct {
    uint64_t ready_since_us;
    bool sustained_started;
} ota_boot_window_progress_t;

enum {
    OTA_BOOT_WINDOW_SAMPLE_MS = 100u,
    OTA_BOOT_WINDOW_COMMIT_BUDGET_US = 500000u,
    OTA_BOOT_WINDOW_CUTOFF_US = 36000000u,
};

/* Set before starting the scheduler. Release only after durable confirmation. */
void ota_boot_window_enter(void);
void ota_boot_window_release(void);
bool ota_boot_window_is_unconfirmed(void);

/* Each slot has one owning writer. READY records actual completed work. */
void ota_boot_window_publish(ota_boot_health_owner_t owner,
                             ota_boot_health_state_t state, uint32_t reason);
void ota_boot_window_snapshot(ota_boot_health_snapshot_t out[OTA_BOOT_HEALTH_OWNER_COUNT]);

/* All timestamps use the same monotonic clock. The origin includes handoff. */
ota_boot_window_decision_t ota_boot_window_evaluate(
    ota_boot_window_progress_t *progress, uint64_t now_us, uint64_t elapsed_us,
    const ota_boot_health_snapshot_t owners[OTA_BOOT_HEALTH_OWNER_COUNT]);

#endif
