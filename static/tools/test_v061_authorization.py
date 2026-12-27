#!/usr/bin/env python3
"""Compile and run the v0.6.1 policy block against host Open62541 stubs.

The test extracts the actual policy tables and resolution functions from
``model_access.c``.  It does not duplicate the table in Python: the generated
host translation unit executes the production C comparisons for every policy
entry, all roles, anonymous/insecure sessions, namespace-0 condition methods,
prefix/suffix collisions, and an unknown writable kind.  Source inventory
checks ensure the address-space builder cannot register a custom method or
write-dispatch kind without an explicit policy entry.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
ACCESS = ROOT / "opcua_model/src/model_access.c"
MODEL_SOURCE_DIR = ROOT / "opcua_model/src"
# First-party trees that could register an OPC UA method.
REGISTRATION_SOURCE_DIRS = (ROOT / "opcua_model", ROOT / "app")
ADDRESS_SPACE = MODEL_SOURCE_DIR / "model_address_space.c"
CONFIGURATION = ROOT / "opcua_model/src/model_configuration.c"
INTERNAL = ROOT / "opcua_model/src/opcua_model_internal.h"
IDENTITY = ROOT / "opcua_model/src/model_identity_di_amb.c"
FIXTURE = ROOT / "static/tests/v061_authorization/authorization_policy_test.c"
PERMISSIONS = ROOT / "docs/security-permissions.md"


def extract_between(source: str, start: str, end: str) -> str:
    begin = source.find(start)
    finish = source.find(end, begin)
    if begin < 0 or finish < 0:
        raise AssertionError(f"authorization policy markers missing: {start!r} .. {end!r}")
    return source[begin:finish]


def c_string_macros(header: str) -> dict[str, str]:
    return dict(re.findall(r'^#define\s+(MODEL_METHOD_[A-Z0-9_]+)\s+"([^"]+)"\s*$',
                           header, flags=re.M))


def node_kind_labels(header: str) -> list[str]:
    enum_match = re.search(r"typedef enum\s*\{(?P<body>.*?)\}\s*model_node_kind_t;",
                           header, flags=re.S)
    if enum_match is None:
        raise AssertionError("model_node_kind_t enum missing")
    return list(dict.fromkeys(re.findall(r"\b(MODEL_NODE_[A-Z0-9_]+)\b", enum_match.group("body"))))


def policy_entries(policy: str) -> tuple[set[str], set[str]]:
    methods = set(re.findall(r"\{\s*(MODEL_METHOD_[A-Z0-9_]+|\"Device\.(?:Maintenance|Security)\.[^\"]+\")\s*,\s*SECURITY_ROLE_", policy))
    writes = set(re.findall(r"\{\s*(MODEL_NODE_[A-Z0-9_]+)\s*,\s*SECURITY_ROLE_", policy))
    if not methods or not writes:
        raise AssertionError("method or writable-node policy table is empty")
    return methods, writes


def documented_method_roles(document: str) -> dict[str, str]:
    """Read the independently maintained public matrix, not the C table."""
    expected: dict[str, str] = {}
    for role, contents in re.findall(r"\| (Operator|Service|Admin) \| (.*?) \|", document):
        for node_id in re.findall(r"`(Device\.(?:Maintenance|Security)\.[A-Za-z0-9.]+)`", contents):
            if node_id in expected:
                raise AssertionError(f"permission document assigns {node_id} more than once")
            expected[node_id] = role
    if not expected:
        raise AssertionError("permission document has no custom-method matrix")
    return expected


def resolved_policy_roles(policy: str, macros: dict[str, str]) -> dict[str, str]:
    entries = re.findall(
        r"\{\s*(MODEL_METHOD_[A-Z0-9_]+|\"Device\.(?:Maintenance|Security)\.[^\"]+\")\s*,\s*"
        r"(SECURITY_ROLE_(?:VIEWER|OPERATOR|SERVICE|ADMIN))\s*\}", policy)
    resolved: dict[str, str] = {}
    for node_id, role in entries:
        name = macros[node_id] if node_id.startswith("MODEL_METHOD_") else node_id.strip('"')
        if name in resolved:
            raise AssertionError(f"authorization policy assigns {name} more than once")
        resolved[name] = role.removeprefix("SECURITY_ROLE_").title()
    return resolved


METHOD_BUILDERS = (
    "model_add_boolean_method_node",
    "model_add_method_node_with_boolean_result",
    "model_add_method_node_with_string_result",
    "model_add_method_node_with_bytestring_result",
)
LITERAL_METHOD_ID = re.compile(r'"Device\.(?:Maintenance|Security)\.[A-Za-z0-9.]+"')


def split_call_arguments(source: str, open_paren: int) -> tuple[list[str], int]:
    """Split a C call's arguments at top-level commas.

    ``open_paren`` indexes the call's ``(``; comments must already be removed.
    String/char literals and nested parentheses/braces are skipped so a comma
    inside them never ends an argument.  Returns the stripped arguments and the index after ``)``.
    """
    arguments: list[str] = []
    depth = 0
    cursor = open_paren
    current = open_paren + 1
    quote = ""
    while cursor < len(source):
        char = source[cursor]
        if quote:
            if char == "\\":
                cursor += 2
                continue
            if char == quote:
                quote = ""
        elif char in "\"'":
            quote = char
        elif char in "({[":
            depth += 1
        elif char in ")}]":
            depth -= 1
            if depth == 0:
                arguments.append(source[current:cursor].strip())
                return arguments, cursor + 1
        elif char == "," and depth == 1:
            arguments.append(source[current:cursor].strip())
            current = cursor + 1
        cursor += 1
    raise AssertionError("unterminated model_add_*method_node call")


def builder_definition_spans(source: str) -> list[tuple[int, int]]:
    """Body spans of the four builder definitions (where ``node_id`` forwards)."""
    spans = []
    definition = re.compile(r"\bUA_StatusCode\s+(" + "|".join(METHOD_BUILDERS) + r")\s*\(")
    for match in definition.finditer(source):
        _, after_parameters = split_call_arguments(source, match.end() - 1)
        body = re.match(r"\s*\{", source[after_parameters:])
        if body is None:
            continue  # Prototype, not a definition.
        _, body_end = split_call_arguments(source, after_parameters + body.end() - 1)
        spans.append((after_parameters, body_end))
    return spans


def registered_methods(sources: dict[str, str], macros: dict[str, str]) -> set[str]:
    """Return every method NodeId passed to a custom method builder.

    Both ``MODEL_METHOD_*`` macros and exact string literals count as
    registrations.  Builder definitions/prototypes are skipped, and ``node_id``
    is accepted only inside the body of one of the builder definitions
    themselves; any other NodeId expression (including a new helper that
    forwards its own ``node_id`` parameter) fails closed because the policy
    table could not be checked against it.
    """
    result: set[str] = set()
    call = re.compile(r"\b(" + "|".join(METHOD_BUILDERS) + r")\s*\(")
    for name, original in sources.items():
        source = strip_c_comments(original)
        forwarding_spans = builder_definition_spans(source)
        for match in call.finditer(source):
            prefix = source[max(0, match.start() - 64):match.start()]
            arguments, _ = split_call_arguments(source, match.end() - 1)
            if re.search(r"\bUA_StatusCode\s*$", prefix):
                continue  # Builder definition or prototype, not a registration.
            if len(arguments) < 3:
                raise AssertionError(f"{name}: malformed {match.group(1)} call: {arguments}")
            node_id = arguments[2]
            if re.fullmatch(r"MODEL_METHOD_[A-Z0-9_]+", node_id):
                if node_id not in macros:
                    raise AssertionError(f"{name}: undefined method NodeId macro {node_id}")
                result.add(node_id)
            elif LITERAL_METHOD_ID.fullmatch(node_id):
                result.add(node_id)
            elif node_id == "node_id" and any(start <= match.start() < end
                                              for start, end in forwarding_spans):
                continue  # A builder forwarding its own parameter.
            else:
                raise AssertionError(f"{name}: unresolvable method NodeId expression {node_id!r}")
    return result


# Every open62541 entry point that creates a method node or binds a method
# callback.  Only the reviewed call counts below are allowed: the three
# builder bodies and the four namespace-0/AMB FindAlias callback bindings,
# whose roles come from the namespace-0 default (Admin) policy path.
RAW_METHOD_ENTRY_POINTS = {
    "UA_Server_addMethodNode": {"opcua_model/src/model_address_space.c": 3},
    "UA_Server_addMethodNodeEx": {},
    "UA_Server_addNode_begin": {},
    "UA_Server_setMethodNodeCallback": {"opcua_model/src/model_address_space.c": 4},
    "UA_Server_setMethodNode_callback": {},
}


def raw_method_registrations(sources: dict[str, str]) -> list[str]:
    """Reports raw method creation/binding calls outside the reviewed counts."""
    offenders = []
    for name, original in sources.items():
        source = strip_c_comments(original)
        for entry, allowed in RAW_METHOD_ENTRY_POINTS.items():
            count = len(re.findall(r"\b" + entry + r"\s*\(", source))
            expected = next((value for path, value in allowed.items() if name.endswith(path)), 0)
            if count != expected:
                offenders.append(f"{name}:{entry}={count} (expected {expected})")
    return offenders


def canonical_method_names(entries: set[str], macros: dict[str, str]) -> set[str]:
    return {macros[entry] if entry.startswith("MODEL_METHOD_") else entry.strip('"') for entry in entries}


def write_dispatch_kinds(configuration: str) -> set[str]:
    body = extract_between(configuration, "UA_StatusCode model_write_value(", "UA_StatusCode model_apply_config(")
    return set(re.findall(r"\bcase\s+(MODEL_NODE_[A-Z0-9_]+)\s*:", body))


C_COMMENT_OR_LITERAL = re.compile(
    r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//[^\n]*', flags=re.S)


def strip_c_comments(source: str) -> str:
    """Remove C comments; ``//`` or ``/*`` inside string literals is kept."""
    return C_COMMENT_OR_LITERAL.sub(
        lambda match: match.group(0) if match.group(0)[0] in "\"'" else " ", source)


