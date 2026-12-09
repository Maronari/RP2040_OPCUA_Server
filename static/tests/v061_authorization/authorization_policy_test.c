/*
 * Appended by test_v061_authorization.py to the policy block extracted from
 * opcua_model/src/model_access.c.  The runner supplies small host definitions
 * for open62541 types and the project enums, then compiles this together with
 * the unmodified policy code.  Keep no independent authorization policy here.
 */
#include <assert.h>
#include <stdlib.h>

static UA_NodeId test_string_node(uint16_t namespace_index, const char *text)
{
    UA_NodeId node = {0};
    node.namespaceIndex = namespace_index;
    node.identifierType = UA_NODEIDTYPE_STRING;
    node.identifier.string.data = (unsigned char *)text;
    node.identifier.string.length = strlen(text);
    return node;
}

static UA_NodeId test_numeric_node(uint16_t namespace_index, uint32_t value)
{
    UA_NodeId node = {0};
    node.namespaceIndex = namespace_index;
    node.identifierType = UA_NODEIDTYPE_NUMERIC;
    node.identifier.numeric = value;
    return node;
}

bool model_session_is_secure(const void *session_context)
{
    const test_session_t *session = (const test_session_t *)session_context;
    return session != NULL && session->secure;
}

bool model_session_has_role(const void *session_context, security_user_role_t required_role)
{
    const test_session_t *session = (const test_session_t *)session_context;
    return session != NULL && session->authenticated && session->role >= required_role;
}

static void test_exact_custom_method_policy(void)
{
    size_t index;

    for (index = 0u; index < sizeof(g_model_method_role_policy) /
                              sizeof(g_model_method_role_policy[0]); ++index)
    {
        UA_NodeId exact = test_string_node(1u, g_model_method_role_policy[index].node_id);
        UA_NodeId foreign_namespace = test_string_node(2u, g_model_method_role_policy[index].node_id);
        const size_t length = strlen(g_model_method_role_policy[index].node_id);
        char *suffix = (char *)malloc(length + 2u);
        char *prefix = (char *)malloc(length + 2u);

        assert(suffix != NULL && prefix != NULL);
        memcpy(suffix, g_model_method_role_policy[index].node_id, length);
        suffix[length] = 'X';
        suffix[length + 1u] = '\0';
        prefix[0] = 'X';
        memcpy(prefix + 1u, g_model_method_role_policy[index].node_id, length + 1u);

        assert(model_required_role_for_method(&exact) ==
               g_model_method_role_policy[index].required_role);
        assert(model_required_role_for_method(&foreign_namespace) == SECURITY_ROLE_ADMIN);
        exact = test_string_node(1u, suffix);
        assert(model_required_role_for_method(&exact) == SECURITY_ROLE_ADMIN);
        exact = test_string_node(1u, prefix);
        assert(model_required_role_for_method(&exact) == SECURITY_ROLE_ADMIN);
        free(prefix);
        free(suffix);

        exact = test_string_node(1u, g_model_method_role_policy[index].node_id);

        for (security_user_role_t actor = SECURITY_ROLE_VIEWER;
             actor <= SECURITY_ROLE_ADMIN; ++actor)
        {
            test_session_t session = {.role = actor, .secure = true, .authenticated = true};
            assert(model_session_may_execute_method(&session, &exact) ==
                   (actor >= g_model_method_role_policy[index].required_role));
            session.secure = false;
            assert(model_session_may_execute_method(&session, &exact) ==
                   (g_model_method_role_policy[index].required_role == SECURITY_ROLE_VIEWER &&
                    actor >= SECURITY_ROLE_VIEWER));
            session.secure = true;
            session.authenticated = false;
            assert(!model_session_may_execute_method(&session, &exact));
        }
    }
}

static void test_namespace_zero_policy(void)
{
    UA_NodeId refresh = test_numeric_node(0u, UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH);
    UA_NodeId refresh2 = test_numeric_node(0u, UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH2);
    UA_NodeId acknowledge = test_numeric_node(0u, UA_NS0ID_ACKNOWLEDGEABLECONDITIONTYPE_ACKNOWLEDGE);
    UA_NodeId comment = test_numeric_node(0u, UA_NS0ID_CONDITIONTYPE_ADDCOMMENT);
    UA_NodeId unknown = test_numeric_node(0u, UINT32_MAX);

    assert(model_required_role_for_method(&refresh) == SECURITY_ROLE_VIEWER);
    assert(model_required_role_for_method(&refresh2) == SECURITY_ROLE_VIEWER);
    assert(model_required_role_for_method(&acknowledge) == SECURITY_ROLE_OPERATOR);
    assert(model_required_role_for_method(&comment) == SECURITY_ROLE_OPERATOR);
    assert(model_required_role_for_method(&unknown) == SECURITY_ROLE_ADMIN);
}

static void test_role_lattice_and_write_policy(void)
{
    const model_node_kind_t operator_kinds[] = {
        MODEL_NODE_CHANNEL_VALUE,
        MODEL_NODE_IDENT_ASSET_ID,
        MODEL_NODE_PROCESS_TEMPERATURE_UPDATE_PERIOD_MS,
        MODEL_NODE_PROCESS_TEMPERATURE_HISTORY_INTERVAL_MS,
        MODEL_NODE_TIME_TIMEZONE_OFFSET_MINUTES,
        MODEL_NODE_CONFIG_SAMPLING_PERIOD_MS,
        MODEL_NODE_CONFIG_PUBLISH_PERIOD_MS,
        MODEL_NODE_CONFIG_TEMP_OFFSET,
        MODEL_NODE_CONFIG_TEMP_SCALE,
        MODEL_NODE_CONFIG_HIGH_ALARM,
        MODEL_NODE_CONFIG_HIGH_HIGH_ALARM};
    size_t index;

    for (index = 0u; index < sizeof(operator_kinds) / sizeof(operator_kinds[0]); ++index)
    {
        assert(model_required_role_for_write_kind(operator_kinds[index]) == SECURITY_ROLE_OPERATOR);
        assert(SECURITY_ROLE_VIEWER < model_required_role_for_write_kind(operator_kinds[index]));
        assert(SECURITY_ROLE_OPERATOR >= model_required_role_for_write_kind(operator_kinds[index]));
        assert(SECURITY_ROLE_SERVICE >= model_required_role_for_write_kind(operator_kinds[index]));
        assert(SECURITY_ROLE_ADMIN >= model_required_role_for_write_kind(operator_kinds[index]));
    }
    assert(model_required_role_for_write_kind((model_node_kind_t)-1) ==
           SECURITY_ROLE_ADMIN);

    for (index = 0u; index < sizeof(g_model_method_role_policy) /
                              sizeof(g_model_method_role_policy[0]); ++index)
    {
        assert(g_model_method_role_policy[index].required_role >= SECURITY_ROLE_VIEWER);
        assert(g_model_method_role_policy[index].required_role <= SECURITY_ROLE_ADMIN);
    }
}

int main(void)
{
    test_exact_custom_method_policy();
    test_namespace_zero_policy();
    test_role_lattice_and_write_policy();
    assert(model_required_role_for_method(NULL) == SECURITY_ROLE_ADMIN);
    return 0;
}
