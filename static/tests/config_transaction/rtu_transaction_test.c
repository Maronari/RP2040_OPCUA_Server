/* Real configuration, storage, driver activation and scheduler on mock Flash/UART. */
#define RTU_TRANSACTION_TEST
#include "../modbus_rtu/schedule_fixture.h"
#include "services/config_store_service.h"
#include "services/config_validate_service.h"
#include "services/config_export_service.h"
#include "services/config_compat.h"
#include "pico/unique_id.h"

static unsigned captured;
static bool capture, unconfirmed, fail_restore;
static unsigned history_clears, alarm_clears;
static void capture_page(const void *image);
#define CAPTURE_PROGRAM(media) capture_page(media)
#include "simulated_media.h"
static simulated_media_t cuts[96], medium;

static void capture_page(const void *image)
{
    const simulated_media_t *m = image;
    if (fail_restore && m->program_count == m->fail_program_number)
    {
        fail_open = 1;
        fail_restore = false;
    }
    if (!capture) return;
    assert(captured < sizeof(cuts) / sizeof(cuts[0]));
    memcpy(&cuts[captured++], image, sizeof(medium));
}

void *pvPortMalloc(size_t size) { return malloc(size); }
void vPortFree(void *p) { free(p); }
bool ota_boot_window_is_unconfirmed(void) { return unconfirmed; }
void pico_get_unique_board_id(pico_unique_board_id_t *id) { memset(id, 0, sizeof(*id)); }
static bool preempt;
bool history_service_clear_channel(const char *id)
{
    assert(id && config_service_transaction_active());
    ++history_clears;
    if (preempt)
    {
        assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_UNAVAILABLE);
        run(1);
    }
    return true;
}
bool alarm_service_clear_channel(const char *id) { assert(id); ++alarm_clears; return true; }

static bool boot(simulated_media_t *m)
{
    config_transaction_storage_t io = storage(m);
    config_store_service_init_with_storage(&io);
    return config_service_init(&profile);
}

static void check_record(unsigned schema)
{
    config_store_record_info_t info;
    assert(config_store_get_active_info(&info));
    assert(info.schema_version == schema);
    assert(info.payload_size == CONFIG_PROFILE_V1_BYTES + (schema == 3 ? 152 : schema == 2 ? 72 : 0));
}

static void metadata_edits(void)
{
    modbus_rtu_status_t before, after;
    assert(sensor_manager_rtu_snapshot(0, &before));
    const unsigned opened = opens;
    assert(config_service_set_timezone_offset_minutes(60));
    run(200);
    assert(config_service_set_asset_id("test-asset"));
    run(200);
    assert(sensor_manager_rtu_snapshot(0, &after));
    assert(opens == opened && after.requests == before.requests && after.age_ms > before.age_ms);
}

static unsigned failed_reads;
bool native_gpio_input_source_is_valid(uint8_t index, uint8_t flags) { return index == 2 && !flags; }
telemetry_driver_result_t native_gpio_input_start(telemetry_channel_t *c) { (void)c; return 0; }
telemetry_driver_result_t native_gpio_input_stop(telemetry_channel_t *c) { (void)c; return 0; }
telemetry_driver_result_t native_gpio_input_read(telemetry_channel_t *c, uint32_t now)
{
    (void)c;
    (void)now;
    ++failed_reads;
    return TELEMETRY_DRIVER_RESULT_HARDWARE_FAILURE;
}

static void check_mixed_rollback(void)
{
    const telemetry_channel_runtime_t before = snapshot(0);
    const device_profile_config_t mixed = *config_service_get_staged();
    assert(before.quality == SERVICE_QUALITY_GOOD && before.sample_count == 1);
    assert(!config_service_replace_and_save(&mixed, true));
    assert(failed_reads == 3 && busy && channel_manager_count() == 2);
    assert(!config_service_transaction_active() && !config_service_get()->channels[2].in_use);
    const telemetry_channel_runtime_t after = snapshot(0);
    assert(after.quality == before.quality && after.sample_count == before.sample_count);
    assert(after.error_count == before.error_count && after.value.f64 == before.value.f64);
    assert(after.last_update_ms == before.last_update_ms);
    assert(after.source_timestamp_unix_us == before.source_timestamp_unix_us);
    modbus_rtu_status_t peer;
    assert(sensor_manager_rtu_snapshot(0, &peer) && peer.has_good && peer.replies == 1);
}