def host_preamble(macros: dict[str, str], kinds: list[str]) -> str:
    macro_definitions = "\n".join(f'#define {name} "{value}"' for name, value in macros.items())
    enum_definitions = ",\n    ".join(kinds)
    return f"""#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {{ SECURITY_ROLE_VIEWER = 0, SECURITY_ROLE_OPERATOR = 1,
               SECURITY_ROLE_SERVICE = 2, SECURITY_ROLE_ADMIN = 3 }} security_user_role_t;
typedef enum {{
    {enum_definitions}
}} model_node_kind_t;
typedef struct {{ size_t length; unsigned char *data; }} UA_String;
typedef struct {{
    uint16_t namespaceIndex;
    uint8_t identifierType;
    union {{ UA_String string; uint32_t numeric; }} identifier;
}} UA_NodeId;
typedef struct {{ security_user_role_t role; bool secure; bool authenticated; bool factory_password_at_login; void *base_context; uint32_t account_id; }} test_session_t;
#define UA_NODEIDTYPE_NUMERIC 1u
#define UA_NODEIDTYPE_STRING 3u
#define UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH 3875u
#define UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH2 12914u
#define UA_NS0ID_ACKNOWLEDGEABLECONDITIONTYPE_ACKNOWLEDGE 9111u
#define UA_NS0ID_CONDITIONTYPE_ADDCOMMENT 3863u
{macro_definitions}
bool model_session_is_secure(const void *session_context);
bool model_session_has_role(const void *session_context, security_user_role_t required_role);
bool model_session_has_factory_password(const void *session_context);
"""


