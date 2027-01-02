/* Compile the production per-channel writer with spies at the UA transport boundary. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "services/channel_manager.h"

typedef int UA_Server;
typedef int UA_StatusCode;
typedef unsigned UA_UInt16;
typedef double UA_Duration;
typedef const char *UA_NodeId;
typedef struct { int publishedDataSetType; char *name; } UA_PublishedDataSetConfig;
typedef struct { int addResult; } UA_AddPublishedDataSetResult;
#define UA_NODEID_NULL NULL
#define UA_STRING(s) (s)
#define UA_NODEID_STRING(ns, s) (s)
#define UA_STATUSCODE_GOOD 0
#define UA_STATUSCODE_BADINTERNALERROR 3
#define UA_STATUSCODE_BADINVALIDARGUMENT 1
#define UA_STATUSCODE_BADCONFIGURATIONERROR 2
#define UA_PUBSUB_DATASET_PUBLISHEDITEMS 1
#define MODEL_PUBSUB_TOPIC_MAX_LEN 128
#define MODEL_PUBSUB_TELEMETRY_TOPIC_SUFFIX "data"
#define MODEL_PUBSUB_TELEMETRY_PDS_PREFIX "P"
#define MODEL_PUBSUB_TELEMETRY_WG_PREFIX "W"
#define MODEL_PUBSUB_TELEMETRY_DSW_PREFIX "D"
static struct {
    char topic_root[8];
    UA_NodeId telemetry_writer_group_ids[PLATFORM_CHANNEL_LIMIT];
    unsigned telemetry_writer_group_count;
} g_model_pubsub;
static unsigned fields;
static bool model_pubsub_build_topic(char *out, size_t size, const char *root,
                                     const char *suffix, const char *name)
{
    return snprintf(out, size, "%s/%s/%s", root, suffix, name) < (int)size;
}
static bool model_build_channel_node_id(const telemetry_channel_t *c, const char *field,
                                        char *out, size_t size)
{
    assert(!strcmp(c->metadata.id, "derived"));
    return snprintf(out, size, "%s", field) < (int)size;
}
#define model_build_legacy_channel_node_id model_build_channel_node_id
static UA_AddPublishedDataSetResult UA_Server_addPublishedDataSet(UA_Server *s,
    UA_PublishedDataSetConfig *config, UA_NodeId *id)
{
    assert(s && config->name && config->publishedDataSetType == 1);
    *id = "set";
    return (UA_AddPublishedDataSetResult){0};
}
static int model_pubsub_add_variable_field(UA_Server *s, UA_NodeId id, UA_NodeId node, const char *name)
{
    const char *expected[] = {"Value", "Status", "SourceTimestamp", "AlarmState"};
    assert(s && id && fields < 4 && !strcmp(node, name) && !strcmp(expected[fields], name));
    ++fields;
    return 0;
}
static int model_pubsub_add_writer_group(UA_Server *s, const char *name, const char *topic,
                                         double period, unsigned number, UA_NodeId *id)
{
    assert(s && name && topic && period == 750 && number == 101);
    *id = "group";
    return 0;
}
static int model_pubsub_add_data_set_writer(UA_Server *s, UA_NodeId group, UA_NodeId set,
                                            const char *name, const char *topic, unsigned number)
{
    assert(s && group && set && name && topic && number == 1001);
    return 0;
}
#include "pubsub_adapter.inc"

void check_computed_writer(void)
{
    UA_Server server = 0;
    telemetry_channel_snapshot_t copy;
    assert(channel_manager_copy_snapshot_by_index(1, &copy));
    telemetry_channel_t *c = &copy.channel;
    assert(c->metadata.source.driver_id == 13 && !(c->metadata.flags & TELEMETRY_CHANNEL_FLAG_WRITABLE));
    assert(!model_pubsub_add_telemetry_writer_for_channel(&server, 1, c));
    c->settings.enabled = false;
    assert(!model_pubsub_add_telemetry_writer_for_channel(&server, 1, c));
    c->settings.enabled = true;
    c->metadata.flags &= ~TELEMETRY_CHANNEL_FLAG_ENABLED;
    assert(!model_pubsub_add_telemetry_writer_for_channel(&server, 1, c));
    assert(fields == 4 && g_model_pubsub.telemetry_writer_group_count == 1);
}