static void check_gpio_defaults(void)
{
    config_channel_definition_t local = {.in_use = true, .driver_id = CONFIG_CHANNEL_DRIVER_GPIO_INPUT,
                                         .source_index = 2};
    local.settings.enabled = true;
    local.settings.sample_period_ms = 1000;
    assert(config_service_stage_set_channel(2, &local));
    assert(config_service_get_staged()->channels[2].value_type == TELEMETRY_CHANNEL_VALUE_BOOLEAN);
    check_mixed_rollback();
    assert(config_service_stage_clear_channel(2));
}

static void slot_edits(void)
{
    config_channel_definition_t c = config_service_get()->channels[0];
    c.flags |= TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED;
    c.settings.enabled = false;
    assert(config_service_stage_set_channel(0, &c));
    c = config_service_get_staged()->channels[0];
    assert(c.flags == (TELEMETRY_CHANNEL_FLAG_HISTORIZED | TELEMETRY_CHANNEL_FLAG_ALARM_ENABLED));
    config_channel_definition_t legacy = c;
    legacy.flags = 0;
    legacy.value_type = 0;
    assert(config_service_stage_set_channel(0, &legacy));
    assert(config_service_get_staged()->channels[0].flags == c.flags);
    c.settings.enabled = true;
    assert(config_service_stage_set_channel(0, &c));
    assert(config_service_get_staged()->channels[0].flags == (c.flags | TELEMETRY_CHANNEL_FLAG_ENABLED));
}

static device_profile_config_t candidate;
static const unsigned pages = (CONFIG_PROFILE_V1_BYTES + 72 + CONFIG_TXN_PAGE_SIZE_BYTES - 1) / CONFIG_TXN_PAGE_SIZE_BYTES + 2;
static uint32_t first_source, second_source, scaled_source;

static void first_activation(void)
{
    configure(1);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    profile.modbus_rtu = map;
    candidate = profile;
    memset(&profile.channels[0], 0, sizeof(profile.channels[0]));
    memset(&profile.modbus_rtu, 0, sizeof(profile.modbus_rtu));
    init_media(&medium);
    assert(boot(&medium));
    check_record(1);
    assert(channel_manager_init() && sensor_manager_init());
    assert(!busy);
    candidate.channels[0].flags = 6;
    assert(!config_service_replace_and_save(&candidate, true) && !busy);
    candidate.channels[0].flags = 3;
    assert(config_service_replace_and_save(&candidate, true));
    check_record(2);
    assert(busy);
    run(200);
    assert(snapshot(0).value.f64 == 1 && snapshot(0).sample_count == 1);
    check_gpio_defaults();
    slot_edits();
    first_source = config_service_history_source("point0");
    assert(first_source && !config_service_history_source("point1"));
}

static void check_backoff_rollback(void)
{
    silent = 1;
    run(2000);
    modbus_rtu_status_t before, after;
    assert(sensor_manager_rtu_snapshot(0, &before) && before.backoff_ms > 100);
    const telemetry_channel_runtime_t saved = snapshot(0);
    medium.fail_program_number = medium.program_count + pages + 1;
    assert(!config_service_replace_and_save(&candidate, true));
    medium.fail_program_number = 0;
    run(100);
    assert(sensor_manager_rtu_snapshot(0, &after) && before.requests == after.requests);
    assert(after.backoff_ms + 100 == before.backoff_ms && after.has_good);
    const telemetry_channel_runtime_t restored = snapshot(0);
    assert(restored.sample_count == saved.sample_count && restored.error_count == saved.error_count);
    assert(restored.last_update_ms == saved.last_update_ms && restored.value.f64 == saved.value.f64);
    silent = 0;
}

