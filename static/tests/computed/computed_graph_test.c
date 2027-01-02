/* Linked with the real config, registry and simulated RTU/TCP transaction fixture. */
#include "computed_graph.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static device_profile_config_t candidate;
static computed_table_t table;
static computed_graph_t graph;
static computed_profile_t request;
static char message[CONFIG_VALIDATE_SERVICE_MESSAGE_MAX_LEN];

static void init(void)
{
    candidate = (device_profile_config_t){.network_mode = NETWORK_MODE_DHCP, .opcua_port = 4840};
    strcpy(candidate.hw_revision, CONFIG_RTU_HW_REVISION);
    table = (computed_table_t){0};
    request = (computed_profile_t){&candidate, &table, COMPUTED_WINDOW_BUDGET, false};
    config_channel_definition_t *c = &candidate.channels[0];
    c->in_use = 1;
    c->driver_id = CONFIG_CHANNEL_DRIVER_INTERNAL_TEMP;
    c->value_type = TELEMETRY_CHANNEL_VALUE_FLOAT;
    c->flags = TELEMETRY_CHANNEL_FLAG_ENABLED;
    c->settings.enabled = true;
    c->settings.sample_period_ms = 1000;
    c->settings.publish_period_ms = 1000;
    c->settings.history_interval_ms = 1000;
    c->settings.scale = 1;
    strcpy(c->id, "P");
    strcpy(c->name, "Physical");
}

static void output(unsigned slot, unsigned k, const char *id, const char *x, const char *y)
{
    config_channel_definition_t *c = &candidate.channels[slot];
    *c = candidate.channels[0];
    c->driver_id = COMPUTED_DRIVER_ID;
    c->source_index = k;
    c->value_type = TELEMETRY_CHANNEL_VALUE_DOUBLE;
    c->kind = TELEMETRY_CHANNEL_KIND_COMPUTED;
    strcpy(c->id, id);
    strcpy(c->name, id);
    computed_record_t *r = &table.records[k];
    *r = (computed_record_t){.op = y ? COMPUTED_DIFFERENCE : COMPUTED_LINEAR, .arity = y ? 2 : 1};
    strcpy(r->input[0], x);
    if (y)
        strcpy(r->input[1], y);
    else
        r->a = 1;
}

static void check(config_validate_service_result_t expected, const char *reason)
{
    const computed_graph_t previous = graph;
    memset(message, 0, sizeof(message));
    const config_validate_service_result_t result =
        config_validate_service_prepare_graph(&request, &graph, message, sizeof(message));
    if (result != expected || !strstr(message, reason))
    {
        fprintf(stderr, "expected %d (%s), got %d (%s)\n", expected, reason, result, message);
        assert(false);
    }
    if (result != CONFIG_VALIDATE_RESULT_OK)
        assert(!memcmp(&previous, &graph, sizeof(graph)));
}

static void valid(void)
{
    check(CONFIG_VALIDATE_RESULT_OK, "valid");
}

static void invalid(const char *reason)
{
    check(CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, reason);
}

static void diamond(void)
{
    init();
    output(1, 3, "Z", "AB", "A");
    output(4, 6, "AB", "B", "B");
    output(8, 2, "A", "B", NULL);
    output(15, 0, "B", "P", NULL);
    valid();
    assert(graph.count == 4 && graph.references == 6);
    assert(graph.routes[0].destination == 4 && graph.routes[0].input[0] == 0);
    assert(graph.routes[1].definition == 2 && graph.routes[2].definition == 6);
    assert(graph.routes[2].input[0] == 4 && graph.routes[2].input[1] == 4);
    assert(graph.routes[3].depth == 3 && graph.routes[3].leaves == 1);
    assert(graph.routes[3].input[0] == 2 && graph.routes[3].input[1] == 3);
    const uint32_t identity = graph.routes[3].identity;
    const config_channel_definition_t tmp = candidate.channels[15];
    candidate.channels[15] = candidate.channels[1];
    candidate.channels[1] = tmp;
    strcpy(candidate.channels[15].name, "renamed");
    request.saved = true;
    valid();
    assert(graph.routes[3].identity == identity && graph.routes[3].destination == 4);
    assert(graph.routes[0].destination == 1);
    table.records[0].a = -1;
    valid();
    assert(graph.routes[3].identity != identity);
    table.records[0].a = 1;
    strcpy(table.records[3].input[0], "A");
    strcpy(table.records[3].input[1], "AB");
    valid();
    assert(graph.routes[3].identity != identity);
}