def verify_inventory(policy: str, access: str, header: str, address_space: str, configuration: str,
                     identity: str, permissions: str, model_sources: dict[str, str]) -> None:
    macros = c_string_macros(header)
    method_entries, write_entries = policy_entries(policy)
    expected_roles = documented_method_roles(permissions)
    actual_roles = resolved_policy_roles(policy, macros)
    if actual_roles != expected_roles:
        missing = sorted(set(expected_roles).difference(actual_roles))
        extra = sorted(set(actual_roles).difference(expected_roles))
        changed = sorted(name for name in set(actual_roles).intersection(expected_roles)
                         if actual_roles[name] != expected_roles[name])
        raise AssertionError(f"documented role matrix drift; missing={missing}, extra={extra}, changed={changed}")
    offenders = raw_method_registrations(model_sources)
    if offenders:
        raise AssertionError(f"UA_Server_addMethodNode used outside the policy-checked builders: {offenders}")
    policy_names = canonical_method_names(method_entries, macros)
    registered = canonical_method_names(registered_methods(model_sources, macros), macros)
    unpoliced = registered - policy_names
    stale = policy_names - registered
    if unpoliced or stale:
        raise AssertionError(
            f"method-policy inventory drift; registered without policy={sorted(unpoliced)}, "
            f"policy without registration={sorted(stale)}")

    # Negative fixtures: a newly registered method without a policy entry must
    # be reported in both supported NodeId spellings and multi-line layouts.
    negative_macros = dict(macros, MODEL_METHOD_NEW_MUTATION_MACRO="Device.Maintenance.NewMutationMacro")
    negative_sources = dict(model_sources)
    negative_sources["negative_fixture.c"] = (
        'void f(void) {\n'
        '    status = model_add_boolean_method_node(server, parent, '
        '"Device.Maintenance.NewMutation", "NewMutation", "", callback);\n'
        '    status = model_add_method_node_with_string_result(\n'
        '        server, model_folder(server, (1, 2)), /* comment, with comma */\n'
        '        MODEL_METHOD_NEW_MUTATION_MACRO, "Name, with comma", "opc.tcp://x", cb, 1u, args);\n'
        '}\n')
    negative = canonical_method_names(registered_methods(negative_sources, negative_macros), negative_macros)
    for name in ("Device.Maintenance.NewMutation", "Device.Maintenance.NewMutationMacro"):
        if name not in negative:
            raise AssertionError(f"add-method inventory parser does not detect a new registration: {name}")
        if name in policy_names:
            raise AssertionError(f"negative authorization fixture unexpectedly has a policy entry: {name}")
        if name not in negative - policy_names:
            raise AssertionError(f"inventory gate would not report unpoliced method: {name}")
    for bad_expression in ("method_ids[index]", "MODEL_METHOD_UNDEFINED_NAME"):
        try:
            registered_methods({"fixture.c": f"x = model_add_boolean_method_node(s, p, {bad_expression}, \"N\", \"\", cb);"},
                               macros)
        except AssertionError:
            pass
        else:
            raise AssertionError(f"inventory parser accepted unresolvable method NodeId: {bad_expression}")
    forwarding_helper = {"opcua_model/src/model_address_space.c": (
        "static UA_StatusCode add_x(UA_Server *s, UA_NodeId p, const char *node_id)\n"
        "{ return model_add_boolean_method_node(s, p, node_id, \"X\", \"\", cb); }\n"
        "void g(void) { add_x(server, parent, \"Device.Maintenance.Hidden\"); }\n")}
    try:
        registered_methods(forwarding_helper, macros)
    except AssertionError:
        pass
    else:
        raise AssertionError("inventory parser accepted a node_id-forwarding helper outside the builders")
    for entry in ("UA_Server_addMethodNode", "UA_Server_addMethodNodeEx", "UA_Server_addNode_begin",
                  "UA_Server_setMethodNodeCallback"):
        if not raw_method_registrations({"app/fixture.c": f"{entry}(server, id);"}):
            raise AssertionError(f"raw {entry} call outside the reviewed counts is not reported")

    # Drive the real comparison into both failure directions.
    unpoliced_sources = dict(model_sources)
    unpoliced_sources["app/negative_fixture.c"] = (
        'void f(void) { model_add_boolean_method_node(s, p, "Device.Maintenance.NewMutation", "N", "", cb); }\n')
    missing_registration = dict(model_sources)
    address_key = next(key for key in model_sources if key.endswith("model_address_space.c"))
    missing_registration[address_key] = model_sources[address_key].replace(
        "MODEL_METHOD_RESET_MAINTENANCE_JOURNAL,", "MODEL_METHOD_RESET_MAINTENANCE_JOURNAL_REMOVED_FIXTURE,", 1)
    fixture_macros = dict(macros, MODEL_METHOD_RESET_MAINTENANCE_JOURNAL_REMOVED_FIXTURE="Device.Maintenance.Fixture")
    for label, sources, fixture_macro_set in (("unpoliced", unpoliced_sources, macros),
                                              ("stale", missing_registration, fixture_macros)):
        if sources == model_sources:
            raise AssertionError(f"{label} negative fixture did not change the sources")
        names = canonical_method_names(registered_methods(sources, fixture_macro_set), fixture_macro_set)
        if not (names - policy_names) and not (policy_names - names):
            raise AssertionError(f"inventory comparison would accept the {label} negative fixture")

    writable = write_dispatch_kinds(configuration)
    explicit_write_entries = write_entries & set(node_kind_labels(header))
    if writable != explicit_write_entries:
        raise AssertionError(
            f"writable-node policy drift; dispatch={sorted(writable)}, policy={sorted(explicit_write_entries)}")

    if "model_nodeid_string_has_prefix(method_id" in policy:
        raise AssertionError("authorization policy must not grant roles from NodeId prefixes")
    for required in (
        "model_session_may_execute_method",
        "model_session_is_secure(session_context)",
        "model_required_role_for_namespace_zero_method",
        "model_session_factory_password_blocks_method(session_context, method_id)",
    ):
        if required not in policy:
            raise AssertionError(f"missing authorization hardening path: {required}")
    # v0.6.1 P1: both callback gates refuse a factory-password Admin session,
    # and ChangePassword reaches the exemption through the method table.
    for gate in ("UA_StatusCode model_require_method_role(", "UA_StatusCode model_require_admin_session("):
        body = strip_c_comments(extract_between(access, gate, "\n}\n"))
        if "model_refuse_factory_password_session(" not in body:
            raise AssertionError(f"{gate} must apply the factory-password gate (P1)")
    ota = strip_c_comments((MODEL_SOURCE_DIR / "model_ota.c").read_text(encoding="utf-8"))
    change = extract_between(ota, "UA_StatusCode model_change_password(", "\n}\n")
    if "model_require_method_role(session_context, method_id" not in change or \
            "model_require_admin_session(" in change:
        raise AssertionError("ChangePassword must use the method-table gate so the P1 exemption applies")
    permitted = change.find("if (!model_session_may_change_password(session_context, username, old_password->length))")
    applied = change.find("security_service_change_password(")
    if permitted < 0 or applied < permitted or \
            "return UA_STATUSCODE_BADUSERACCESSDENIED;" not in change[permitted:applied]:
        raise AssertionError("ChangePassword must apply the factory-session limits before the service call")
    activate = strip_c_comments(extract_between(
        access, "UA_StatusCode model_activate_session_secure_wrapper(", "void model_close_session_secure_wrapper("))
    if "security_service_get_account_id(username, &wrapped_context->account_id)" not in activate:
        raise AssertionError("the account identity must be captured when the session opens")
    # Every other role decision has to go through the account-bound lookups.
    for name, source in model_sources.items():
        allowed = 2 if name.endswith("model_access.c") else 0
        if len(re.findall(r"\bsecurity_service_get_role\s*\(", strip_c_comments(source))) != allowed:
            raise AssertionError(f"{name}: role lookup by name outside the account-bound session helpers")
    if "return model_session_may_execute_method(session_context, method_id);" not in access:
        raise AssertionError("UserExecutable wrappers must share the secure method gate")
    user_executable = strip_c_comments(extract_between(
        access, "UA_Boolean model_get_user_executable_wrapper(",
        "UA_Boolean model_get_user_executable_on_object_wrapper("))
    on_object = strip_c_comments(extract_between(
        access, "UA_Boolean model_get_user_executable_on_object_wrapper(",
        "UA_Byte model_get_user_access_level_wrapper("))
    if "security_service_audit_factory_password_block(" in user_executable:
        raise AssertionError("UserExecutable reads must not audit factory-password refusals")
    if ("model_session_factory_password_blocks_method(session_context, method_id)" not in on_object or
            "security_service_audit_factory_password_block(" not in on_object):
        raise AssertionError("Call-path UserExecutableOnObject must audit factory-password refusals")
    if "bool factory_password_at_login;" not in header or \
            "wrapped_context->factory_password_at_login" not in access:
        raise AssertionError("factory-password state must be captured when the session opens")
    login = strip_c_comments(extract_between(
        access, "UA_StatusCode model_login_callback(",
        "UA_StatusCode model_activate_session_secure_wrapper("))
    if "Login rejected for user" in login:
        raise AssertionError("rejected login logging must not expose the submitted username")
    for writable_builder in (
        "data_source.write = model_write_value;",
        "data_source.write = writable ? model_write_value : NULL;",
    ):
        if writable_builder not in address_space + identity:
            raise AssertionError(f"writable node builder no longer routes through authorization gate: {writable_builder}")
    write_body = strip_c_comments(extract_between(
        configuration, "UA_StatusCode model_write_value(", "UA_StatusCode model_apply_config("))
    benchmark_only = r"#if\s+!\(RP2_BENCHMARK_PROFILE_ENABLED\s*&&\s*RP2_BENCHMARK_SECURITY_NONE\)\s*"
    write_gate = re.search(
        benchmark_only + r"if\s*\(\s*!model_session_is_secure\(session_context\)\s*\)\s*\{\s*"
        r"return\s+UA_STATUSCODE_BADSECURITYMODEINSUFFICIENT;\s*\}\s*#endif", write_body)
    dispatch = write_body.find("switch (context->kind)")
    if write_gate is None or dispatch < 0 or write_gate.start() > dispatch:
        raise AssertionError("all DataSource writes require an unconditional pre-dispatch secure-channel gate "
                             "excluded only by the explicit benchmark SecurityPolicy#None profile")
    access_wrapper = strip_c_comments(extract_between(
        access, "UA_Byte model_get_user_access_level_wrapper(", "UA_Boolean model_allow_browse_node_wrapper("))
    if not re.search(benchmark_only + r"if\s*\(\s*node_context\s*!=\s*NULL\s*&&\s*"
                     r"!model_session_is_secure\(session_context\)\s*\)\s*\{\s*"
                     r"return\s+model_strip_anonymous_write_access\(base_access\);\s*\}\s*#endif",
                     access_wrapper):
        raise AssertionError("UserAccessLevel must strip every insecure DataSource write outside the benchmark profile")
    if "MODEL_NODE_CHANNEL_VALUE" in access_wrapper or "MODEL_NODE_CHANNEL_VALUE" in write_body[:dispatch]:
        raise AssertionError("secure-channel write gates must not be limited to channel-value writes")
    for name, source in (("method", policy), ("write", write_body), ("access-level", access_wrapper)):
        if "RP2_BENCHMARK_SECURITY_NONE" not in source:
            raise AssertionError(f"{name} gate lost its explicit benchmark-profile exception")


