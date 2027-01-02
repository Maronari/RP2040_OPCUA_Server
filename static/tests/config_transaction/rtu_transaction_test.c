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
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    if (!strcmp(id, "derived"))
        (void)ring_clear(id);
#endif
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

#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
#include "computed_runtime.h"
#include "computed_profile.h"
void test_computed_profiles(void);
void check_computed_writer(void);

static void mixed_graph(void)
{
    configure(1);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    profile.modbus_rtu = map;
    profile.channels[1].settings.sample_period_ms = 500;
    profile.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
    profile.modbus_tcp.devices[1] = (mb_device_t){{192,168,10,21},502,255,0};
    for (unsigned i = 0; i < 4; ++i)
    {
        config_channel_definition_t *slot = &profile.channels[2+i];
        *slot = profile.channels[0];
        slot->driver_id = 12;
        slot->source_index = i;
        snprintf(slot->id, sizeof(slot->id), "tcp%u", i);
        profile.modbus_tcp.points[i] = (mb_mapping_t){i%2,i/2,3,0,1,0,0};
    }
    computed_table_t table = {.records = {
        {.op=COMPUTED_SUM,.arity=2,.input={"point0","tcp0"}},
        {.op=COMPUTED_SUM,.arity=2,.input={"point1","tcp2"}},
        {.op=COMPUTED_LINEAR,.arity=1,.a=2,.input={"point1"}}}};
    for (unsigned i = 0; i < 3; ++i)
    {
        config_channel_definition_t *c = &profile.channels[6+i];
        *c = profile.channels[0];
        c->driver_id = COMPUTED_DRIVER_ID;
        c->source_index = i;
        c->kind = TELEMETRY_CHANNEL_KIND_COMPUTED;
        c->settings.sample_period_ms = 100;
        c->settings.publish_period_ms = c->settings.history_interval_ms = 100;
        snprintf(c->id, sizeof(c->id), "C%u", i);
    }
    computed_profile_t request = {&profile, &table, 128, false};
    const uint32_t revision = config_service_get_acquisition_revision();
    offline = 2;
    silent = 0;
    fail_alloc = true;
    assert(!sensor_manager_activate_graph(&request, revision));
    fail_alloc = false;
    assert(sensor_manager_activate_graph(&request, revision));
    const unsigned before = local;
    run(451);
    assert(snapshot(6).quality == SERVICE_QUALITY_GOOD && snapshot(6).value.f64 == 8);
    assert(snapshot(6).sample_count == 1 && snapshot(7).quality == SERVICE_QUALITY_BAD);
    assert(snapshot(8).sample_count == 1 && snapshot(8).value.f64 == 2 * local);
    assert(local == before + 1);
    offline = 0;
    run(8500);
    assert(snapshot(7).quality == SERVICE_QUALITY_GOOD);
    assert(snapshot(7).value.f64 == snapshot(1).value.f32 + 7);
    configure(0);
    assert(sensor_manager_activate_config(&profile, revision));
    puts("Mixed computed, local, TCP and RTU deadlines and isolation: PASS");
}

static uint32_t floor_value;

static bool advance(uint32_t sequence)
{
    if (sequence <= floor_value)
        return false;
    floor_value = sequence;
    return true;
}

static char document[CONFIG_PROFILE_EXPORT_CAPACITY];