static void dependencies(void)
{
    init();
    output(1, 7, "Z", "missing", NULL);
    output(2, 0, "A", "A", NULL);
    invalid("slot 1 (Z): missing source");
    request.saved = true;
    invalid("slot 1 (Z): missing source");

    init();
    output(1, 0, "A", "P", NULL);
    output(2, 1, "X", "Y", NULL);
    output(3, 2, "Y", "X", NULL);
    invalid("slot 2 (X): unresolved");
    strcpy(table.records[1].input[0], "X");
    invalid("self reference");
    strcpy(table.records[1].input[0], "unknown");
    invalid("missing source");
    output(2, 1, "X", "A", NULL);
    valid();
    candidate.channels[1].settings.enabled = false;
    candidate.channels[1].flags = 0;
    invalid("disabled source");
    candidate.channels[1].in_use = 0;
    invalid("orphan");
    table.records[0] = (computed_record_t){0};
    invalid("missing source");
    strcpy(candidate.channels[2].id, "P");
    check(CONFIG_VALIDATE_RESULT_DUPLICATE_CHANNEL_ID, "unique");
    init();
    output(1, 0, "A", "P", NULL);
    candidate.channels[0].settings.enabled = false;
    invalid("disabled source");
    candidate.channels[0].settings.enabled = true;
    candidate.channels[0].settings.sample_period_ms = 1u << 30;
    invalid("source period");
    candidate.channels[0].driver_id = 254;
    check(CONFIG_VALIDATE_RESULT_UNKNOWN_DRIVER, "unknown");
    candidate.channels[0].driver_id = CONFIG_CHANNEL_DRIVER_GPIO_INPUT;
    candidate.channels[0].source_index = 2;
    candidate.channels[0].value_type = TELEMETRY_CHANNEL_VALUE_BOOLEAN;
    check(CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE, "non-numeric");
}

static void malformed(void)
{
    init();
    invalid("no computed");
    output(1, 0, "A", "P", NULL);
    computed_record_t *r = &table.records[0];
    r->reserved[4] = 1;
    invalid("reserved");
    r->reserved[4] = 0;
    r->a = NAN;
    invalid("coefficients");
    r->a = 1;
    r->arity = 2;
    invalid("arity");
    r->arity = 1;
    r->op = 11;
    invalid("operation");
    r->op = COMPUTED_LINEAR;
    r->input[1][31] = 1;
    invalid("operand");
    r->input[1][31] = 0;
    memset(r->input[0], 'x', sizeof(r->input[0]));
    invalid("operand");
    *r = (computed_record_t){0};
    invalid("operation");
    output(1, 0, "A", "P", NULL);
    table.records[7].reserved[0] = 1;
    invalid("orphan");
    table.records[7].reserved[0] = 0;
    output(2, 0, "B", "P", NULL);
    invalid("duplicate definition");
    char short_message[5] = {0};
    assert(config_validate_service_prepare_graph(&request, &graph, short_message, 4) ==
           CONFIG_VALIDATE_RESULT_INVALID_CHANNEL);
    assert(!strcmp(short_message, "slo"));
    request.table = NULL;
    invalid("missing graph");
}

static void settings(void)
{
    init();
    output(1, 0, "A", "P", NULL);
    config_channel_definition_t *c = &candidate.channels[1];
    const config_channel_definition_t original = *c;
    c->settings.publish_period_ms = 0;
    invalid("zero publish or history interval");
    *c = original;
    c->flags = 0;
    c->settings.enabled = false;
    c->settings.history_interval_ms = 0;
    invalid("zero publish or history interval");
    *c = original;
    const unsigned periods[] = {0, 99, 101, 60001};
    for (unsigned i = 0; i < 4; ++i)
    {
        c->settings.sample_period_ms = periods[i];
        invalid("period");
    }
    c->settings.sample_period_ms = 100;
    valid();
    c->settings.sample_period_ms = 60000;
    valid();
    c->source_flags = 1;
    invalid("flags");
    *c = original;
    c->source_index = 8;
    invalid("index");
    *c = original;
    c->settings.scale = 0;
    invalid("scale");
    *c = original;
    c->settings.offset = -0.0;
    invalid("offset");
    *c = original;
    c->flags |= TELEMETRY_CHANNEL_FLAG_WRITABLE;
    invalid("read-only");
    c->flags = 0x81;
    invalid("flags");
    c->flags = 0;
    invalid("enabled");
    *c = original;
    c->kind = TELEMETRY_CHANNEL_KIND_ANALOG;
    invalid("kind");
    *c = original;
    c->settings.alarm_hysteresis = -1;
    invalid("alarm");
    *c = original;
    c->value_type = TELEMETRY_CHANNEL_VALUE_FLOAT;
    check(CONFIG_VALIDATE_RESULT_UNSUPPORTED_VALUE_TYPE, "Double");
    *c = original;
    memset(c->id, 'x', sizeof(c->id));
    invalid("text");
}

