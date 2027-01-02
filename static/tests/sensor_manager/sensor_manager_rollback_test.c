#include "services/channel_manager.h"
#include "services/config_service.h"
#include "services/driver_catalog.h"
#include "services/history_service.h"
#include "services/sensor_manager.h"
#include "services/supervision_service.h"
#include "psram_allocator.h"
#include "FreeRTOS.h"
#include "semphr.h"

#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

static device_profile_config_t g_profile;
static uint32_t g_revision = 1u;
static uint8_t g_hardware_source;
static uint32_t g_fail_start_mask;
/* ROADMAP.md:603 -- "supported but hardware unavailable/not present", the
 * TELEMETRY_DRIVER_RESULT_TIMEOUT every bus-attached industrial driver
 * produces when nothing answers. Kept separate from the HARDWARE_FAILURE
 * masks so the tests below can prove the two are treated differently. */
static uint32_t g_timeout_start_mask;
static uint32_t g_timeout_self_test_mask;
static uint32_t g_fail_self_test_mask;
static uint32_t g_fail_read_mask;
static jmp_buf g_delay_exit;
static unsigned reports;

bool supervision_report(supervision_owner_t owner, bool degraded)
{
    (void)degraded;
    assert(owner == (reports == 0 ? SUPERVISION_ACQUISITION : SUPERVISION_HISTORY));
    ++reports;
    return true;
}

bool psram_allocator_is_ready(void) { return true; }
void *psram_calloc(size_t count, size_t size) { return calloc(count, size); }

TickType_t xTaskGetTickCount(void) { return 100u; }
void vTaskDelayUntil(TickType_t *last_wake_time, TickType_t period)
{
    assert(reports == 2);
    reports = 0;
    (void)last_wake_time;
    (void)period;
    longjmp(g_delay_exit, 1);
}
void vTaskDelay(TickType_t ticks) { (void)ticks; }

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    storage->locked = 0;
    return storage;
}
int xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks)
{
    (void)ticks;
    if (semaphore->locked)
    {
        return pdFALSE;
    }
    semaphore->locked = 1;
    return pdTRUE;
}
int xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    semaphore->locked = 0;
    return pdTRUE;
}

const device_profile_config_t *config_service_get(void) { return &g_profile; }
uint32_t config_service_get_running_revision(void) { return g_revision; }
void config_service_set_runtime_apply_callback(config_service_runtime_apply_fn callback)
{
    (void)callback;
}
bool history_service_poll(void) { return true; }
bool history_service_record_channel_sample(const char *id, telemetry_channel_value_type_t value_type,
                                           const history_service_value_t *value, service_quality_t quality,
                                           uint64_t timestamp, uint32_t interval)
{
    (void)id; (void)value_type; (void)value; (void)quality; (void)timestamp; (void)interval;
    return true;
}
bool time_service_get_utc_time_us(uint64_t *out_timestamp)
{
    *out_timestamp = 1700000000000000ULL;
    return true;
}

static uint8_t source_of(const telemetry_channel_t *channel)
{
    return ((const uint8_t *)channel->driver_context)[0];
}