static void check_codec(computed_table_t table)
{

    static uint8_t bytes[COMPUTED_WIRE_BYTES];
    static device_profile_config_t parsed;
    computed_table_t decoded;
    assert(computed_profile_encode(&candidate, &table, bytes, sizeof(bytes)));
    assert(bytes[5768] == COMPUTED_MOVING_AVERAGE && bytes[5770] == 2);
    assert(computed_profile_decode(bytes, sizeof(bytes), &parsed, &decoded));
    assert(!memcmp(&decoded, &table, sizeof(table)));
    assert(!computed_profile_decode(bytes, sizeof(bytes)-1, &parsed, &decoded));
    assert(!computed_profile_decode(bytes, sizeof(bytes)+1, &parsed, &decoded));
    bytes[offsetof(device_profile_config_t, channels[1].settings.enabled)] = 2;
    assert(!computed_profile_decode(bytes, sizeof(bytes), &parsed, &decoded));
    assert(computed_profile_encode(&candidate, &table, bytes, sizeof(bytes)));
    bytes[offsetof(device_profile_config_t, enable_mqtt_pubsub)] = 255;
    assert(!computed_profile_decode(bytes, sizeof(bytes), &parsed, &decoded));
    assert(computed_profile_encode(&candidate, &table, bytes, sizeof(bytes)));
    bytes[5771] = 1;
    assert(!computed_profile_decode(bytes, sizeof(bytes), &parsed, &decoded));
    assert(computed_profile_export(&candidate, &table, document, sizeof(document)));
    assert(strstr(document, "\"schemaVersion\":4") && strstr(document, "\"computed\":["));
    const size_t json_length = strlen(document);
    assert(!computed_profile_export(&candidate, &table, document, json_length));
    assert(computed_profile_export(&candidate, &table, document, json_length + 1));
    char message[128];
    int status = computed_profile_parse((uint8_t *)document, strlen(document), &parsed, &decoded, message, sizeof(message));
    if (status != CONFIG_VALIDATE_RESULT_OK) fprintf(stderr, "schema 4 parse: %d %s\n", status, message);
    assert(status == CONFIG_VALIDATE_RESULT_OK && !memcmp(&table, &decoded, sizeof(table)));
}

static void check_allocations(const computed_table_t *table, uint32_t sequence)
{
    const unsigned live = allocations, writes = medium.program_count;
    const uint32_t revision = config_service_get_running_revision(), floor = floor_value;
    for (unsigned n = 1; n <= 3; ++n)
    {
        fail_nth = n;
        assert(!config_service_apply_computed(&candidate, table, sequence, advance));
        assert(!fail_nth && live == allocations && medium.program_count == writes);
        assert(floor_value == floor && revision == config_service_get_running_revision());
        assert(!config_service_transaction_active());
    }
}

#if FIRMWARE_ENABLE_MODBUS_RTU && FIRMWARE_ENABLE_MODBUS_TCP
/* The first graph with a transport needs adapter storage as well. Running
 * out of it must not spend the signed sequence or touch Flash. */
static void check_transport_reservation(const computed_table_t *table)
{
    const device_profile_config_t saved = candidate;
    run(20); /* SensorTask returns adapter storage left by earlier cases. */
    const unsigned live = allocations, writes = medium.program_count;
    const uint32_t floor = floor_value;
    /* Case 13 has both, so RTU is already reserved when TCP is refused. */
    for (unsigned driver = 11; driver <= 13; ++driver)
    {
        config_channel_definition_t *c = &candidate.channels[2];
        *c = candidate.channels[1];
        c->driver_id = driver == 11 ? 11 : 12;
        c->source_index = 0;
        c->kind = 0;
        c->settings.sample_period_ms = 2000;
        strcpy(c->id, "remote");
        if (driver == 13)
        {
            candidate.channels[3] = *c;
            candidate.channels[3].driver_id = 11;
            strcpy(candidate.channels[3].id, "bus");
        }
        if (driver != 12)
        {
            candidate.modbus_rtu = map;
            candidate.modbus_rtu.points[0] = (modbus_rtu_mapping_t){.slave=1,.function=3,.width=1};
        }
        if (driver != 11)
        {
            candidate.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
            candidate.modbus_tcp.points[0] = (mb_mapping_t){100,0,3,0,1,0,0};
        }
        fail_nth = driver == 13 ? 5 : 4; /* wire, table, bank, then the adapters */
        assert(!config_service_apply_computed(&candidate, table, floor + 1, advance));
        assert(!fail_nth && allocations == live + (driver == 13) && medium.program_count == writes);
        assert(floor_value == floor && !config_service_transaction_active());
        candidate = saved;
        run(20);
        assert(allocations == live);
    }
}
#endif

