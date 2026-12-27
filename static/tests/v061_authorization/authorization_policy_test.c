/*
 * Appended by test_v061_authorization.py to the policy block extracted from
 * opcua_model/src/model_access.c.  The runner supplies small host definitions
 * for open62541 types and the project enums, then compiles this together with
 * the unmodified policy code.  Keep no independent authorization policy here.
 */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>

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

typedef test_session_t model_session_context_t;
typedef bool UA_Boolean;
typedef struct UA_Server UA_Server;
typedef struct UA_AccessControl UA_AccessControl;
#define SECURITY_SERVICE_USERNAME_MAX_LEN 32u
static UA_Boolean (*g_default_get_user_executable)(UA_Server *, UA_AccessControl *,
    const UA_NodeId *, void *, const UA_NodeId *, void *);
static UA_Boolean (*g_default_get_user_executable_on_object)(UA_Server *, UA_AccessControl *,
    const UA_NodeId *, void *, const UA_NodeId *, void *, const UA_NodeId *, void *);
static unsigned factory_denials;

static const char *model_session_actor_name(void *session, char *actor, size_t size)
{
    assert(session && actor && size > 5u);
    return "admin";
}

static void security_service_audit_factory_password_block(const char *actor)
{
    assert(strcmp(actor, "admin") == 0);
    ++factory_denials;
}

typedef UA_String UA_ByteString;
typedef struct UA_UsernamePasswordLogin UA_UsernamePasswordLogin;
typedef unsigned UA_StatusCode;
enum { UA_STATUSCODE_GOOD, UA_STATUSCODE_BADUSERACCESSDENIED, UA_STATUSCODE_BADOUTOFMEMORY };
typedef enum { SECURITY_AUTH_RESULT_SUCCESS, SECURITY_AUTH_RESULT_INVALID_CREDENTIALS,
               SECURITY_AUTH_RESULT_LOCKED_OUT } security_auth_result_t;

static security_auth_result_t security_service_authenticate_user(const char *username,
    const uint8_t *password, size_t length, security_user_role_t *role, uint32_t *retry)
{
    static unsigned attempts;
    assert(strcmp(username, "rejected-name-sentinel") == 0);
    assert(password && length && role && retry);
    *retry = 1000u;
    return attempts++ == 0u ? SECURITY_AUTH_RESULT_INVALID_CREDENTIALS : SECURITY_AUTH_RESULT_LOCKED_OUT;
}

static const char *security_service_role_to_string(security_user_role_t role)
{
    (void)role;
    abort();
}

static void *model_allocate_session_username(const UA_String *name)
{
    (void)name;
    abort();
}

/* One account slot, as security_service exposes it to the adapter. */
static struct { bool exists; const char *name; uint32_t id; security_user_role_t role; bool factory; } account;

static bool model_copy_session_username(const void *session_context, char *buffer, size_t size)
{
    const test_session_t *session = (const test_session_t *)session_context;
    if (session == NULL || session->base_context == NULL)
    {
        return false;
    }
    assert(strlen((const char *)session->base_context) < size);
    strcpy(buffer, (const char *)session->base_context);
    return true;
}

static bool security_service_get_account_id(const char *username, uint32_t *out_id)
{
    if (!account.exists || strcmp(username, account.name) != 0)
    {
        return false;
    }
    *out_id = account.id;
    return true;
}

static bool security_service_get_role(const char *username, security_user_role_t *out_role)
{
    if (!account.exists || strcmp(username, account.name) != 0)
    {
        return false;
    }
    *out_role = account.role;
    return true;
}

static bool security_service_user_has_factory_password(const char *username)
{
    return account.exists && strcmp(username, account.name) == 0 && account.factory;
}

/* The policy tests above use the simplified role stub, so the production role
 * lookups are compiled under other names. */
#define model_session_has_role production_session_has_role
#define model_session_get_role production_session_get_role
#include "session_roles.inc"
#undef model_session_has_role
#undef model_session_get_role
#include "session_gates.inc"

/* v0.6.1: a session keeps its rights only for the account it logged in to. */
static void test_recreated_account_gives_no_rights(void)
{
    test_session_t old_session = {.base_context = "bob", .account_id = 7u};
    test_session_t new_session = {.base_context = "bob", .account_id = 8u};
    test_session_t no_account = {.base_context = "bob"};
    security_user_role_t role = SECURITY_ROLE_VIEWER;

    account.exists = true;
    account.name = "bob";
    account.id = 7u;
    account.role = SECURITY_ROLE_VIEWER;
    assert(production_session_has_role(&old_session, SECURITY_ROLE_VIEWER));
    assert(!production_session_has_role(&old_session, SECURITY_ROLE_ADMIN));
    account.role = SECURITY_ROLE_OPERATOR; /* SetRole keeps the account and applies at once */
    assert(production_session_has_role(&old_session, SECURITY_ROLE_OPERATOR));

    account.exists = false; /* DeleteUser */
    assert(!production_session_has_role(&old_session, SECURITY_ROLE_VIEWER));

    account.exists = true; /* AddUser with the same name */
    account.id = 8u;
    account.role = SECURITY_ROLE_ADMIN;
    assert(!production_session_has_role(&old_session, SECURITY_ROLE_VIEWER));
    assert(!production_session_get_role(&old_session, &role));
    assert(production_session_has_role(&new_session, SECURITY_ROLE_ADMIN));
    assert(production_session_get_role(&new_session, &role) && role == SECURITY_ROLE_ADMIN);
    assert(!production_session_has_role(&no_account, SECURITY_ROLE_VIEWER));
    assert(!production_session_has_role(NULL, SECURITY_ROLE_VIEWER));
}