static void change_source(void)
{
    candidate = *config_service_get();
    candidate.modbus_rtu.points[0].address = 10;
    unconfirmed = true;
    unsigned writes = medium.program_count;
    assert(!config_service_replace_and_save(&candidate, true) && medium.program_count == writes);
    unconfirmed = false;
    fail_open = 1;
    assert(!config_service_replace_and_save(&candidate, true) && busy);
    assert(!config_service_get()->modbus_rtu.points[0].address);
    assert(!config_service_stage_clear_channel(PLATFORM_CHANNEL_LIMIT));
    assert(!config_service_stage_set_channel(1, &candidate.channels[0]));
    assert(!history_clears && !alarm_clears);
    /* Fail a page during promotion after the candidate has opened the bus. */
    medium.fail_program_number = medium.program_count + pages + 1;
    unsigned opened = opens;
    assert(!config_service_replace_and_save(&candidate, true));
    assert(busy && opens == opened + 2 && !history_clears && !alarm_clears);
    medium.fail_program_number = 0;
    assert(snapshot(0).sample_count == 1 && snapshot(0).value.f64 == 1);
    run(2200);
    assert(snapshot(0).value.f64 == 1);
    modbus_rtu_status_t status;
    assert(sensor_manager_rtu_snapshot(0, &status) && status.replies == 2);
    check_backoff_rollback();
    capture = true;
    assert(config_service_replace_and_save(&candidate, true));
    capture = false;
    assert(captured == 3 * pages);
    assert(history_clears == 1 && alarm_clears == 1);
    run(300);
    assert(snapshot(0).value.f64 == 11);
    assert(sensor_manager_rtu_snapshot(0, &status) && status.replies == 1);
    second_source = config_service_history_source("point0");
    assert(second_source && second_source != first_source);
    candidate.channels[0].settings.scale = 2;
    assert(config_service_replace_and_save(&candidate, true));
    assert(history_clears == 2 && alarm_clears == 2);
    scaled_source = config_service_history_source("point0");
    assert(scaled_source != second_source);
}

static void recover_profile(void)
{
    /* Shutdown the live test bus before reconstructing service state. */
    assert(sensor_manager_activate_config(&profile, 1) && !busy);
    for (unsigned i = 0; i < captured; ++i)
    {
        assert(boot(&cuts[i]));
        check_record(2);
        assert(config_service_history_source("point0") == first_source);
        assert(config_service_get()->modbus_rtu.points[0].address == 0);
    }
    assert(boot(&medium));
    check_record(2);
    assert(sensor_manager_init() && busy);
    run(300);
    assert(snapshot(0).value.f64 == 22);
    assert(config_service_history_source("point0") == scaled_source);
    unconfirmed = true;
    assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_UNAVAILABLE);
    assert(!config_service_transaction_active());
    unconfirmed = false;
    preempt = true;
    /* Explicit recovery selects the preceding mapped profile, then a
     * slot clear releases its last mapping and returns to schema 1. */
    assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_OK);
    preempt = false;
    assert(!config_service_transaction_active());
    assert(config_service_history_source("point0") == second_source);
    assert(busy && config_service_get()->channels[0].settings.scale == 1);
    run(300);
    assert(snapshot(0).value.f64 == 11);
    metadata_edits();
    silent = 1;
    run(1600);
    modbus_rtu_status_t offline;
    assert(sensor_manager_rtu_snapshot(0, &offline) && offline.backoff_ms);
    metadata_edits();
    modbus_rtu_status_t later;
    assert(sensor_manager_rtu_snapshot(0, &later) && later.backoff_ms < offline.backoff_ms);
    assert(later.timeouts == offline.timeouts && later.backoff_ms);
    silent = 0;
    device_profile_config_t slower = *config_service_get();
    slower.channels[0].settings.sample_period_ms = 3000;
    assert(config_service_replace_and_save(&slower, true));
    assert(config_service_history_source("point0") == second_source);
    assert(history_clears == 3 && alarm_clears == 3);
    static char exported[CONFIG_PROFILE_EXPORT_CAPACITY];
    assert(config_export_service_write_running_json(exported, sizeof(exported)));
    const size_t length = strlen(exported);
    assert(config_export_service_write_running_json(exported, length + 1));
    assert(!config_export_service_write_running_json(exported, length));
    assert(config_service_stage_clear_channel(0));
    assert(config_service_apply() && !busy);
    check_record(1);
    assert(boot(&medium) && !config_service_get()->modbus_rtu.baud);
}