static void check_ring(size_t count)
{
    history_service_channel_sample_t samples[8];
    uint32_t generation;
    bool more, busy_read;
    assert(history_service_read_channel_samples("derived", 0, 0, false, 8, 0, samples, 8,
                                                &generation, &more, &busy_read) == count);
    assert(!more && !busy_read);
    for (size_t i = 0; i < count; ++i)
    {
        assert(samples[i].value_type == TELEMETRY_CHANNEL_VALUE_DOUBLE);
        assert(samples[i].quality == SERVICE_QUALITY_GOOD);
        if (i) assert(samples[i-1].source_timestamp_unix_us < samples[i].source_timestamp_unix_us);
    }
    if (count)
    {
        assert(samples[count-1].value.f64 == snapshot(1).value.f64);
        assert(samples[count-1].source_timestamp_unix_us == snapshot(1).source_timestamp_unix_us);
    }
}

static uint32_t forced_identity;
uint32_t test_source_identity(const device_profile_config_t *p, unsigned slot,
                              const computed_record_t *record, const uint32_t inputs[2])
{
    if (forced_identity && record)
        return forced_identity;
    return config_service_computed_identity(p, slot, record, inputs);
}

static void check_reindex(computed_table_t table)
{
    run(301);
    check_ring(3);
    const uint32_t identity = config_service_history_source("derived");
    const unsigned clears = history_clears;
    table.records[7] = table.records[0];
    table.records[0] = (computed_record_t){0};
    candidate.channels[1].source_index = 7;
    assert(config_service_apply_computed(&candidate, &table, floor_value + 1, advance));
    assert(config_service_history_source("derived") == identity && clears == history_clears);
    history_service_channel_sample_t first;
    uint32_t generation;
    bool more, busy_read;
    assert(history_service_read_channel_samples("derived", 0, 0, false, 1, 0, &first, 1,
                                                &generation, &more, &busy_read) == 1);
    assert(more && !busy_read);
    forced_identity = identity;
    candidate.channels[0].settings.sample_period_ms = 200;
    const unsigned writes = medium.program_count;
    const uint32_t floor = floor_value;
    assert(!config_service_apply_computed(&candidate, &table, floor + 1, advance));
    assert(writes == medium.program_count && floor == floor_value && clears == history_clears);
    forced_identity = 0;
    candidate.channels[0].settings.sample_period_ms = 100;
    candidate.channels[1].source_index = 0;
}

static void check_promotion_cuts(computed_table_t table, uint32_t id)
{
    captured = 0;
    capture = true;
    assert(config_service_apply_computed(&candidate, &table, 3, advance));
    capture = false;
    check_ring(0);
    assert(captured == 3 * ((COMPUTED_WIRE_BYTES + 255)/256 + 2));
    const uint32_t replacement = config_service_history_source("derived");
    assert(replacement && replacement != id);
    for (unsigned i = 0; i < captured; ++i)
    {
        assert(boot(&cuts[i]));
        const uint32_t restored = config_service_history_source("derived");
        assert(restored == id || restored == replacement);
        const computed_table_t *stored = config_service_definitions(config_service_get());
        assert(stored && stored->records[0].window == (restored == id ? 2 : 3));
    }
    assert(boot(&medium) && sensor_manager_init());
    assert(config_service_history_source("derived") == replacement);
    printf("Schema 4 promotion, %u simulated cuts: PASS\n", captured);
    assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_OK);
    assert(config_service_history_source("derived") == id);
}

static void check_boot_faults(void)
{
    const unsigned writes = medium.program_count;
    for (unsigned n = 1; n <= 2; ++n)
    {
        fail_nth = n;
        assert(!boot(&medium) && !fail_nth);
        assert(writes == medium.program_count);
    }
    assert(boot(&medium) && sensor_manager_init());
}

