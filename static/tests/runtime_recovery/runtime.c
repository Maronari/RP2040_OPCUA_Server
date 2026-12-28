#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "services/network_manager.h"
#include "services/mqtt_recovery.h"

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(n) (n)
typedef struct { int network_mode; } device_profile_config_t;
static device_profile_config_t profile;
static const device_profile_config_t *config_service_get(void) { return &profile; }
enum { DHCP_STATE_OFF, DHCP_STATE_INIT, DHCP_STATE_SELECTING, DHCP_STATE_REQUESTING,
       DHCP_STATE_BOUND, DHCP_STATE_RENEWING, DHCP_STATE_REBINDING, DHCP_STATE_REBOOTING,
       DHCP_STATE_CHECKING, DHCP_STATE_INFORMING, DHCP_STATE_PERMANENT,
       DHCP_STATE_RELEASING, DHCP_STATE_BACKING_OFF };
struct dhcp { uint8_t state; };
static struct dhcp lease, *dhcp_fixture;
static bool locked, carrier;
static unsigned attempts, polls;
#define LOCK_TCPIP_CORE() do { assert(!locked); locked = true; } while (0)
#define UNLOCK_TCPIP_CORE() do { assert(locked); locked = false; } while (0)
#define taskENTER_CRITICAL() assert(!locked)
#define taskEXIT_CRITICAL() assert(!locked)
#define netif_dhcp_data(n) (assert(locked), dhcp_fixture)
#define dhcp_supplied_address(n) (dhcp_fixture && dhcp_fixture->state >= DHCP_STATE_BOUND && dhcp_fixture->state <= DHCP_STATE_REBINDING)
#define netif_ip4_addr(n) (&(n)->ip_addr)
#define netif_ip4_netmask(n) netif_ip4_addr(n)
#define netif_ip4_gw(n) netif_ip4_addr(n)
#define ip4addr_ntoa_r(a,b,c) snprintf(b,c,"10.0.0.%u",(a)->addr)
typedef struct {
    struct netif netif;
    uint8_t mac[6];
    uint32_t rx_packets, rx_errors, input_errors;
} w5x00_ethernet_driver_t;
static void w5x00_ethernet_driver_refresh_link(w5x00_ethernet_driver_t *d)
{ assert(!locked); d->netif.link_up = carrier; ++polls; }
static bool w5x00_ethernet_driver_is_link_up(w5x00_ethernet_driver_t *d)
{ assert(locked); return d->netif.link_up; }
static bool w5x00_ethernet_driver_has_ipv4(w5x00_ethernet_driver_t *d)
{ assert(locked); return d->netif.ip_addr.addr != 0; }
static bool w5x00_ethernet_driver_start_dhcp(w5x00_ethernet_driver_t *d)
{ assert(!locked && d->netif.link_up); ++attempts; return false; }
#include "network.inc"

static void test_network(void)
{
    TickType_t start = UINT32_MAX - 100, phy = start, dhcp = start;
    g_initialized = true;
    g_driver.netif.ip_addr.addr = 1;
    network_manager_update_status();
    assert(g_status.quality == SERVICE_QUALITY_BAD && !g_status.has_ipv4);
    carrier = true;
    for (unsigned i = 1; i <= 1000; ++i)
    {
        network_manager_recover(start + 10*i, &phy, &dhcp);
        network_manager_update_status();
        assert(attempts == i / 500 && polls == i / 25);
    }
    assert(g_status.quality == SERVICE_QUALITY_UNCERTAIN);
    dhcp_fixture = &lease;
    lease.state = DHCP_STATE_SELECTING;
    network_manager_recover(start + 15000, &phy, &dhcp);
    assert(attempts == 2);
    for (unsigned i = 0; i < 50; ++i)
    {
        lease.state = DHCP_STATE_BOUND;
        network_manager_update_status();
        assert(g_status.has_ipv4 && g_status.quality == SERVICE_QUALITY_GOOD);
        lease.state = DHCP_STATE_REBOOTING;
        network_manager_update_status();
        assert(!g_status.has_ipv4 && !strcmp(g_status.ipv4_address,"0.0.0.0"));
        lease.state = DHCP_STATE_RENEWING;
        network_manager_update_status();
        assert(g_status.has_ipv4);
        carrier = false;
        start += 20000;
        network_manager_recover(start, &phy, &dhcp);
        network_manager_update_status();
        assert(g_status.quality == SERVICE_QUALITY_BAD && !g_status.has_ipv4);
        carrier = true;
        network_manager_recover(start + 250, &phy, &dhcp);
        network_manager_update_status();
        assert(g_status.reconnect_count == i + 2);
    }
    lease.state = DHCP_STATE_OFF;
    network_manager_recover(start + 5000, &phy, &dhcp);
    assert(attempts == 3);
    profile.network_mode = NETWORK_MODE_STATIC;
    network_manager_update_status();
    network_manager_recover(start + 10000, &phy, &dhcp);
    assert(attempts == 3 && g_status.has_ipv4);
}