static void limits(void)
{
    init();
    for (unsigned i = 0; i < 8; ++i)
    {
        char id[2] = {(char)('A' + i), 0};
        const char *source = i ? candidate.channels[i].id : "P";
        output(i + 1, i, id, source, source);
    }
    valid();
    assert(graph.count == 8 && graph.references == 16 && graph.routes[7].depth == 8);
    output(9, 0, "Z", "P", "P");
    check(CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "too many");
    for (unsigned i = 0; i < 8; ++i)
    {
        char id[2] = {(char)('A' + i), 0};
        output(i + 1, i, id, "P", NULL);
        table.records[i].op = COMPUTED_RMS;
        table.records[i].window = 16;
        table.records[i].a = 0;
    }
    candidate.channels[9].in_use = 0;
    valid();
    assert(graph.window_samples == 128 && graph.routes[7].offset == 112);
    request.available_samples = 127;
    check(CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "pool exhausted");
    request.available_samples = 128;
    for (unsigned i = 1; i <= 8; ++i)
    {
        candidate.channels[i].settings.enabled = false;
        candidate.channels[i].flags = 0;
    }
    request.available_samples = 0;
    valid();
    assert(!graph.count && !graph.window_samples && graph.reserved_samples == 128);
    ++table.records[7].window;
    check(CONFIG_VALIDATE_RESULT_RESOURCE_CONFLICT, "window budget");
    table.records[7].window = 33;
    invalid("window");
    table.records[7].window = 1;
    invalid("window");
}

static void mixed_sources(void)
{
    init();
    output(1, 0, "D", "point0", "tcp");
    candidate.channels[3] = config_service_get()->channels[0];
    candidate.modbus_rtu = config_service_get()->modbus_rtu;
    candidate.channels[5] = candidate.channels[3];
    candidate.channels[5].driver_id = CONFIG_CHANNEL_DRIVER_MODBUS_TCP;
    strcpy(candidate.channels[5].id, "tcp");
    candidate.modbus_tcp.devices[0] = (mb_device_t){{192,168,10,20},502,255,0};
    candidate.modbus_tcp.points[0] = (mb_mapping_t){0,0,3,0,1,0,0};
    valid();
    assert(graph.routes[0].leaves == 12);
    const uint32_t identity = graph.routes[0].identity;
    candidate.modbus_tcp.points[0].address++;
    valid();
    assert(graph.routes[0].identity != identity);
    candidate.modbus_tcp.points[0].address--;
    candidate.modbus_rtu.points[0].slave++;
    valid();
    assert(graph.routes[0].identity != identity);
    candidate.modbus_rtu.points[0].slave = 0;
    check(CONFIG_VALIDATE_RESULT_INVALID_CHANNEL, "RTU");
}

static void exhaustive(void)
{
    init();
    const char *ids[] = {"A", "B", "C", "D", "P"};
    for (unsigned i = 0; i < 4; ++i)
        output(i + 1, i, ids[i], "P", "P");
    unsigned accepted = 0;
    for (unsigned code = 0; code < 390625; ++code)
    {
        unsigned digits = code;
        for (int j = 7; j >= 0; --j, digits /= 5)
            strcpy(table.records[j/2].input[j%2], ids[digits % 5]);
        const int expected = getchar();
        assert(expected == '0' || expected == '1');
        const config_validate_service_result_t result =
            config_validate_service_prepare_graph(&request, &graph, NULL, 0);
        assert(result == (expected == '1' ? CONFIG_VALIDATE_RESULT_OK : CONFIG_VALIDATE_RESULT_INVALID_CHANNEL));
        if (result != CONFIG_VALIDATE_RESULT_OK)
            continue;
        ++accepted;
        unsigned available = 1;
        assert(graph.count == 4);
        for (unsigned i = 0; i < 4; ++i)
        {
            const computed_route_t *r = &graph.routes[i];
            assert(available & (1u << r->input[0]));
            assert(available & (1u << r->input[1]));
            available |= 1u << r->destination;
        }
        assert(available == 31);
    }
    assert(accepted == 5941 && getchar() == EOF);
    puts("390625 graph decisions match graphlib, all 5941 accepted orders valid");
}