static void check_legacy_rejection(void)
{
    /* A legacy prefix must never convey ownership of the schema-4 sidecar. */
    memset(candidate.channels[4].description, 0x55, sizeof(candidate.channels[4].description) - 1);
    assert(config_store_save_payload(&candidate, CONFIG_PROFILE_V1_BYTES,
                                     CONFIG_STORE_PAYLOAD_FORMAT_RAW_BINARY, 1, NULL));
    const unsigned writes = medium.program_count;
    assert(!boot(&medium));
    assert(!boot(&medium));
    assert(writes == medium.program_count);
    init_media(&medium);
    assert(boot(&medium) && sensor_manager_init());
}

static void check_idle_graph(const computed_table_t *table)
{
    config_channel_definition_t *c = &candidate.channels[1];
    const uint32_t flags = c->flags;
    const unsigned before = allocations;
    c->settings.enabled = false;
    c->flags &= ~TELEMETRY_CHANNEL_FLAG_ENABLED;
    const computed_profile_t request = {&candidate, table, COMPUTED_WINDOW_BUDGET, false};
    computed_bank_t *bank = NULL;
    fail_nth = 1;
    assert(computed_bank_create(&request, config_service_get_acquisition_revision(), &bank));
    assert(!bank && fail_nth == 1 && allocations == before);
    fail_nth = 0;
    c->settings.enabled = true;
    c->flags = flags;
}

static void schema_four(void)
{
    configure(0);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    init_media(&medium);
    assert(boot(&medium) && sensor_manager_init());
    candidate = *config_service_get();
    config_channel_definition_t *c = &candidate.channels[1];
    *c = candidate.channels[0];
    c->driver_id = COMPUTED_DRIVER_ID;
    c->kind = TELEMETRY_CHANNEL_KIND_COMPUTED;
    c->value_type = TELEMETRY_CHANNEL_VALUE_DOUBLE;
    strcpy(c->id, "derived");
    computed_table_t table = {.records = {
        {.op=COMPUTED_MOVING_AVERAGE,.arity=1,.window=2,.input={"point0"}}}};
    c->flags |= TELEMETRY_CHANNEL_FLAG_HISTORIZED;
    c->settings.history_interval_ms = 100;
    c->settings.publish_period_ms = 750;
    assert(history_service_init());
    check_idle_graph(&table);
    check_codec(table);
    assert(!config_service_apply_computed(&candidate, &table, 0, advance));
    check_allocations(&table, 1);
#if FIRMWARE_ENABLE_MODBUS_RTU && FIRMWARE_ENABLE_MODBUS_TCP
    check_transport_reservation(&table);
#endif
    unconfirmed = true;
    assert(!config_service_apply_computed(&candidate, &table, 1, advance) && !floor_value);
    unconfirmed = false;
    channel_manager_driver_operation_t busy_input;
    assert(channel_manager_acquire_driver_operation(0, &busy_input));
    assert(!config_service_apply_computed(&candidate, &table, 1, advance) && !floor_value);
    channel_manager_release_driver_operation(&busy_input);
    assert(config_service_apply_computed(&candidate, &table, 1, advance));
    assert(!config_service_apply_computed(&candidate, &table, 1, advance));
    config_store_record_info_t info;
    assert(config_store_get_active_info(&info) && info.schema_version == 4 && info.payload_size == 6472);
    fail_nth = 1;
    run(1);
    check_ring(0);
    run(300);
    check_ring(3);
    assert(fail_nth == 1);
    fail_nth = 0;
    check_computed_writer();
    assert(snapshot(1).sample_count == 3 && snapshot(1).value.f64 == local - 0.5);
    assert(config_export_service_write_running_json(document, sizeof(document)));
    const uint32_t id = config_service_history_source("derived");
    assert(id);
    check_boot_faults();
    assert(config_service_history_source("derived") == id && !snapshot(1).sample_count);
    run(101);
    assert(snapshot(1).sample_count == 1);
    check_allocations(&table, 2);
    check_ring(4);
    table.records[0].window = 3;
    const unsigned pages = (6472 + 255)/256 + 2;
    medium.fail_program_number = medium.program_count + pages + 1;
    assert(!config_service_apply_computed(&candidate, &table, 2, advance));
    medium.fail_program_number = 0;
    assert(snapshot(1).sample_count == 1 && config_service_history_source("derived") == id);
    run(1);
    assert(snapshot(1).sample_count == 1);
    check_ring(4);
    check_promotion_cuts(table, id);
    assert(config_service_set_asset_id("test-device"));
    assert(config_store_get_active_info(&info) && info.schema_version == 4);
    assert(!config_service_stage_clear_channel(0));
    assert(config_service_save() && config_service_apply());
    assert(config_store_get_active_info(&info) && info.schema_version == 4);
    assert(config_service_replace_and_save(&profile, true));
    check_record(1);
    assert(config_service_rollback_running_to_last_known_good() == CONFIG_SERVICE_ROLLBACK_OK);
    assert(config_service_history_source("derived") == id);
    assert(config_service_replace_and_save(&profile, true));
    const unsigned baseline = allocations;
    assert(config_service_apply_computed(&candidate, &table, floor_value + 1, advance));
    table.records[0].window = 2;
    assert(config_service_apply_computed(&candidate, &table, floor_value + 1, advance));
    check_reindex(table);
    assert(config_service_replace_and_save(&profile, true));
    for (unsigned i = 0; i < 32; ++i)
    {
        assert(config_service_apply_computed(&candidate, &table, floor_value + 1, advance));
        assert(!snapshot(1).sample_count);
        assert(config_service_replace_and_save(&profile, true));
        assert(allocations == baseline);
    }
    check_legacy_rejection();
    puts("Schema 4 JSON, media, allocation, floor, reboot and promotion: PASS");
}

