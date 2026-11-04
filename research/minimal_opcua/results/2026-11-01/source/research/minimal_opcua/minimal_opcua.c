/*
 * Isolated RP2350B OPC UA Read benchmark firmware.
 *
 * Ownership boundary: this target owns only a static UInt32 in internal SRAM,
 * the two FreeRTOS tasks below and one W5500 driver instance.  It intentionally
 * does not link the production app, services, industrial model, OTA or drivers
 * other than the existing W5500 MACRAW/lwIP transport.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"
#include "drivers/w5x00_ethernet_driver.h"
#include "hardware/clocks.h"
#include "hardware/spi.h"
#include "lwip_psram_heap.h"
#include "open62541.h"
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "psram_allocator.h"
#include "ua_port_alloc.h"

#define MINIMAL_OPCUA_PORT 4840u
#define MINIMAL_NETWORK_STACK_WORDS 2048u
#define MINIMAL_UA_STACK_WORDS 16384u
#define MINIMAL_INIT_STACK_WORDS 2048u
#define MINIMAL_TASK_PRIORITY 2u
#define MINIMAL_MAX_SESSIONS 4u
#define MINIMAL_MAX_SECURE_CHANNELS 4u
#define MINIMAL_APPLICATION_URI "urn:rp2350b:minimal-opcua-rtt-benchmark"

/* Deliberately non-const BSS: on this board that is internal SRAM, not flash
 * nor external PSRAM.  It is immutable in this benchmark, but remains RAM. */
static UA_UInt32 g_benchmark_value;
static w5x00_ethernet_driver_t g_network;

static StaticTask_t g_network_tcb;
static StaticTask_t g_ua_tcb;
static StaticTask_t g_init_tcb;
static StackType_t g_network_stack[MINIMAL_NETWORK_STACK_WORDS];
static StackType_t g_ua_stack[MINIMAL_UA_STACK_WORDS];
static StackType_t g_init_stack[MINIMAL_INIT_STACK_WORDS];
static TaskHandle_t g_network_task;
static TaskHandle_t g_ua_task;

static void minimal_fault(const char *reason)
{
    printf("[MINIMAL] fatal: %s\n", reason);
    fflush(stdout);
    for (;;)
    {
        tight_loop_contents();
    }
}

/* The callback has no driver, service, SPI, clock or allocator call.  The
 * returned scalar is a borrowed reference to the static internal-SRAM cell;
 * NODELETE tells open62541 not to free it after serialising the Read result. */
static UA_StatusCode benchmark_value_read(UA_Server *server,
                                          const UA_NodeId *session_id,
                                          void *session_context,
                                          const UA_NodeId *node_id,
                                          void *node_context,
                                          UA_Boolean include_source_timestamp,
                                          const UA_NumericRange *range,
                                          UA_DataValue *value)
{
    (void)server;
    (void)session_id;
    (void)session_context;
    (void)node_id;
    (void)node_context;
    (void)include_source_timestamp;

    if (range != NULL)
    {
        value->hasStatus = true;
        value->status = UA_STATUSCODE_BADINDEXRANGENODATA;
        return UA_STATUSCODE_BADINDEXRANGENODATA;
    }

    UA_Variant_setScalar(&value->value, &g_benchmark_value,
                         &UA_TYPES[UA_TYPES_UINT32]);
    value->value.storageType = UA_VARIANT_DATA_NODELETE;
    value->hasValue = true;
    return UA_STATUSCODE_GOOD;
}

static UA_StatusCode add_benchmark_nodes(UA_Server *server)
{
    const UA_UInt16 namespace_index = UA_Server_addNamespace(server,
                                                               MINIMAL_APPLICATION_URI);
    UA_ObjectAttributes object_attr = UA_ObjectAttributes_default;
    UA_VariableAttributes value_attr = UA_VariableAttributes_default;
    UA_CallbackValueSource source = {0};
    UA_StatusCode status;

    /* The first application namespace is deterministically ns=1 in this
     * minimal configuration.  Reject any unexpected generated configuration
     * rather than silently publishing a different benchmark NodeId. */
    if (namespace_index != 1u)
    {
        return UA_STATUSCODE_BADUNEXPECTEDERROR;
    }

    object_attr.displayName = UA_LOCALIZEDTEXT("en-US", "Benchmark");
    status = UA_Server_addObjectNode(
        server, UA_NODEID_STRING(1, "Benchmark"),
        UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER),
        UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
        UA_QUALIFIEDNAME(1, "Benchmark"),
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEOBJECTTYPE), object_attr, NULL, NULL);
    if (status != UA_STATUSCODE_GOOD)
    {
        return status;
    }

    value_attr.displayName = UA_LOCALIZEDTEXT("en-US", "Value");
    value_attr.description = UA_LOCALIZEDTEXT("en-US",
                                               "Internal SRAM UInt32 Read benchmark value");
    value_attr.accessLevel = UA_ACCESSLEVELMASK_READ;
    value_attr.userAccessLevel = UA_ACCESSLEVELMASK_READ;
    value_attr.dataType = UA_TYPES[UA_TYPES_UINT32].typeId;
    value_attr.valueRank = UA_VALUERANK_SCALAR;
    source.read = benchmark_value_read;
    return UA_Server_addCallbackValueSourceVariableNode(
        server, UA_NODEID_STRING(1, "Benchmark.Value"),
        UA_NODEID_STRING(1, "Benchmark"),
        UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
        UA_QUALIFIEDNAME(1, "Value"),
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), value_attr,
        source, NULL, NULL);
}