static void failed_restore(void)
{
    /* Reuse index zero, then lose the previous driver while undoing a
     * failed promotion. The candidate must not stay published. */
    assert(sensor_manager_init());
    assert(config_service_replace_and_save(&candidate, true) && busy);
    candidate.modbus_rtu.points[0].address = 20;
    medium.fail_program_number = medium.program_count + pages + 1;
    fail_restore = true;
    assert(!config_service_replace_and_save(&candidate, true));
    assert(!fail_restore && !busy && channel_manager_count() == 0);
    medium.fail_program_number = 0;
    assert(boot(&medium) && config_service_get()->modbus_rtu.points[0].address == 10);
    /* A committed incompatible record is evidence, never empty Flash. */
    assert(config_store_save_payload(&candidate, sizeof(candidate), CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY, 99, NULL));
    unsigned writes = medium.program_count;
    assert(!boot(&medium) && medium.program_count == writes);
    unconfirmed = true;
    assert(!boot(&medium) && medium.program_count == writes);
    unconfirmed = false;
    init_media(&medium);
    assert(boot(&medium));
    candidate.modbus_rtu.reserved[1] = 1;
    assert(config_store_save_payload(&candidate, sizeof(candidate), CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY, 2, NULL));
    writes = medium.program_count;
    assert(!boot(&medium) && medium.program_count == writes);
    memset(&candidate.modbus_rtu, 0xff, sizeof(candidate.modbus_rtu));
    bool migrated = true;
    assert(config_compat_decode_versioned(1, (const uint8_t *)&candidate, CONFIG_PROFILE_V1_BYTES,
                                          &candidate, &migrated));
    assert(!migrated && !memcmp(&candidate.modbus_rtu, &profile.modbus_rtu, sizeof(map)));
}

static void accept_saved_slot(void)
{
    /* v0.7.0 bounded only the whole export. Such a record must boot. */
    configure(1);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    candidate = profile;
    candidate.modbus_rtu = map;
    memset(&profile.channels[0], 0, sizeof(profile.channels[0]));
    assert(sensor_manager_activate_config(&profile, 1) && !busy);
    init_media(&medium);
    assert(boot(&medium) && sensor_manager_init());
    config_channel_definition_t *c = &candidate.channels[0];
    memset(c->name, '"', sizeof(c->name) - 1);
    memset(c->unit, '"', sizeof(c->unit) - 1);
    memset(c->id, '"', sizeof(c->id) - 1);
    c->settings.scale = c->settings.offset = c->settings.warning_threshold = -1.2345678901234567e-100;
    c->settings.critical_threshold = 1.2345678901234567e-100;
    c->settings.publish_period_ms = c->settings.history_interval_ms = UINT32_MAX;
    char text[512];
    assert(!config_export_service_write_slot_json(0, c, "modbus_rtu", text, sizeof(text)));
    assert(!config_service_replace_and_save(&candidate, true));
    check_record(1);
    const size_t bytes = CONFIG_PROFILE_V1_BYTES + sizeof(candidate.modbus_rtu);
    assert(config_store_save_payload(&candidate, bytes, CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY, 2, NULL));
    assert(boot(&medium));
    check_record(2);
    assert(!memcmp(config_service_get()->channels[0].id, c->id, sizeof(c->id)));
    assert(config_service_set_asset_id("saved-slot"));
    /* An edited candidate has to meet the new limit. */
    assert(!config_service_stage_set_channel(0, c));
    device_profile_config_t shorter = *config_service_get();
    strcpy(shorter.channels[0].id, "point0");
    strcpy(shorter.channels[0].name, "point0");
    strcpy(shorter.channels[0].unit, "u");
    assert(config_service_replace_and_save(&shorter, true));
    assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_OK);
    assert(!memcmp(config_service_get()->channels[0].id, c->id, sizeof(c->id)));
    assert(sensor_manager_activate_config(&profile, 1) && !busy);
    puts("Saved v0.7.0 slot survives boot and rollback: PASS");
}