void test_computed_profiles(void)
{
    diamond();
    dependencies();
    malformed();
    settings();
    limits();
    mixed_sources();
    exhaustive();
    assert(driver_catalog_get_by_id(COMPUTED_DRIVER_ID));
    assert(!config_service_stage_set_channel(1, &candidate.channels[1]));
    assert(!config_service_replace_and_save(&candidate, true));
    assert(config_validate_service_validate_saved(&candidate) == CONFIG_VALIDATE_RESULT_UNKNOWN_DRIVER);
}

#include "computed_runtime.h"

static computed_bank_t *bank;
static unsigned observed;

static void observe(size_t i, const telemetry_channel_t *c)
{
    assert(i && c->runtime.quality == SERVICE_QUALITY_GOOD && c->driver == &computed_driver);
    ++observed;
}

static void inject(unsigned i, float value, uint64_t utc, uint32_t tick, service_quality_t quality)
{
    channel_manager_driver_operation_t op;
    assert(channel_manager_acquire_driver_operation(i, &op));
    telemetry_channel_runtime_t *r = &op.snapshot.channel.runtime;
    if (quality == SERVICE_QUALITY_GOOD)
    {
        r->value.f32 = value;
        r->last_update_ms = tick;
        r->source_timestamp_unix_us = utc;
        ++r->sample_count;
    }
    r->quality = quality;
    assert(channel_manager_publish_driver_operation(&op));
    channel_manager_release_driver_operation(&op);
}

static telemetry_channel_runtime_t result_at(unsigned i)
{
    telemetry_channel_snapshot_t copy;
    assert(channel_manager_copy_snapshot_by_index(i, &copy));
    return copy.channel.runtime;
}

static void pass(uint32_t now)
{
    assert(channel_manager_capture_computed(bank, now));
    computed_evaluate_frame(bank, now);
    assert(channel_manager_commit_computed(bank, now, observe));
}

static void timeline(void)
{
    inject(0, 3, 900, 100, SERVICE_QUALITY_GOOD);
    inject(1, 4, 800, 100, SERVICE_QUALITY_GOOD);
    pass(100);
    assert(result_at(2).value.f64 == 7 && result_at(3).value.f64 == 3);
    assert(result_at(3).source_timestamp_unix_us == 800 && observed == 2);
    assert(result_at(4).quality == SERVICE_QUALITY_BAD && !result_at(4).sample_count);
    pass(200);
    assert(observed == 2 && computed_wait_ms(bank, 200) == 100);
    inject(0, 10, 901, 250, SERVICE_QUALITY_GOOD);
    inject(0, 3, 900, 300, SERVICE_QUALITY_GOOD);
    pass(300);
    assert(observed == 5 && result_at(4).value.f64 == 3);
    inject(1, 0, 0, 400, SERVICE_QUALITY_BAD);
    pass(400);
    assert(result_at(3).quality == SERVICE_QUALITY_BAD && result_at(3).value.f64 == 3);
    assert(result_at(3).sample_count == 2 && result_at(2).quality == SERVICE_QUALITY_GOOD);
    inject(1, 5, 0, 500, SERVICE_QUALITY_GOOD);
    pass(500);
    assert(result_at(3).value.f64 == 2 && !result_at(3).source_timestamp_unix_us);
    inject(0, 0, 0, 501, SERVICE_QUALITY_UNCERTAIN);
    pass(501);
    assert(result_at(4).quality == SERVICE_QUALITY_UNCERTAIN);
    inject(0, 7, UINT64_MAX, 600, SERVICE_QUALITY_GOOD);
    pass(600);
    assert(result_at(3).source_timestamp_unix_us == UINT64_MAX);
    assert(result_at(4).sample_count == 1 && result_at(4).quality == SERVICE_QUALITY_BAD);
}

