/* COMPUTED=1 without either Modbus adapter: signed apply, polling and both
 * levels of rollback on the real config, registry and scheduler. */
#define RTU_TRANSACTION_TEST
#include "../modbus_rtu/schedule_fixture.h"
#include "services/config_store_service.h"
#include "services/config_validate_service.h"
#include "pico/unique_id.h"

#if FIRMWARE_ENABLE_MODBUS_RTU || FIRMWARE_ENABLE_MODBUS_TCP || !FIRMWARE_ENABLE_COMPUTED_CHANNELS
#error "This suite covers the computed-only build"
#endif

static bool lose_local;
static void on_page(const void *image);
#define CAPTURE_PROGRAM(media) on_page(media)
#include "../config_transaction/simulated_media.h"
#include "computed_runtime.h"
#include "computed_profile.h"

static simulated_media_t medium;
static device_profile_config_t candidate;
static uint32_t floor_value;
static unsigned recorded;

static void on_page(const void *image)
{
    const simulated_media_t *m = image;
    if (lose_local && m->program_count == m->fail_program_number)
    {
        fail_local = true;
        lose_local = false;
    }
}

void *pvPortMalloc(size_t size) { return malloc(size); }
void vPortFree(void *p) { free(p); }
bool ota_boot_window_is_unconfirmed(void) { return false; }
void pico_get_unique_board_id(pico_unique_board_id_t *id) { memset(id, 0, sizeof(*id)); }
bool history_service_clear_channel(const char *id) { assert(id); return true; }
bool alarm_service_clear_channel(const char *id) { assert(id); return true; }
bool ring_record(const char *id, telemetry_channel_value_type_t type, const history_service_value_t *value,
                 service_quality_t quality, uint64_t stamp, uint32_t interval)
{
    assert(id && type == TELEMETRY_CHANNEL_VALUE_DOUBLE && value && quality == SERVICE_QUALITY_GOOD);
    assert(stamp && interval);
    ++recorded;
    return true;
}

static bool advance(uint32_t sequence)
{
    if (sequence <= floor_value)
        return false;
    floor_value = sequence;
    return true;
}

static void check_ids(const char *second)
{
    telemetry_channel_snapshot_t v;
    assert(channel_manager_copy_snapshot_by_index(0, &v) && !strcmp(v.id, "point0"));
    assert(channel_manager_copy_snapshot_by_index(1, &v) && !strcmp(v.id, second));
}

int main(void)
{
    configure(0);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    init_media(&medium);
    config_transaction_storage_t io = storage(&medium);
    config_store_service_init_with_storage(&io);
    assert(config_service_init(&profile) && channel_manager_init() && sensor_manager_init());

    candidate = *config_service_get();
    config_channel_definition_t *c = &candidate.channels[1];
    *c = candidate.channels[0];
    c->driver_id = COMPUTED_DRIVER_ID;
    c->kind = TELEMETRY_CHANNEL_KIND_COMPUTED;
    c->value_type = TELEMETRY_CHANNEL_VALUE_DOUBLE;
    c->flags |= TELEMETRY_CHANNEL_FLAG_HISTORIZED;
    c->settings.publish_period_ms = c->settings.history_interval_ms = 100;
    strcpy(c->id, "derived");
    computed_table_t table = {.records = {{.op=COMPUTED_LINEAR,.arity=1,.a=2,.b=1,.input={"point0"}}}};

    /* A zero interval would silently disable history. It costs no sequence. */
    c->settings.history_interval_ms = 0;
    assert(!config_service_apply_computed(&candidate, &table, 1, advance) && !floor_value);
    c->settings.history_interval_ms = 100;
    assert(config_service_apply_computed(&candidate, &table, 1, advance));
    run(1000);
    assert(snapshot(1).quality == SERVICE_QUALITY_GOOD && snapshot(1).value.f64 == 2.0 * local + 1);
    assert(recorded && recorded == snapshot(1).sample_count);

    /* Promotion fails, the previous graph comes back with its samples. */
    const unsigned pages = (COMPUTED_WIRE_BYTES + 255) / 256 + 2;
    const telemetry_channel_runtime_t before = snapshot(1);
    table.records[0].a = 10;
    medium.fail_program_number = medium.program_count + pages + 1;
    assert(!config_service_apply_computed(&candidate, &table, 2, advance));
    medium.fail_program_number = 0;
    check_ids("derived");
    assert(snapshot(1).sample_count == before.sample_count && snapshot(1).value.f64 == before.value.f64);
    run(300);
    assert(snapshot(1).value.f64 == 2.0 * local + 1);

    /* Promotion fails and so does the restore. Nothing uncommitted may stay
     * published, then SensorTask brings the committed profile back. */
    strcpy(candidate.channels[0].name, "renamed");
    candidate.channels[2] = candidate.channels[1];
    candidate.channels[2].source_index = 1;
    strcpy(candidate.channels[2].id, "second");
    table.records[1] = table.records[0];
    lose_local = true;
    medium.fail_program_number = medium.program_count + pages + 1;
    assert(!config_service_apply_computed(&candidate, &table, 3, advance));
    medium.fail_program_number = 0;
    assert(!lose_local && !fail_local && !channel_manager_count());
    run(300);
    assert(channel_manager_count() == 2);
    check_ids("derived");
    assert(snapshot(1).quality == SERVICE_QUALITY_GOOD && snapshot(1).value.f64 == 2.0 * local + 1);

    assert(config_service_replace_and_save(&profile, true) && channel_manager_count() == 1);
    assert(config_service_apply_computed(&candidate, &table, 4, advance) && channel_manager_count() == 3);
    run(300);
    assert(snapshot(2).value.f64 == 10.0 * local + 1);
    puts("Computed-only apply, polling, rollback and failed restore: PASS");
    return 0;
}