#if FIRMWARE_ENABLE_MODBUS_TCP
#include "../modbus_tcp/schedule_transport.h"

static void full_rollback(void)
{
    configure(8);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    profile.modbus_rtu = map;
    profile.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
    profile.modbus_tcp.devices[1] = (mb_device_t){{192,168,10,21},502,255,0};
    for (unsigned i = 0; i < 8; ++i)
    {
        config_channel_definition_t *slot = &profile.channels[8+i];
        *slot = profile.channels[i];
        slot->driver_id = 12;
        snprintf(slot->id, sizeof(slot->id), "tcp%u", i);
        profile.modbus_tcp.points[i] = (mb_mapping_t){i%2,i/4,3,0,1,0,0};
    }
    offline = silent = 0;
    assert(config_service_replace_and_save(&profile, true));
    run(1000);
    telemetry_channel_runtime_t before[16];
    for (unsigned i = 0; i < 16; ++i)
    {
        before[i] = snapshot(i);
        assert(before[i].sample_count && before[i].quality == SERVICE_QUALITY_GOOD);
    }
    candidate = profile;
    candidate.modbus_tcp.devices[1].unit = 7;
    medium.fail_program_number = medium.program_count + pages + 1;
    assert(!config_service_replace_and_save(&candidate, true));
    medium.fail_program_number = 0;
    assert(config_service_get()->modbus_tcp.devices[1].unit == 255);
    for (unsigned i = 0; i < 16; ++i)
    {
        telemetry_channel_runtime_t after = snapshot(i);
        assert(after.last_update_ms == before[i].last_update_ms);
        assert(after.sample_count == before[i].sample_count && after.value.f64 == before[i].value.f64);
    }
    puts("16-slot mixed Flash rollback retained samples and timestamps: PASS");
}

static void tcp_transaction(void)
{
    init_media(&medium);
    assert(boot(&medium));
    assert(sensor_manager_init());
    candidate.channels[0].driver_id = 12;
    memset(&candidate.modbus_rtu, 0, sizeof(candidate.modbus_rtu));
    candidate.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
    candidate.modbus_tcp.points[0] = (mb_mapping_t){100,0,3,0,1,0,0};
    assert(config_service_replace_and_save(&candidate, true));
    check_record(3);
    const uint32_t original = config_service_history_source("point0");
    assert(original && original != first_source);
    candidate.channels[0].settings.sample_period_ms = 4000;
    assert(config_service_replace_and_save(&candidate, true));
    assert(config_service_history_source("point0") == original);
    candidate.modbus_tcp.devices[0].unit = 7;
    captured = 0;
    capture = true;
    assert(config_service_replace_and_save(&candidate, true));
    capture = false;
    assert(config_service_history_source("point0") != original);
    assert(sensor_manager_activate_config(&profile, 1));
    assert(captured > 0);
    for (unsigned i = 0; i < captured; ++i)
    {
        assert(boot(&cuts[i]));
        check_record(3);
        assert(config_service_history_source("point0") == original);
    }
    assert(boot(&medium));
    assert(config_service_history_source("point0") != original);
    assert(sensor_manager_init());
    assert(config_service_stage_clear_channel(0));
    assert(config_service_apply());
    check_record(1);
    printf("TCP source isolation, downgrade and %u power cuts: PASS\n", captured);
}
#endif

int main(void)
{
    first_activation();
    change_source();
    recover_profile();
    failed_restore();
    printf("RTU activation, rollback and %u power cuts: PASS\n", captured);
#if FIRMWARE_ENABLE_MODBUS_TCP
    tcp_transaction();
    full_rollback();
#endif
    accept_saved_slot();
    return 0;
}
