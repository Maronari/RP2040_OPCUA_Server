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
ADDRESS_SPACE = ROOT / "opcua_model/src/model_address_space.c"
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


def registered_methods(address_space: str, macros: dict[str, str]) -> set[str]:
    """Extract only concrete add-method calls, never variable-node literals."""
    result: set[str] = set()
    call = re.compile(
        r"\bmodel_add_(?:boolean_method_node|method_node_with_"
        r"(?:boolean|string|bytestring)_result)\s*\(")
    for match in call.finditer(address_space):
        depth = 1
        cursor = match.end()
        in_string = False
        escaped = False
        while cursor < len(address_space) and depth:
            char = address_space[cursor]
            if in_string:
                if escaped:
                    escaped = False
                elif char == "\\":
                    escaped = True
                elif char == '"':
                    in_string = False
            elif char == '"':
                in_string = True
            elif char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
            cursor += 1
        if depth:
            raise AssertionError("unterminated model_add_*method_node call")
        arguments = address_space[match.end():cursor - 1]
        parts = re.split(r",\s*", arguments, maxsplit=2)
        if len(parts) < 3:
            continue
        node_id = parts[2].strip()
        if node_id in macros or re.fullmatch(r'"Device\.(?:Maintenance|Security)\.[A-Za-z0-9.]+"', node_id):
            result.add(node_id)
    return result


def write_dispatch_kinds(configuration: str) -> set[str]:
    body = extract_between(configuration, "UA_StatusCode model_write_value(", "UA_StatusCode model_apply_config(")
    return set(re.findall(r"\bcase\s+(MODEL_NODE_[A-Z0-9_]+)\s*:", body))


def strip_c_comments(source: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)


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
typedef struct {{ security_user_role_t role; bool secure; bool authenticated; }} test_session_t;
#define UA_NODEIDTYPE_NUMERIC 1u
#define UA_NODEIDTYPE_STRING 3u
#define UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH 3875u
#define UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH2 12914u
#define UA_NS0ID_ACKNOWLEDGEABLECONDITIONTYPE_ACKNOWLEDGE 9111u
#define UA_NS0ID_CONDITIONTYPE_ADDCOMMENT 3863u
{macro_definitions}
bool model_session_is_secure(const void *session_context);
bool model_session_has_role(const void *session_context, security_user_role_t required_role);
"""


def verify_inventory(policy: str, access: str, header: str, address_space: str, configuration: str,
                     identity: str, permissions: str) -> None:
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
    registered = registered_methods(address_space, macros)
    macro_entries = {entry for entry in method_entries if not entry.startswith('"')}
    literal_entries = {entry.strip('"') for entry in method_entries if entry.startswith('"')}
    missing_methods = registered - macro_entries
    missing_literals = {entry for entry in literal_entries if entry not in address_space}
    if missing_methods or missing_literals:
        raise AssertionError(
            f"method-policy inventory drift; missing macros={sorted(missing_methods)}, "
            f"missing literals={sorted(missing_literals)}")
    negative = registered_methods(
        address_space + '\nmodel_add_boolean_method_node(server, parent, '
        '"Device.Maintenance.NewMutation", "NewMutation", "", callback);', macros)
    if '"Device.Maintenance.NewMutation"' not in negative:
        raise AssertionError("add-method inventory parser does not detect a new literal registration")
    if '"Device.Maintenance.NewMutation"' in method_entries:
        raise AssertionError("negative authorization fixture unexpectedly has a policy entry")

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
    ):
        if required not in policy:
            raise AssertionError(f"missing authorization hardening path: {required}")
    if "return model_session_may_execute_method(session_context, method_id);" not in access:
        raise AssertionError("UserExecutable wrappers must share the secure method gate")
    for writable_builder in (
        "data_source.write = model_write_value;",
        "data_source.write = writable ? model_write_value : NULL;",
    ):
        if writable_builder not in address_space + identity:
            raise AssertionError(f"writable node builder no longer routes through authorization gate: {writable_builder}")
    write_body = extract_between(configuration, "UA_StatusCode model_write_value(", "UA_StatusCode model_apply_config(")
    secure_gate = write_body.find("!model_session_is_secure(session_context)")
    dispatch = write_body.find("switch (context->kind)")
    if secure_gate < 0 or dispatch < 0 or secure_gate > dispatch or \
            "return UA_STATUSCODE_BADSECURITYMODEINSUFFICIENT;" not in write_body[secure_gate:dispatch]:
        raise AssertionError("all DataSource writes require a common pre-dispatch secure-channel gate")
    access_wrapper = extract_between(access, "UA_Byte model_get_user_access_level_wrapper(",
                                     "UA_StatusCode model_write_value(")
    access_wrapper = strip_c_comments(access_wrapper)
    if not re.search(r"node_context\s*!=\s*NULL\s*&&\s*!model_session_is_secure\(session_context\)",
                     access_wrapper):
        raise AssertionError("UserAccessLevel must strip every insecure DataSource write")
    if "MODEL_NODE_CHANNEL_VALUE" in access_wrapper:
        raise AssertionError("UserAccessLevel must not restrict only channel-value writes")


def compile_and_run(access: str, header: str) -> None:
    start = "/* Keep this table exhaustive for project method nodes registered from"
    end = "UA_StatusCode model_require_method_role("
    policy = extract_between(access, start, end)
    fixture = FIXTURE.read_text(encoding="utf-8")
    source = host_preamble(c_string_macros(header), node_kind_labels(header)) + policy + fixture

    with tempfile.TemporaryDirectory(prefix="v061-authorization-") as directory:
        path = pathlib.Path(directory)
        generated = path / "authorization_policy_generated.c"
        executable = path / "authorization_policy_test.exe"
        generated.write_text(source, encoding="utf-8")
        subprocess.run([
            "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            str(generated), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)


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
    verify_inventory(policy, access, header, address_space, configuration, identity, permissions)
    compile_and_run(access, header)
    print("v0.6.1 authorization policy host suite: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