def compile_and_run(access: str, header: str) -> None:
    start = "/* Keep this table exhaustive for project method nodes registered from"
    end = "UA_StatusCode model_require_method_role("
    policy = extract_between(access, start, end)
    fixture = FIXTURE.read_text(encoding="utf-8")
    wrappers = extract_between(access, "UA_Boolean model_get_user_executable_wrapper(",
                               "/* Implementation note: beyond the header's anonymous-session summary")
    factory_check = extract_between(access, "bool model_session_has_factory_password(",
                                    "const char *model_session_role_to_string(")
    roles = extract_between(access, "static bool model_session_account_username(",
                            "bool model_session_has_factory_password(")
    login = extract_between(access, "UA_StatusCode model_login_callback(",
                            "UA_StatusCode model_activate_session_secure_wrapper(")
    source = host_preamble(c_string_macros(header), node_kind_labels(header)) + policy + fixture

    with tempfile.TemporaryDirectory(prefix="v061-authorization-") as directory:
        path = pathlib.Path(directory)
        generated = path / "authorization_policy_generated.c"
        executable = path / "authorization_policy_test.exe"
        (path / "session_gates.inc").write_text(factory_check + wrappers + login, encoding="utf-8")
        (path / "session_roles.inc").write_text(roles, encoding="utf-8")
        generated.write_text(source, encoding="utf-8")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            str(generated), "-o", str(executable),
        ], check=True)
        run = subprocess.run([str(executable)], check=True, capture_output=True, text=True)
        if "rejected-name-sentinel" in run.stdout + run.stderr:
            raise AssertionError("Login rejection disclosed the submitted username")


def main() -> int:
    access = ACCESS.read_text(encoding="utf-8")
    header = INTERNAL.read_text(encoding="utf-8")
    address_space = ADDRESS_SPACE.read_text(encoding="utf-8")
    configuration = CONFIGURATION.read_text(encoding="utf-8")
    identity = IDENTITY.read_text(encoding="utf-8")
    permissions = PERMISSIONS.read_text(encoding="utf-8")
    policy = extract_between(access,
                             "/* Keep this table exhaustive for project method nodes registered from",
                             "UA_StatusCode model_require_method_role(")
    model_sources = {path.relative_to(ROOT).as_posix(): path.read_text(encoding="utf-8", errors="replace")
                     for directory in REGISTRATION_SOURCE_DIRS
                     for pattern in ("*.c", "*.h")
                     for path in sorted(directory.rglob(pattern))}
    if ADDRESS_SPACE.relative_to(ROOT).as_posix() not in model_sources:
        raise AssertionError("model_address_space.c missing from model source inventory")
    verify_inventory(policy, access, header, address_space, configuration, identity, permissions, model_sources)
    compile_and_run(access, header)
    print("v0.6.1 authorization policy host suite: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
