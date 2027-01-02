#ifndef SERVICES_COMPUTED_RUNTIME_H
#define SERVICES_COMPUTED_RUNTIME_H

#include "computed_graph.h"
#include "services/channel_manager.h"
#include "drivers/computed_driver.h"

typedef struct
{
    uint64_t bits, utc;
    uint32_t tick, count, generation, expiry, token;
    uint8_t type, quality;
    bool present, blocked;
} computed_frame_t;

typedef struct
{
    computed_state_t kernel;
    uint32_t consumed[2], deadline, expiry;
    uint8_t dirty, recovery;
    bool scheduled, failed, present;
} computed_node_t;

typedef struct
{
    computed_node_t state;
    double insertion;
    uint8_t index;
    bool insert, publish, error;
} computed_change_t;

typedef struct
{
    computed_graph_t graph;
    double coefficients[COMPUTED_OUTPUT_LIMIT][2];
    computed_node_t nodes[COMPUTED_OUTPUT_LIMIT];
    computed_change_t changes[COMPUTED_OUTPUT_LIMIT];
    computed_frame_t frame[PLATFORM_CHANNEL_LIMIT];
    telemetry_channel_snapshot_t observer;
    uint32_t revision, last;
    uint16_t captured, captured_losses, pending, losses, fresh, lost, seen, expired, masked, stale;
    bool started, overrun;
    double ring[];
} computed_bank_t;

/* SensorTask owns evaluation. The activation mutex pins the bank through
 * callbacks. Registry event masks are exchanged under the slot lock. */
bool computed_bank_create(const computed_profile_t *request, uint32_t revision, computed_bank_t **out);
void sensor_manager_finish_graph(void);
bool sensor_manager_reserve_transports(const device_profile_config_t *profile);
bool sensor_manager_activate_reserved(const device_profile_config_t *profile, uint32_t revision,
                                       computed_bank_t *bank);
bool sensor_manager_activate_graph(const computed_profile_t *request, uint32_t revision);
void computed_bank_destroy(computed_bank_t *bank);
uint64_t computed_now_us(void);
void computed_evaluate_frame(computed_bank_t *bank, uint32_t now);
bool channel_manager_activation_sample(size_t index);
bool channel_manager_graph_idle(void);
void channel_manager_bind_computed(computed_bank_t *bank);
bool channel_manager_capture_computed(computed_bank_t *bank, uint32_t now);
bool channel_manager_commit_computed(computed_bank_t *bank, uint32_t now,
                                     channel_manager_sample_observer_t observer);
uint32_t computed_wait_ms(const computed_bank_t *bank, uint32_t now);
bool config_service_transaction_active(void);
#endif