typedef unsigned UA_StatusCode;
typedef struct { unsigned live, enables, stops; bool fail; } UA_Server;
#define UA_STATUSCODE_GOOD 0u
#define UA_StatusCode_name(x) "stub"
#define log_opcua_heap(x) ((void)0)
#define ua_port_alloc_log_stats(x) ((void)0)
static struct { bool configured, active, failed; } g_model_pubsub;
static unsigned UA_Server_enableAllPubSubComponents(UA_Server *s)
{ assert(!s->live); ++s->live; ++s->enables; return s->fail; }
static void UA_Server_disableAllPubSubComponents(UA_Server *s)
{ assert(s->live); --s->live; ++s->stops; }
#define UA_ENABLE_HISTORIZING
#define HISTORY_SERVICE_MAX_RETURN_COUNT 16u
#define MODEL_MAINTENANCE_EXPORT_PAYLOAD_CAPACITY 128u
typedef int history_service_channel_sample_t;
static char *g_model_maintenance_export_payload;
static int *g_model_history_read_sample_buffer;
static bool ready;
static unsigned allocations;
static bool psram_allocator_is_ready(void) { return ready; }
static void *psram_malloc(size_t size)
{
    static int arena[64];
    ++allocations;
    if (allocations == 2) return NULL;
    return size == 128 ? arena : arena + 32;
}
#include "mqtt.inc"

static void test_mqtt(void)
{
    assert(!model_prepare_optional_buffers() && !allocations);
    ready = true;
    assert(!model_prepare_optional_buffers() && allocations == 2);
    assert(g_model_maintenance_export_payload && !g_model_history_read_sample_buffer);
    assert(model_prepare_optional_buffers() && model_prepare_optional_buffers() && allocations == 3);
    mqtt_recovery_t retry = {0};
    UA_Server server = {.fail = true};
    uint32_t now = UINT32_MAX - 100;
    model_poll_mqtt(&server, &retry, now, true);
    assert(!server.enables);
    g_model_pubsub.configured = true;
    model_poll_mqtt(&server, &retry, now, false);
    assert(!server.enables);
    for (unsigned i = 0; i < 64; ++i)
    {
        model_poll_mqtt(&server, &retry, now, true);
        assert(!server.live && !g_model_pubsub.active && server.stops == i+1);
        assert(retry.delay == (i >= 5 ? 60000u : 2000u << i));
        now += retry.delay;
        model_poll_mqtt(&server, &retry, now - 1, true);
        assert(server.enables == i+1);
    }
    server.fail = false;
    model_poll_mqtt(&server, &retry, now, true);
    assert(server.live && g_model_pubsub.active);
    g_model_pubsub.failed = true;
    model_poll_mqtt(&server, &retry, ++now, true);
    assert(!server.live && retry.delay == 60000);
    now += 60000;
    model_poll_mqtt(&server, &retry, now, true);
    model_poll_mqtt(&server, &retry, now + 60000, false);
    assert(!server.live && retry.delay == 2000);
    model_poll_mqtt(&server, &retry, now + 62000, true);
    assert(server.live && server.enables == server.stops + 1);
}

typedef bool UA_Boolean;
typedef struct channel { bool sessions, closing; struct channel *next; } UA_SecureChannel;
typedef struct { unsigned currentChannelCount, maxSecureChannels; } counters;
typedef struct { UA_SecureChannel *channels; counters statistics, limits; } UA_BinaryProtocolManager;
#define TAILQ_FOREACH(c,h,e) for ((c) = *(h); (c); (c) = (c)->next)
#define UA_LOG_INFO_CHANNEL(...) ((void)0)
#define UA_STATUSCODE_BADOUTOFMEMORY 1
#define UA_SecureChannel_shutdown(c,reason) do { assert(!(c)->sessions); (c)->closing = true; } while (0)
#include "admission.inc"