static void boundaries(void)
{
    inject(0, 5, 100, 700, SERVICE_QUALITY_GOOD);
    assert(channel_manager_capture_computed(bank, 700));
    inject(0, 9, 50, 701, SERVICE_QUALITY_GOOD);
    computed_evaluate_frame(bank, 700);
    assert(channel_manager_commit_computed(bank, 700, observe));
    assert(result_at(4).value.f64 == 6 && result_at(2).value.f64 == 11);
    pass(800);
    assert(result_at(4).value.f64 == 7 && result_at(2).value.f64 == 19);
    channel_manager_driver_operation_t busy;
    assert(channel_manager_acquire_driver_operation(2, &busy));
    inject(0, 11, 40, 900, SERVICE_QUALITY_GOOD);
    pass(900);
    assert(result_at(3).quality == SERVICE_QUALITY_BAD && result_at(4).value.f64 == 10);
    const unsigned count = result_at(4).sample_count;
    channel_manager_release_driver_operation(&busy);
    pass(1000);
    assert(result_at(3).value.f64 == 18 && result_at(4).sample_count == count);
    inject(0, 13, 30, 1100, SERVICE_QUALITY_GOOD);
    assert(channel_manager_capture_computed(bank, 1100));
    computed_evaluate_frame(bank, 1100);
    ++bank->revision;
    assert(!channel_manager_commit_computed(bank, 1100, observe));
    --bank->revision;
    assert(result_at(4).sample_count == count);
    pass(1100);
    assert(result_at(4).value.f64 == 12 && result_at(4).sample_count == count + 1);
    pass(2500);
    assert(result_at(3).quality == SERVICE_QUALITY_BAD && result_at(4).quality == SERVICE_QUALITY_GOOD);
    pass(3100);
    assert(result_at(4).quality == SERVICE_QUALITY_BAD);
}

/* A loss seen between deadlines, or while the output was leased, still ends
 * the held result. An output that was merely busy keeps it. */
static void held_results(void)
{
    inject(0, 1, 60, 3200, SERVICE_QUALITY_GOOD);
    inject(1, 1, 60, 3200, SERVICE_QUALITY_GOOD);
    pass(3200);
    assert(result_at(2).value.f64 == 3 && result_at(3).value.f64 == 2);
    inject(0, 0, 0, 0, SERVICE_QUALITY_BAD);
    inject(0, 2, 70, 3240, SERVICE_QUALITY_GOOD);
    pass(3250);
    assert(result_at(2).quality == SERVICE_QUALITY_BAD && result_at(2).value.f64 == 3);
    assert(result_at(3).quality == SERVICE_QUALITY_BAD);
    pass(3300);
    assert(result_at(2).quality == SERVICE_QUALITY_GOOD && result_at(2).value.f64 == 5);
    assert(result_at(3).quality == SERVICE_QUALITY_GOOD && result_at(3).value.f64 == 4);

    channel_manager_driver_operation_t busy;
    assert(channel_manager_acquire_driver_operation(2, &busy));
    inject(0, 0, 0, 0, SERVICE_QUALITY_BAD);
    pass(3330);
    channel_manager_release_driver_operation(&busy);
    inject(0, 4, 80, 3340, SERVICE_QUALITY_GOOD);
    pass(3350);
    assert(result_at(2).quality == SERVICE_QUALITY_BAD && result_at(3).quality == SERVICE_QUALITY_BAD);
    pass(3400);
    assert(result_at(2).quality == SERVICE_QUALITY_GOOD && result_at(2).value.f64 == 9);
    assert(result_at(3).quality == SERVICE_QUALITY_GOOD && result_at(3).value.f64 == 8);

    assert(channel_manager_acquire_driver_operation(2, &busy));
    pass(3430);
    channel_manager_release_driver_operation(&busy);
    pass(3450);
    assert(result_at(2).quality == SERVICE_QUALITY_GOOD && result_at(3).quality == SERVICE_QUALITY_GOOD);
    inject(1, 2, 90, 3490, SERVICE_QUALITY_GOOD);
    pass(3500);
    assert(result_at(3).quality == SERVICE_QUALITY_GOOD && result_at(3).value.f64 == 7);
}

static void start_bank(unsigned count, unsigned inputs)
{
    assert(computed_bank_create(&request, config_service_get_acquisition_revision(), &bank));
    assert(channel_manager_reset());
    for (unsigned i = 0; i < count; ++i)
    {
        const config_channel_definition_t *c = &candidate.channels[i];
        telemetry_channel_t ch = {.metadata = {.id = c->id, .name = c->name, .value_type = c->value_type,
                                                .flags = c->flags}, .settings = c->settings,
                                  .driver = i >= inputs ? &computed_driver : NULL};
        assert(channel_manager_register(&ch, NULL));
    }
    channel_manager_bind_computed(bank);
}

static void stop_bank(void)
{
    channel_manager_bind_computed(NULL);
    computed_bank_destroy(bank);
}