static void check_graph_isolation(void)
{
    const device_profile_config_t running = *config_service_get();
    const device_profile_config_t staged = *config_service_get_staged();
    const uint32_t revision = config_service_get_running_revision();
    const uint32_t staged_revision = config_service_get_staged_revision();
    const unsigned saved_histories = histories, clears = history_clears, alarms = alarm_clears;
    const unsigned saved_allocations = allocations;
    static simulated_media_t before;
    before = medium;
    telemetry_channel_runtime_t samples[2] = {snapshot(0), snapshot(1)};
    test_computed_profiles();
    assert(channel_manager_count() == 2 && !config_service_transaction_active());
    for (unsigned i = 0; i < 2; ++i)
    {
        const telemetry_channel_runtime_t current = snapshot(i);
        assert(!memcmp(&samples[i], &current, sizeof(current)));
    }
    assert(config_service_get_running_revision() == revision);
    assert(config_service_get_staged_revision() == staged_revision);
    assert(!memcmp(&running, config_service_get(), sizeof(running)));
    assert(!memcmp(&staged, config_service_get_staged(), sizeof(staged)));
    assert(!memcmp(&before, &medium, sizeof(medium)));
    assert(histories == saved_histories && history_clears == clears && alarm_clears == alarms);
    assert(allocations == saved_allocations);
}
#endif

int main(void)
{
    first_activation();
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    check_graph_isolation();
#endif
    change_source();
    recover_profile();
    failed_restore();
    printf("RTU activation, rollback and %u power cuts: PASS\n", captured);
#if FIRMWARE_ENABLE_MODBUS_TCP
    tcp_transaction();
    full_rollback();
#endif
    accept_saved_slot();
#if FIRMWARE_ENABLE_COMPUTED_CHANNELS
    extern void test_computed_runtime(void);
    mixed_graph();
    schema_four();
    test_computed_runtime();
#endif
    return 0;
}