/* The EventLoop may deliver TCP close before a queued topic close. */
#include <stdlib.h>
enum { UA_CONNECTIONSTATE_OPENING, UA_CONNECTIONSTATE_ESTABLISHED, UA_CONNECTIONSTATE_CLOSING };
typedef struct { int key, value; } UA_KeyValuePair;
typedef struct { unsigned count; UA_KeyValuePair *pairs; } UA_KeyValueMap;
typedef struct {
    int tcpConnectionState;
    struct { bool mq; } client;
    struct { int cm; } *mcm;
    bool topicConnections;
} MQTTBrokerConnection;
typedef struct {
    MQTTBrokerConnection *brokerConnection;
    bool subscribe;
    int topicConnectionState, topicConnectionId;
    struct { char *data; } topic;
    void *application, *context;
    void (*callback)(int *, int, void *, void **, int, UA_KeyValueMap *, int);
    struct { void (*callback)(void *, void *); } dc;
} MQTTTopicConnection;
static unsigned notifications, frees, shutdowns, probes;
#define UA_LOG_INFO(...) ((void)0)
#define UA_QUALIFIEDNAME(...) 0
#define UA_Variant_setScalar(...) ((void)0)
#define UA_BYTESTRING_NULL 0
#define UA_String_clear(t) free((t)->data)
#define UA_free(t) do { ++frees; free(t); } while (0)
#define LIST_REMOVE(t,n) ((t)->brokerConnection->topicConnections = false)
#define LIST_EMPTY(h) (!*(h))
#define mqtt_unsubscribe(...) assert(false)
#define MQTT_OK 1
static int fake_send(void *client) { assert(client); return MQTT_OK; }
#define __mqtt_send fake_send
#define mqtt_mq_find(m,t,p) (*(m))
#define mqtt_ping(c) (++probes, (c)->mq = true, MQTT_OK)
#define shutdownBrokerConnection(b) do { ++shutdowns; (b)->tcpConnectionState = UA_CONNECTIONSTATE_CLOSING; } while (0)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "topics.inc"
#pragma GCC diagnostic pop

static void closed(int *cm, int id, void *app, void **context, int state, UA_KeyValueMap *map, int msg)
{
    assert(cm && !id && !app && !*context && state == UA_CONNECTIONSTATE_CLOSING);
    assert(map->count == 2 && !msg);
    ++notifications;
}

static void test_topics(void)
{
    MQTTBrokerConnection broker = {0};
    MQTTKeepAliveCallback(NULL, &broker);
    assert(shutdowns == 1 && !probes);
    broker.tcpConnectionState = UA_CONNECTIONSTATE_ESTABLISHED;
    MQTTKeepAliveCallback(NULL, &broker);
    assert(shutdowns == 1 && probes == 1);
    MQTTKeepAliveCallback(NULL, &broker);
    MQTTKeepAliveCallback(NULL, &broker);
    assert(shutdowns == 2 && probes == 1);
    broker.mcm = calloc(1, sizeof(*broker.mcm));
    for (unsigned i = 1; i <= 120; ++i)
    {
        MQTTTopicConnection *tc = calloc(1, sizeof(*tc));
        broker.topicConnections = true;
        tc->brokerConnection = &broker;
        tc->callback = closed;
        tc->topic.data = malloc(4);
        if (i % 3) tc->dc.callback = removeTopicConnectionDelayed;
        if (i % 3 != 1) removeTopicConnection(tc);
        if (i % 3) tc->dc.callback(NULL, tc);
        assert(notifications == i && frees == i && !broker.topicConnections);
    }
    free(broker.mcm);
}

int main(void)
{
    test_topics();
    test_network();
    test_mqtt();
    UA_SecureChannel channels[4] = {0};
    UA_BinaryProtocolManager bpm = {.channels = channels};
    bpm.statistics.currentChannelCount = bpm.limits.maxSecureChannels = 4;
    for (unsigned i = 0; i < 4; ++i)
    {
        channels[i].sessions = true;
        if (i) channels[i-1].next = &channels[i];
    }
    assert(admit(&bpm) && !channels[0].closing);
    for (unsigned i = 0; i < 100; ++i)
    {
        channels[3].sessions = false;
        assert(admit(&bpm) && channels[3].closing);
        assert(admit(&bpm) && bpm.statistics.currentChannelCount == 4);
        channels[3].closing = false;
        --bpm.statistics.currentChannelCount;
        assert(!admit(&bpm) && bpm.statistics.currentChannelCount == 4);
        for (unsigned j = 0; j < 3; ++j) assert(!channels[j].closing);
    }
    return 0;
}