/* T0 section 2: the tuple at a discontinuity is consumed, not a baseline. */
static void rate_discontinuity(void)
{
    init();
    output(1, 0, "R", "P", NULL);
    table.records[0].op = COMPUTED_RATE;
    table.records[0].a = 0;
    candidate.channels[1].settings.sample_period_ms = 100;
    start_bank(2, 1);
    inject(0, 1, 1, 1000, SERVICE_QUALITY_GOOD);
    pass(1000);
    inject(0, 3, 2, 1100, SERVICE_QUALITY_GOOD);
    pass(1100);
    assert(result_at(1).quality == SERVICE_QUALITY_GOOD && result_at(1).value.f64 == 20);
    inject(0, 5, 3, 500, SERVICE_QUALITY_GOOD);
    pass(500);
    assert(result_at(1).quality == SERVICE_QUALITY_BAD);
    inject(0, 7, 4, 600, SERVICE_QUALITY_GOOD);
    pass(600);
    assert(result_at(1).quality == SERVICE_QUALITY_BAD);
    inject(0, 10, 5, 700, SERVICE_QUALITY_GOOD);
    pass(700);
    assert(result_at(1).quality == SERVICE_QUALITY_GOOD && result_at(1).value.f64 == 30);
    /* The same discontinuity while the output is leased. */
    channel_manager_driver_operation_t busy;
    assert(channel_manager_acquire_driver_operation(1, &busy));
    inject(0, 11, 6, 300, SERVICE_QUALITY_GOOD);
    pass(300);
    channel_manager_release_driver_operation(&busy);
    pass(350);
    assert(result_at(1).quality == SERVICE_QUALITY_BAD);
    inject(0, 12, 7, 400, SERVICE_QUALITY_GOOD);
    pass(450);
    assert(result_at(1).quality == SERVICE_QUALITY_BAD);
    inject(0, 16, 8, 500, SERVICE_QUALITY_GOOD);
    pass(550);
    assert(result_at(1).quality == SERVICE_QUALITY_GOOD && result_at(1).value.f64 == 40);
    stop_bank();
}

void test_computed_runtime(void)
{
    init();
    candidate.channels[1] = candidate.channels[0];
    strcpy(candidate.channels[1].id, "B");
    output(2, 0, "L", "P", NULL);
    table.records[0].a = 2;
    table.records[0].b = 1;
    output(3, 1, "S", "L", "B");
    output(4, 2, "W", "P", NULL);
    table.records[2].op = COMPUTED_MOVING_AVERAGE;
    table.records[2].a = 0;
    table.records[2].window = 2;
    for (unsigned i = 2; i < 5; ++i)
        candidate.channels[i].settings.sample_period_ms = 100;
    start_bank(5, 2);
    telemetry_channel_value_t write = {.f64 = 123};
    assert(channel_manager_write_value("L", TELEMETRY_CHANNEL_VALUE_DOUBLE, &write, NULL) ==
           CHANNEL_MANAGER_WRITE_RESULT_READ_ONLY);
    timeline();
    boundaries();
    held_results();
    channel_manager_driver_operation_t last;
    assert(channel_manager_acquire_driver_operation(0, &last));
    last.snapshot.channel.runtime.sample_count = UINT32_MAX;
    last.snapshot.channel.runtime.last_update_ms = UINT32_MAX - 100;
    last.snapshot.channel.runtime.quality = SERVICE_QUALITY_GOOD;
    assert(channel_manager_publish_driver_operation(&last));
    channel_manager_release_driver_operation(&last);
    pass(UINT32_MAX - 100);
    inject(0, 17, 0, 1, SERVICE_QUALITY_GOOD);
    pass(1);
    assert(result_at(0).sample_count == 0 && result_at(2).value.f64 == 35);
    assert(result_at(2).last_update_ms == 1 && result_at(2).source_timestamp_unix_us == 0);
    inject(0, 20, 1, 101, SERVICE_QUALITY_GOOD);
    assert(channel_manager_capture_computed(bank, 101));
    computed_evaluate_frame(bank, 101);
    bank->overrun = true;
    assert(!channel_manager_commit_computed(bank, 101, observe));
    assert(result_at(2).quality == SERVICE_QUALITY_BAD && result_at(2).value.f64 == 35);
    pass(201);
    assert(result_at(2).value.f64 == 41);
    stop_bank();
    rate_discontinuity();
    puts("Computed publication, generation, recovery, fan-out and expiry: PASS");
}