/* v0.6.1 P1: two sessions opened with the factory password. The first change
 * ends the ChangePassword exemption for both of them. */
static void test_factory_session_password_change_limits(void)
{
    test_session_t first = {.base_context = "admin", .factory_password_at_login = true};
    test_session_t second = {.base_context = "admin", .factory_password_at_login = true};
    test_session_t renewed = {.base_context = "admin"};

    account.exists = true;
    account.name = "admin";
    account.factory = true;
    assert(!model_session_may_change_password(&first, "admin", 0u));  /* old password required */
    assert(!model_session_may_change_password(&first, "other", 5u));  /* own account only */
    assert(!model_session_may_change_password(&first, NULL, 5u));
    assert(model_session_may_change_password(&first, "admin", 5u));
    account.factory = false; /* the first session changed the password */
    assert(!model_session_may_change_password(&second, "admin", 0u));
    assert(!model_session_may_change_password(&second, "admin", 5u));
    assert(!model_session_may_change_password(&first, "admin", 5u));
    assert(model_session_may_change_password(&renewed, "admin", 0u)); /* administrative reset kept */
    assert(model_session_may_change_password(&renewed, "other", 0u));
}

static void test_login_rejection_logging(void)
{
    UA_String name = {sizeof("rejected-name-sentinel") - 1u, (unsigned char *)"rejected-name-sentinel"};
    UA_ByteString password = {1u, (unsigned char *)"x"};
    for (unsigned attempt = 0u; attempt < 2u; ++attempt)
    {
        assert(model_login_callback(&name, &password, 0u, NULL, NULL, NULL) == UA_STATUSCODE_BADUSERACCESSDENIED);
    }
}

/* v0.6.1 P1: an Admin whose account still has the factory password sees only
 * ChangePassword among the Admin-only methods; lower-role methods are unchanged. */
static void test_factory_password_admin_policy(void)
{
    UA_NodeId change = test_string_node(1u, MODEL_METHOD_CHANGE_PASSWORD);
    UA_NodeId unknown = test_numeric_node(0u, UINT32_MAX);
    size_t index;
    unsigned blocked = 0u;

    for (index = 0u; index < sizeof(g_model_method_role_policy) /
                              sizeof(g_model_method_role_policy[0]); ++index)
    {
        UA_NodeId exact = test_string_node(1u, g_model_method_role_policy[index].node_id);
        const bool is_change = strcmp(g_model_method_role_policy[index].node_id,
                                      MODEL_METHOD_CHANGE_PASSWORD) == 0;
        const bool admin_only = g_model_method_role_policy[index].required_role == SECURITY_ROLE_ADMIN;
        test_session_t factory = {.role = SECURITY_ROLE_ADMIN, .secure = true,
                                  .authenticated = true, .factory_password_at_login = true};
        test_session_t changed = {.role = SECURITY_ROLE_ADMIN, .secure = true, .authenticated = true};

        assert(model_session_may_execute_method(&changed, &exact));
        assert(model_session_may_execute_method(&factory, &exact) == (!admin_only || is_change));
        assert(model_method_allowed_with_factory_password(&exact) == (!admin_only || is_change));
        blocked += (admin_only && !is_change) ? 1u : 0u;
        factory.secure = false; /* the exemption never bypasses the secure-channel gate */
        assert(!model_session_may_execute_method(&factory, &exact) ||
               g_model_method_role_policy[index].required_role == SECURITY_ROLE_VIEWER);
    }
    assert(blocked > 0u);
    assert(model_method_allowed_with_factory_password(&change));
    assert(!model_method_allowed_with_factory_password(&unknown));
    {
        test_session_t operator_factory = {.role = SECURITY_ROLE_OPERATOR, .secure = true,
                                           .authenticated = true, .factory_password_at_login = true};
        assert(!model_session_may_execute_method(&operator_factory, &change)); /* role still required */
    }
    {
        /* A password change affects the newly authenticated session only.
         * The peer session that logged in with the factory credential stays
         * blocked until it reconnects and authenticates again. */
        UA_NodeId rotate = test_string_node(1u, MODEL_METHOD_BEGIN_IDENTITY_ROTATION);
        test_session_t original_factory_session = {
            .role = SECURITY_ROLE_ADMIN, .secure = true,
            .authenticated = true, .factory_password_at_login = true};
        test_session_t renewed_session = {
            .role = SECURITY_ROLE_ADMIN, .secure = true, .authenticated = true};

        assert(!model_get_user_executable_wrapper(NULL, NULL, NULL, &original_factory_session, &rotate, NULL));
        assert(factory_denials == 0u);
        assert(model_get_user_executable_on_object_wrapper(NULL, NULL, NULL, &renewed_session,
                                                           &rotate, NULL, NULL, NULL));
        assert(model_get_user_executable_on_object_wrapper(NULL, NULL, NULL, &original_factory_session,
                                                           &change, NULL, NULL, NULL));
        assert(factory_denials == 0u);
        assert(!model_get_user_executable_on_object_wrapper(NULL, NULL, NULL, &original_factory_session,
                                                            &rotate, NULL, NULL, NULL));
        assert(factory_denials == 1u);
    }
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
    test_factory_password_admin_policy();
    test_recreated_account_gives_no_rights();
    test_factory_session_password_change_limits();
    test_login_rejection_logging();
    assert(model_required_role_for_method(NULL) == SECURITY_ROLE_ADMIN);
    return 0;
}