static void print_resource_snapshot(const char *phase)
{
    psram_allocator_stats_t psram_stats = {0};
    const bool psram_available = psram_allocator_get_stats(&psram_stats);

    printf("[MINIMAL] resources phase=%s core_count=1 cpu_hz=%lu "
           "heap_free=%lu heap_min=%lu psram_available=%u psram_used=%lu psram_peak=%lu\n",
           phase,
           (unsigned long)clock_get_hz(clk_sys),
           (unsigned long)xPortGetFreeHeapSize(),
           (unsigned long)xPortGetMinimumEverFreeHeapSize(),
           psram_available ? 1u : 0u,
           (unsigned long)psram_stats.used_bytes,
           (unsigned long)psram_stats.peak_used_bytes);
    if (g_network.initialized)
        printf("[MINIMAL] spi0_hz=%lu\n", (unsigned long)spi_get_baudrate(spi0));
    else
        printf("[MINIMAL] spi0_hz=unavailable (not initialized)\n");
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED && g_network_task && g_ua_task)
    {
    printf("[MINIMAL] stacks phase=%s heap_reserved_bytes=%lu "
           "self_free_min_bytes=%lu network_free_min_bytes=%lu ua_free_min_bytes=%lu "
           "value_address=0x%08lx\n", phase,
           (unsigned long)configTOTAL_HEAP_SIZE,
           (unsigned long)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)),
           g_network_task ? (unsigned long)(uxTaskGetStackHighWaterMark(g_network_task) * sizeof(StackType_t)) : 0ul,
           g_ua_task ? (unsigned long)(uxTaskGetStackHighWaterMark(g_ua_task) * sizeof(StackType_t)) : 0ul,
           (unsigned long)(uintptr_t)&g_benchmark_value);
    }
    fflush(stdout);
}

static void network_task(void *argument)
{
    TickType_t next_wake = xTaskGetTickCount();
    (void)argument;

    for (;;)
    {
        w5x00_ethernet_driver_poll(&g_network);
        /* 1 ms = the configured FreeRTOS tick.  This is cadence control for
         * bounded MACRAW RX draining, not an arbitrary protocol delay. */
        vTaskDelayUntil(&next_wake, 1u);
    }
}

static void ua_task(void *argument)
{
    UA_ServerConfig config = {0};
    UA_Server *server;
    UA_StatusCode status;
    (void)argument;
    const UA_String application_uri = UA_STRING(MINIMAL_APPLICATION_URI);
    const UA_String firmware_version = UA_STRING(MINIMAL_FIRMWARE_VERSION);

    UA_mallocSingleton = ua_port_malloc;
    UA_callocSingleton = ua_port_calloc;
    UA_reallocSingleton = ua_port_realloc;
    UA_freeSingleton = ua_port_free;

    status = UA_ServerConfig_setMinimalCustomBuffer(&config, MINIMAL_OPCUA_PORT,
                                                    NULL, 0u, 0u);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[MINIMAL] UA config failed: 0x%08lx\n", (unsigned long)status);
        UA_ServerConfig_clear(&config);
        vTaskDelete(NULL);
    }
    /* open62541 reserves namespace 1 for applicationUri.  Set it before the
     * server exists, then add the identical URI below to obtain stable ns=1. */
    UA_String_clear(&config.applicationDescription.applicationUri);
    status = UA_String_copy(&application_uri,
                            &config.applicationDescription.applicationUri);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[MINIMAL] application URI allocation failed: 0x%08lx\n",
               (unsigned long)status);
        UA_ServerConfig_clear(&config);
        vTaskDelete(NULL);
    }
    config.maxSessions = MINIMAL_MAX_SESSIONS;
    config.maxSecureChannels = MINIMAL_MAX_SECURE_CHANNELS;
    UA_String_clear(&config.buildInfo.softwareVersion);
    if (UA_String_copy(&firmware_version, &config.buildInfo.softwareVersion) != UA_STATUSCODE_GOOD)
    {
        UA_ServerConfig_clear(&config);
        minimal_fault("version allocation");
    }

    printf("[MINIMAL] creating open62541 server\n");
    fflush(stdout);
    server = UA_Server_newWithConfig(&config);
    if (server == NULL)
    {
        printf("[MINIMAL] UA server allocation failed\n");
        vTaskDelete(NULL);
    }
    status = add_benchmark_nodes(server);
    if (status != UA_STATUSCODE_GOOD)
    {
        printf("[MINIMAL] benchmark model failed: 0x%08lx\n", (unsigned long)status);
        UA_Server_delete(server);
        vTaskDelete(NULL);
    }

    status = UA_Server_run_startup(server);
    if (status != UA_STATUSCODE_GOOD)
    {
        UA_Server_delete(server);
        minimal_fault("OPC UA startup");
    }
    printf("[MINIMAL] OPC UA ready endpoint=opc.tcp://<dhcp-address>:4840/ "
           "security=None node=ns=1;s=Benchmark.Value sessions=%u channels=%u\n",
           MINIMAL_MAX_SESSIONS, MINIMAL_MAX_SECURE_CHANNELS);
    print_resource_snapshot("server-ready");
    for (;;)
    {
        (void)UA_Server_run_iterate(server, false);
        /* Never sleep the network task behind an open62541 polling loop. */
        vTaskDelay(1u);
    }
}