static bool source_hardware_is_absent(uint8_t source)
{
    return ((g_timeout_start_mask | g_timeout_self_test_mask) & (1u << source)) != 0u;
}
static telemetry_driver_result_t fake_start(telemetry_channel_t *channel)
{
    const uint8_t source = source_of(channel);
    if ((g_fail_start_mask & (1u << source)) != 0u)
    {
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    }
    if ((g_timeout_start_mask & (1u << source)) != 0u)
    {
        return TELEMETRY_DRIVER_RESULT_TIMEOUT;
    }
    g_hardware_source = source;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t fake_stop(telemetry_channel_t *channel)
{
    (void)channel;
    g_hardware_source = 0u;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t fake_read(telemetry_channel_t *channel, uint32_t now)
{
    (void)now;
    if (source_hardware_is_absent(source_of(channel)))
    {
        /* A device that never answered startup does not answer reads either;
         * channel_manager_poll_all() turns this into SERVICE_QUALITY_BAD. */
        return TELEMETRY_DRIVER_RESULT_TIMEOUT;
    }
    if ((g_fail_read_mask & (1u << source_of(channel))) != 0u)
    {
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    }
    channel->runtime.value.f32 = (float)g_hardware_source;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t fake_configure(telemetry_channel_t *channel, const void *config)
{
    (void)channel; (void)config;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t fake_self_test(telemetry_channel_t *channel)
{
    const uint8_t source = source_of(channel);
    if ((g_fail_self_test_mask & (1u << source)) != 0u)
    {
        return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
    }
    if ((g_timeout_self_test_mask & (1u << source)) != 0u)
    {
        return TELEMETRY_DRIVER_RESULT_TIMEOUT;
    }
    return TELEMETRY_DRIVER_RESULT_OK;
}
static const telemetry_driver_vtbl_t g_driver = {
    .start = fake_start, .stop = fake_stop, .read = fake_read,
    .configure = fake_configure, .self_test = fake_self_test,
};
static bool fake_validate_source(uint8_t source, uint8_t flags)
{
    return flags == 0u && source > 0u && source <= 3u;
}
static const driver_catalog_entry_t g_entry = {
    .driver_id = CONFIG_CHANNEL_DRIVER_INTERNAL_TEMP,
    .supported_value_types = TELEMETRY_CHANNEL_VALUE_TYPE_BIT(TELEMETRY_CHANNEL_VALUE_FLOAT),
    .validate_source = fake_validate_source,
    .driver = &g_driver,
};

/* v0.5.1 T1 regression: a write-only driver (no `.read`), modeling
 * gpio_output_channel_driver.c. Found via live hardware verification --
 * sensor_manager_verify_candidate_channels() previously required a
 * SERVICE_QUALITY_GOOD read from every new/changed channel regardless of
 * read capability, so activating any write-only channel exhausted the
 * verify retry budget and rolled back the whole transaction every time. */
static telemetry_driver_result_t write_only_start(telemetry_channel_t *channel)
{
    (void)channel;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t write_only_stop(telemetry_channel_t *channel)
{
    (void)channel;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t write_only_configure(telemetry_channel_t *channel, const void *config)
{
    (void)channel; (void)config;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t write_only_self_test(telemetry_channel_t *channel)
{
    (void)channel;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static telemetry_driver_result_t write_only_write(telemetry_channel_t *channel,
                                                   const telemetry_channel_value_t *value)
{
    channel->runtime.value = *value;
    return TELEMETRY_DRIVER_RESULT_OK;
}
static const telemetry_driver_vtbl_t g_write_only_driver = {
    .start = write_only_start, .stop = write_only_stop,
    .configure = write_only_configure, .self_test = write_only_self_test,
    .write = write_only_write,
    /* .read intentionally omitted (NULL) -- this is the write-only case. */
};
static const driver_catalog_entry_t g_write_only_entry = {
    .driver_id = CONFIG_CHANNEL_DRIVER_GPIO_OUTPUT,
    .supported_value_types = TELEMETRY_CHANNEL_VALUE_TYPE_BIT(TELEMETRY_CHANNEL_VALUE_BOOLEAN),
    .capabilities = TELEMETRY_DRIVER_CAPABILITY_START | TELEMETRY_DRIVER_CAPABILITY_STOP |
                    TELEMETRY_DRIVER_CAPABILITY_WRITE | TELEMETRY_DRIVER_CAPABILITY_CONFIGURE |
                    TELEMETRY_DRIVER_CAPABILITY_SELF_TEST,
    .validate_source = fake_validate_source,
    .driver = &g_write_only_driver,
};

const driver_catalog_entry_t *driver_catalog_get_by_id(uint8_t id)
{
    if (id == g_entry.driver_id)
    {
        return &g_entry;
    }
    if (id == g_write_only_entry.driver_id)
    {
        return &g_write_only_entry;
    }
    return NULL;
}
bool driver_catalog_supports_value_type(const driver_catalog_entry_t *entry,
                                        telemetry_channel_value_type_t type)
{
    if (entry == &g_entry)
    {
        return type == TELEMETRY_CHANNEL_VALUE_FLOAT;
    }
    if (entry == &g_write_only_entry)
    {
        return type == TELEMETRY_CHANNEL_VALUE_BOOLEAN;
    }
    return false;
}
bool driver_catalog_get_resource_claims(uint8_t id, uint8_t source, uint8_t flags,
                                        driver_catalog_resource_claim_t *claims, size_t capacity,
                                        size_t *out_count)
{
    if ((id != g_entry.driver_id && id != g_write_only_entry.driver_id) || flags != 0u ||
        source == 0u || source > 3u || claims == NULL || capacity == 0u || out_count == NULL)
    {
        return false;
    }
    claims[0] = (driver_catalog_resource_claim_t){
        .type = DRIVER_CATALOG_RESOURCE_GPIO, .index = source, .shared = false};
    *out_count = 1u;
    return true;
}
bool driver_catalog_claims_are_compatible(const driver_catalog_resource_claim_t *claims, size_t count)
{
    (void)claims;
    return count <= 2u;
}

static void set_channel(size_t index, const char *id, uint8_t source)
{
    config_channel_definition_t *channel = &g_profile.channels[index];
    *channel = (config_channel_definition_t){0};
    channel->in_use = 1u;
    channel->driver_id = CONFIG_CHANNEL_DRIVER_INTERNAL_TEMP;
    channel->source_index = source;
    channel->value_type = TELEMETRY_CHANNEL_VALUE_FLOAT;
    channel->flags = TELEMETRY_CHANNEL_FLAG_ENABLED;
    channel->settings.enabled = true;
    strcpy(channel->id, id);
    strcpy(channel->name, id);
}

static void set_write_only_channel(size_t index, const char *id, uint8_t source)
{
    config_channel_definition_t *channel = &g_profile.channels[index];
    *channel = (config_channel_definition_t){0};
    channel->in_use = 1u;
    channel->driver_id = CONFIG_CHANNEL_DRIVER_GPIO_OUTPUT;
    channel->source_index = source;
    channel->value_type = TELEMETRY_CHANNEL_VALUE_BOOLEAN;
    channel->flags = TELEMETRY_CHANNEL_FLAG_ENABLED | TELEMETRY_CHANNEL_FLAG_WRITABLE;
    channel->settings.enabled = true;
    strcpy(channel->id, id);
    strcpy(channel->name, id);
}

int main(void)
{
    telemetry_channel_snapshot_t snapshot = {0};

    assert(channel_manager_init());
    set_channel(0u, "channel.temperature.1", 1u);
    assert(sensor_manager_init());
    assert(g_hardware_source == 1u);
    assert(channel_manager_copy_snapshot_by_id("channel.temperature.1", &snapshot));

    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "candidate-a", 2u); /* mutates the same fake peripheral */
    set_channel(1u, "candidate-b", 3u); /* later lifecycle failure */
    g_fail_start_mask = 1u << 3u;
    ++g_revision;
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }

    assert(g_hardware_source == 1u);
    assert(channel_manager_count() == 1u);
    assert(channel_manager_copy_snapshot_by_id("channel.temperature.1", &snapshot));
    assert(source_of(&snapshot.channel) == 1u);

    /* A double fault cannot be reported as an active known-good runtime: the
     * candidate fails and restoration of the old driver fails too. */
    g_fail_start_mask = (1u << 3u) | (1u << 1u);
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }
    sensor_manager_snapshot_t compatibility = {0};
    sensor_manager_get_snapshot(&compatibility);
    assert(!compatibility.enabled);
    assert(compatibility.quality == SERVICE_QUALITY_BAD);

    /* v0.5.1 T1 regression: adding a write-only channel (no `.read`)
     * alongside the unchanged active one must activate successfully -- the
     * verify gate must not wait for a read that this driver can never
     * produce. Found via live hardware verification: before the fix,
     * activating any write-only channel exhausted the verify retry budget
     * and rolled back the whole transaction, leaving channel_manager_count()
     * unchanged. g_active_bank/g_active_count are still whatever the last
     * successful activation left them (the single "channel.temperature.1"
     * @ source 1 from sensor_manager_init() above) -- both double-fault
     * attempts above failed to replace it. */
    g_fail_start_mask = 0u;
    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "channel.temperature.1", 1u); /* unchanged from the currently-active channel */
    set_write_only_channel(1u, "channel.gpio_output.1", 2u);
    ++g_revision;
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }
    assert(channel_manager_count() == 2u);
    assert(channel_manager_copy_snapshot_by_id("channel.gpio_output.1", &snapshot));
    assert(source_of(&snapshot.channel) == 2u);

    /* v0.5.1 ROADMAP.md:603 regression: a channel whose device never answers
     * start() must still activate, and must land on SERVICE_QUALITY_BAD
     * rather than taking the transaction down with it. Before the fix,
     * sensor_manager_start_candidates() treated every non-OK result as
     * fatal, so a single unfitted chip on the 16-channel industrial seed
     * left the device with no channels at all. */
    g_fail_start_mask = 0u;
    g_timeout_start_mask = 1u << 3u;
    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "channel.temperature.1", 1u); /* unchanged, device present */
    set_channel(1u, "channel.absent.1", 3u);      /* device not fitted */
    ++g_revision;
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }
    assert(channel_manager_count() == 2u);
    assert(channel_manager_copy_snapshot_by_id("channel.absent.1", &snapshot));
    assert(snapshot.channel.runtime.quality == SERVICE_QUALITY_BAD);
    assert(channel_manager_copy_snapshot_by_id("channel.temperature.1", &snapshot));
    assert(snapshot.channel.runtime.quality == SERVICE_QUALITY_GOOD);

    /* Same contract one lifecycle step later: the device answers start() but
     * self_test() finds nothing there. This is the case ROADMAP.md:603 names
     * directly -- an unavailable device must not be reported as a passing
     * self-test, and must not be reported as a broken configuration either. */
    g_timeout_start_mask = 0u;
    g_timeout_self_test_mask = 1u << 2u;
    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "channel.temperature.1", 1u);
    set_channel(1u, "channel.absent.2", 2u);
    ++g_revision;
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }
    assert(channel_manager_count() == 2u);
    assert(channel_manager_copy_snapshot_by_id("channel.absent.2", &snapshot));
    assert(snapshot.channel.runtime.quality == SERVICE_QUALITY_BAD);

    /* The tolerance is narrow on purpose: a device that answers and fails is
     * still a failed activation, and still rolls the whole transaction back
     * -- even when another channel in the same candidate is merely absent.
     * The rollback also re-runs the previous configuration, which contains
     * an absent-hardware channel of its own: restoring it must not be
     * counted as a restore failure. */
    g_fail_self_test_mask = 1u << 3u;  /* answers, fails */
    g_timeout_start_mask = 1u << 1u;   /* absent */
    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "channel.absent.3", 1u);
    set_channel(1u, "channel.broken.1", 3u);
    ++g_revision;
    if (setjmp(g_delay_exit) == 0)
    {
        sensor_manager_task(NULL);
    }
    assert(channel_manager_count() == 2u);
    assert(!channel_manager_copy_snapshot_by_id("channel.broken.1", &snapshot));
    assert(channel_manager_copy_snapshot_by_id("channel.absent.2", &snapshot));

    /* config_service activates a profile on its own stack. The bank must not
     * keep pointers into it: a later rollback registers the same text again. */
    g_fail_self_test_mask = g_timeout_self_test_mask = g_timeout_start_mask = 0u;
    memset(&g_profile, 0, sizeof(g_profile));
    set_channel(0u, "channel.borrowed.1", 1u);
    static device_profile_config_t transaction_profile;
    transaction_profile = g_profile;
    assert(sensor_manager_activate_config(&transaction_profile, ++g_revision));
    memset(&transaction_profile, 0x55, sizeof(transaction_profile));
    set_channel(0u, "channel.broken.2", 3u);
    g_fail_read_mask = 1u << 3u; /* fails after the registry was replaced */
    assert(!sensor_manager_activate_config(&g_profile, g_revision + 1u));
    assert(channel_manager_count() == 1u);
    assert(channel_manager_copy_snapshot_by_id("channel.borrowed.1", &snapshot));
    return 0;
}
