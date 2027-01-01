/* TCP=1 with RTU=0: schema 3 decoding, storage, activation and polling. */
#define RTU_TRANSACTION_TEST
#include "../modbus_rtu/schedule_fixture.h"
#include "services/config_compat.h"
#include "services/config_store_service.h"
#include "services/config_validate_service.h"
#include "pico/unique_id.h"
#include "../config_transaction/simulated_media.h"
#include "schedule_transport.h"

#if FIRMWARE_ENABLE_MODBUS_RTU || !FIRMWARE_ENABLE_MODBUS_TCP
#error "This suite covers the TCP-only build"
#endif

static simulated_media_t medium;
static device_profile_config_t candidate, decoded;

void *pvPortMalloc(size_t size) { return malloc(size); }
void vPortFree(void *p) { free(p); }
bool ota_boot_window_is_unconfirmed(void) { return false; }
void pico_get_unique_board_id(pico_unique_board_id_t *id) { memset(id, 0, sizeof(*id)); }
bool history_service_clear_channel(const char *id) { assert(id); return true; }
bool alarm_service_clear_channel(const char *id) { assert(id); return true; }

static bool boot(void)
{
    config_transaction_storage_t io = storage(&medium);
    config_store_service_init_with_storage(&io);
    return config_service_init(&profile);
}

static void check_record(unsigned schema)
{
    config_store_record_info_t info;
    assert(config_store_get_active_info(&info) && info.schema_version == schema);
    assert(info.payload_size == CONFIG_PROFILE_V1_BYTES + (schema == 3 ? 152 : 0));
}

static void prepare(void)
{
    configure(0);
    profile.opcua_port = 4840;
    profile.network_mode = NETWORK_MODE_DHCP;
    strcpy(profile.hw_revision, CONFIG_RTU_HW_REVISION);
    candidate = profile;
    candidate.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
    for (unsigned i = 0; i < 2; ++i)
    {
        config_channel_definition_t *c = &candidate.channels[1+i];
        *c = profile.channels[0];
        c->driver_id = 12;
        c->source_index = i;
        c->value_type = TELEMETRY_CHANNEL_VALUE_DOUBLE;
        c->settings.sample_period_ms = 2000;
        c->flags = TELEMETRY_CHANNEL_FLAG_ENABLED | TELEMETRY_CHANNEL_FLAG_HISTORIZED;
        snprintf(c->id, sizeof(c->id), "tcp%u", i);
        candidate.modbus_tcp.points[i] = (mb_mapping_t){i,0,3,0,1,0,0};
    }
}

static void decode(void)
{
    static uint8_t raw[sizeof(device_profile_config_t)];
    bool migrated = true;
    memcpy(raw, &candidate, sizeof(raw));
    assert(config_compat_schema_version_is_supported(3) && !config_compat_schema_version_is_supported(2));
    assert(config_compat_decode_versioned(3, raw, sizeof(raw), &decoded, &migrated) && !migrated);
    assert(!memcmp(&decoded, &candidate, sizeof(decoded)));
    assert(!config_compat_decode_versioned(3, raw, sizeof(raw) - 1, &decoded, NULL));
    assert(!config_compat_decode_versioned(2, raw, CONFIG_PROFILE_V1_BYTES + 72, &decoded, NULL));
    /* This image cannot serve an RTU table, so any trace of one is refused. */
    for (unsigned i = 0; i < 72; ++i)
    {
        raw[CONFIG_PROFILE_V1_BYTES + i] = 1;
        assert(!config_compat_decode_versioned(3, raw, sizeof(raw), &decoded, NULL));
        raw[CONFIG_PROFILE_V1_BYTES + i] = 0;
    }
}

static void activate(void)
{
    init_media(&medium);
    assert(boot());
    check_record(1);
    assert(channel_manager_init() && sensor_manager_init());
    device_profile_config_t bad = candidate;
    bad.channels[1].driver_id = 11;
    assert(!config_service_replace_and_save(&bad, true));
    bad = candidate;
    bad.modbus_tcp.points[0].endpoint = 1;
    assert(!config_service_replace_and_save(&bad, true));
    check_record(1);
    offline = 0;
    assert(config_service_replace_and_save(&candidate, true));
    check_record(3);
    run(300);
    assert(snapshot(1).quality == SERVICE_QUALITY_GOOD && snapshot(1).value.f64 == 7);
    assert(snapshot(2).quality == SERVICE_QUALITY_GOOD && snapshot(2).value.f64 == 8);
    assert(local && histories == 2 && !opens);
    /* Restart from Flash, then remove the last TCP point. */
    assert(sensor_manager_activate_config(&profile, 1));
    run(100);
    assert(boot());
    check_record(3);
    assert(sensor_manager_init());
    run(300);
    assert(snapshot(1).quality == SERVICE_QUALITY_GOOD);
    assert(config_service_replace_and_save(&profile, true));
    check_record(1);
    run(100);
    assert(channel_manager_count() == 1 && allocations == 1);
}

int main(void)
{
    prepare();
    decode();
    activate();
    puts("TCP-only schema 3 decode, activation, polling and restart: PASS");
    return 0;
}