static void init_task(void *argument)
{
    static const uint8_t mac[6] = {0x00u, 0x08u, 0xdcu, 0x12u, 0x34u, 0x56u};
    (void)argument;

    if (!w5x00_ethernet_driver_init(&g_network, mac))
    {
        minimal_fault("W5500/lwIP initialization");
    }
    if (!w5x00_ethernet_driver_start_dhcp(&g_network))
    {
        minimal_fault("DHCP start");
    }

    g_network_task = xTaskCreateStatic(network_task, "Network", MINIMAL_NETWORK_STACK_WORDS,
                                        NULL, MINIMAL_TASK_PRIORITY, g_network_stack,
                                        &g_network_tcb);
    g_ua_task = xTaskCreateStatic(ua_task, "OPCUA", MINIMAL_UA_STACK_WORDS, NULL,
                                  MINIMAL_TASK_PRIORITY, g_ua_stack, &g_ua_tcb);
    if (g_network_task == NULL || g_ua_task == NULL)
    {
        minimal_fault("static task creation");
    }
    print_resource_snapshot("tasks-created");
    vTaskDelete(NULL);
}

int main(void)
{
    TaskHandle_t init_task_handle;

    stdio_init_all();
    /* Bounded boot-only console attachment; excluded from all RTT windows. */
    const absolute_time_t console_deadline = make_timeout_time_ms(2000);
    while (!stdio_usb_connected() && !time_reached(console_deadline))
        sleep_ms(10);
    printf("[MINIMAL] console ready; initializing memory\n");
    fflush(stdout);
    if (!psram_allocator_init() || !lwip_psram_heap_init())
    {
        minimal_fault("PSRAM allocator/lwIP arena");
    }
    printf("[MINIMAL] RP2350B minimal OPC UA Read benchmark boot\n");
    print_resource_snapshot("boot");

    init_task_handle = xTaskCreateStatic(init_task, "Init", MINIMAL_INIT_STACK_WORDS,
                                          NULL, MINIMAL_TASK_PRIORITY, g_init_stack,
                                          &g_init_tcb);
    if (init_task_handle == NULL)
    {
        minimal_fault("init task creation");
    }
    vTaskStartScheduler();
    minimal_fault("scheduler returned");
}

void app_assert_handler(const char *file, unsigned line)
{
    printf("[MINIMAL] assert %s:%u\n", file != NULL ? file : "?", line);
    minimal_fault("FreeRTOS assertion");
}

void vApplicationMallocFailedHook(void)
{
    minimal_fault("FreeRTOS heap allocation");
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *task_name)
{
    (void)task;
    printf("[MINIMAL] stack overflow %s\n", task_name != NULL ? task_name : "?");
    minimal_fault("FreeRTOS stack");
}

void vApplicationGetIdleTaskMemory(StaticTask_t **task_buffer,
                                   StackType_t **stack_buffer,
                                   configSTACK_DEPTH_TYPE *stack_size)
{
    static StaticTask_t idle_tcb;
    static StackType_t idle_stack[configMINIMAL_STACK_SIZE];
    *task_buffer = &idle_tcb;
    *stack_buffer = idle_stack;
    *stack_size = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t **task_buffer,
                                    StackType_t **stack_buffer,
                                    configSTACK_DEPTH_TYPE *stack_size)
{
    static StaticTask_t timer_tcb;
    static StackType_t timer_stack[configTIMER_TASK_STACK_DEPTH];
    *task_buffer = &timer_tcb;
    *stack_buffer = timer_stack;
    *stack_size = configTIMER_TASK_STACK_DEPTH;
}
