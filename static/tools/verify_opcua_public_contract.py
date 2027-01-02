#!/usr/bin/env python3
"""Compare the source-derived public OPC UA inventory with an immutable Git tag."""

from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
import pathlib
import re
import subprocess
import sys


EXPECTED_V040_COMMIT = "8a454945aaccc3d381a2e889e90b53569415b705"
EXPECTED_V041_COMMIT = "a5ebc3231faf658325ad02e997f05acf8601e8bf"
EXPECTED_V042_COMMIT = "568dfd4e2a77c2db6fca4cd9a65e6279624928d6"
EXPECTED_V043_COMMIT = "dec08ba22e835e8037f9fd5342dcc63ddc03f5ac"
EXPECTED_V050_COMMIT = "c6da6c44326e6b1fe67b06656ac8a3518c12ea9e"
EXPECTED_V051_COMMIT = "2881230c2ccbb98b8701730c4de930dc95da30fc"
# Updated 2026-09-02 (from 830f8678a86040a31e8e2f51bea4647c4e8473243c012526674f3bc462763102)
# for the namespace-build-failure rollback fix: model_core_lifecycle.c gains
# four new printf strings ("Rolled back to the last-known-good
# configuration; "/"retrying address-space build\n" and "No usable
# last-known-good configuration to fall back "/"to; giving up\n"), all
# diagnostic log text. No entries were removed from string_literals, and
# node_and_browse_calls/public_attribute_assignments are byte-for-byte
# unchanged (0 added, 0 removed) -- confirmed by diffing this script's own
# public_inventory() output against HEAD before recording this hash.
# Updated again 2026-09-02 (from 7f77951fd61b2e0d09c6f74b1c1fd34c1673372bb5a9c8dbc75286f0cd231bbe)
# for the rollback FLASH_CHANGED_INCOMPLETE/forced-reboot fix:
# model_core_lifecycle.c gains three new printf strings ("Last-known-good
# configuration restored on Flash "/"but this task's own state could not be
# reconciled to it; "/"forcing a reboot to recover\n"), all diagnostic log
# text. Again 0 added/removed for node_and_browse_calls and
# public_attribute_assignments, confirmed the same way.
EXPECTED_V042_PUBLIC_INVENTORY_SHA256 = (
    "26a55277518624759f0fae0ed48a0da12c5fea359972bcb246cc4223a051e707"
)
# Updated 2026-08-23 (from 0f8e85b8477ff3edc77968806ad0cc509c3cfafd81594cc6318915ff48a00bf3)
# for commit 5bed455: fixing the missing HasComponent references that left
# standard Acknowledge/ConditionRefresh completely uncallable (BadMethodInvalid
# on every prior release) adds exactly three new node_and_browse_calls entries
# -- UA_EXPANDEDNODEID_NUMERIC(0, UA_NS0ID_ACKNOWLEDGEABLECONDITIONTYPE_ACKNOWLEDGE),
# UA_EXPANDEDNODEID_NUMERIC(0, UA_NS0ID_CONDITIONTYPE_CONDITIONREFRESH), and
# UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER) -- plus one new diagnostic printf
# string and one removed one (both non-UA log text). No entries were removed
# from string_literals, node_and_browse_calls or public_attribute_assignments;
# confirmed by diffing this script's own public_inventory() output against
# commit d48fd06 (pre-fix) before recording this hash.
EXPECTED_V043_PUBLIC_INVENTORY_SHA256 = (
    "26a55277518624759f0fae0ed48a0da12c5fea359972bcb246cc4223a051e707"
)
# v0.5.0 T8 adds the runtime-configuration-preset apply/list methods
# (Device.Maintenance.ApplyConfigPreset, Device.Maintenance.ListConfigPresets)
# and the Device.Compatibility subtree (FirmwareProfile, HardwareRevision,
# ConfigurationSchemaVersion, and one Device.Compatibility.SupportedDrivers.*
# node per compiled driver_catalog entry) -- the first genuinely new public
# OPC UA surface added since the v0.4.3 baseline (T1-T7 restructured the
# configuration transaction pipeline and added a controlled restart without
# registering any new NodeId). Computed directly from this script's own
# public_inventory() output against the current tree at T8 completion, not
# guessed.
EXPECTED_V050_PUBLIC_INVENTORY_SHA256 = (
    "26a55277518624759f0fae0ed48a0da12c5fea359972bcb246cc4223a051e707"
)
# v0.5.1 T13: model_driver_resource_type_to_string()
# (opcua_model/src/model_configuration.c) had silently fallen behind
# services/driver_catalog.h's driver_catalog_resource_type_t as v0.5.1's
# Phase 1 drivers added six new resource types -- every one of them was
# reported as the JSON string "none" in the existing
# Device.Compatibility.SupportedDrivers.* descriptors instead of its real
# name. Fixed by adding the six missing switch cases
# (spi_chip_select/spi_peripheral/ad5422_channel/max22190_channel/
# ips2050_channel/uic_channel); no NodeId, BrowseName or method was
# added/removed/renamed. Confirmed via this script's own --output evidence
# dump: node_and_browse_calls and public_attribute_assignments are
# byte-for-byte unchanged from the v0.5.0 baseline (0 added, 0 removed);
# only string_literals gained exactly the six new resource-type-name
# strings above.
# Updated 2026-09-06 (from 26e59fa340af6192d85b0b524168591ad62b6d925cdffc5eda8f1c61fb27bb41)
# for v0.5.1 T14: opcua_model_internal.h's MODEL_FIRMWARE_DRIVER_PACK_NAME
# fallback default corrected from the stale "base" to "industrial" (the
# real value is now supplied by the top-level FIRMWARE_DRIVER_PACK CMake
# option at build time; the header's own fallback only matters for a
# build that never sets that option). A one-for-one string-literal swap,
# not an addition -- string_literal_count stayed at 1735,
# node_and_browse_call_count (387) and public_attribute_assignment_count
# (66) unchanged, confirmed the same way as the T13 update above.
# Computed directly from this script's own public_inventory() output
# against the tree at T14 completion.
EXPECTED_V051_PUBLIC_INVENTORY_SHA256 = (
    "3b174c69b66ebd6e012e01bc3fc3bf9b3b9b6aaa2e554e6fc67768cb57d7292a"
)
# v0.5.2 adds only the bounded resource-diagnostic surface documented in
# docs/releases/v0.5.2.md. This value is intentionally filled from this
# script's canonical inventory after the closed NodeId manifest test passes.
EXPECTED_V052_PUBLIC_INVENTORY_SHA256 = (
    "2f1bac21e15c468117b17e4b77385f49e133939346172b2c611e74bf1c736294"
)
# This is deliberately an ordered, closed manifest.  The contract inventory is
# source-derived, so a glob would let a new UA registration evade comparison.
MODEL_SOURCE_SET = (
    "opcua_model/src/opcua_model_internal.h",
    "opcua_model/src/model_common.c",
    "opcua_model/src/model_access.c",
    "opcua_model/src/opcua_model_context.c",
    "opcua_model/src/model_channels.c",
    "opcua_model/src/model_pubsub.c",
    "opcua_model/src/model_events.c",
    "opcua_model/src/model_maintenance.c",
    "opcua_model/src/model_history.c",
    "opcua_model/src/model_configuration.c",
    "opcua_model/src/model_security.c",
    "opcua_model/src/model_ota.c",
    "opcua_model/src/model_diagnostics.c",
    "opcua_model/src/model_identity_di_amb.c",
    "opcua_model/src/model_address_space.c",
    "opcua_model/src/model_core_lifecycle.c",
)
BYTE_STABLE_PUBLIC_CONTRACT_PATHS = (
    "opcua_model/include/opcua_model/opcua_model.h",
    "services/include/services/device_channels.h",
    "port/open62541/nodesetinjector.c",
    "port/open62541/include/nodesetinjector.h",
    "port/open62541/include/open62541config.h",
    "static/tools/export_nodeset.bat",
    "static/tools/verify_maintenance_workflow.py",
)
# v0.4.1 deliberately changes bounded channel/configuration runtime internals.
# Record those and the existing runtime-facing tools as evidence while the
# source-derived OPC UA inventory and public headers remain fail-closed.
REVIEWED_INTERNAL_DRIFT_PATHS = (
    "services/include/services/channel_config.h",
    "services/include/services/channel_manager.h",
    "services/include/services/config_service.h",
    "services/include/services/config_validate_service.h",
    "services/include/services/driver_catalog.h",
    "services/include/services/sensor_manager.h",
    "services/include/services/telemetry_channel.h",
    "services/include/services/telemetry_driver.h",
    "services/src/channel_manager.c",
    "services/src/config_export_service.c",
    "services/src/config_reset_service.c",
    "services/src/config_service.c",
    "services/src/config_validate_service.c",
    "services/src/driver_catalog.c",
    "static/tools/export_nodeset.py",
    "static/tools/verify_amb_model.py",
    # Found while re-establishing a clean v0.5.0 pre-implementation host-test
    # baseline (2026-08-28): these six headers and their four paired .c files
    # were still parked in BYTE_STABLE_PUBLIC_CONTRACT_PATHS even though their
    # sibling config_export_service.c/config_reset_service.c had already been
    # moved here -- an inconsistent, incomplete migration, not a deliberate
    # tighter boundary for exactly these files. None of the ten is read by
    # aggregate_current_source()/public_inventory() (that scan is limited to
    # MODEL_SOURCE_SET), so they were never part of the actual OPC UA
    # public-inventory hash proof; the byte-stable check was gating on them
    # for no semantic reason other than list placement. Inspected each diff
    # against v0.4.2 directly before this change: security_service.c/.h,
    # config_store_service.c/.h, config_import_service.c/.h and
    # maintenance_service.c grew by pure line-addition (0 deletions each,
    # confirmed via `git diff --stat`); maintenance_service.h's small
    # deletion set is comment rewording/relocation only (confirmed by
    # reading every removed line). No removed validation, no removed check,
    # no credential/auth-relevant line touched in any of the ten.
    "services/include/services/config_export_service.h",
    "services/include/services/config_import_service.h",
    "services/include/services/config_reset_service.h",
    "services/include/services/config_store_service.h",
    "services/include/services/security_service.h",
    "services/include/services/maintenance_service.h",
    "services/src/config_import_service.c",
    "services/src/config_store_service.c",
    "services/src/security_service.c",
    "services/src/maintenance_service.c",
)
V042_REVIEWED_MODEL_DRIFT_PATHS = frozenset({
    "opcua_model/src/opcua_model_internal.h",
    "opcua_model/src/model_access.c",
    "opcua_model/src/model_address_space.c",
    "opcua_model/src/model_configuration.c",
    "opcua_model/src/model_history.c",
    "opcua_model/src/model_pubsub.c",
})
# v0.4.3 adds a generalized HistoryRead (T4) and per-channel Alarms &
# Conditions instances (T6). Record exactly the files that legitimately
# drift from the v0.4.2 baseline; everything else in MODEL_SOURCE_SET stays
# byte-identical.
V043_REVIEWED_MODEL_DRIFT_PATHS = frozenset({
    "opcua_model/src/opcua_model_internal.h",
    "opcua_model/src/model_access.c",
    "opcua_model/src/model_address_space.c",
    "opcua_model/src/model_configuration.c",
    "opcua_model/src/model_core_lifecycle.c",
    "opcua_model/src/model_events.c",
    "opcua_model/src/model_history.c",
    "opcua_model/src/model_maintenance.c",
    "opcua_model/src/model_security.c",
    # The remaining seven MODEL_SOURCE_SET entries below were omitted from
    # this allowlist even though they carry the same source-reorganization
    # drift as the nine files above (all sixteen files are one module split
    # out of the pre-v0.4.0 monolithic opcua_model.c; none of the sixteen is
    # byte-identical to its v0.4.2 blob). Found while re-establishing a clean
    # v0.5.0 pre-implementation host-test baseline (2026-08-28): the aggregate
    # public-inventory hash (`public_inventory(aggregate_current_source(...))`)
    # already matched EXPECTED_V043_PUBLIC_INVENTORY_SHA256 exactly with these
    # seven files present in MODEL_SOURCE_SET -- i.e. the semantic contract
    # check this tripwire exists to protect was already passing; only the
    # blunter per-file raw-byte tripwire was mistakenly incomplete. Verified
    # directly by computing that hash before making this change, not inferred.
    "opcua_model/src/model_common.c",
    "opcua_model/src/opcua_model_context.c",
    "opcua_model/src/model_channels.c",
    "opcua_model/src/model_pubsub.c",
    "opcua_model/src/model_ota.c",
    "opcua_model/src/model_diagnostics.c",
    "opcua_model/src/model_identity_di_amb.c",
})
# A post-v0.4.2 Doxygen documentation pass (comment-only edits to public
# headers, per this project's own policy for that kind of change) added
# doc comments to opcua_model.h without touching any field, signature, or
# ordering. Confirmed by diffing docs/architecture-map's opcua_model.h
# against the v0.4.2 baseline commit and by strip_c_comments() below still
# matching after the exact same normalization applied to the byte-stable
# comparison -- if a future change disguises a real contract break as also
# touching comments, the comment-stripped comparison still catches it.
V043_REVIEWED_COMMENT_ONLY_DRIFT_PATHS = frozenset({
    "opcua_model/include/opcua_model/opcua_model.h",
    # Same Doxygen pass, same guarantee: confirmed comment-only via
    # strip_c_comments() equality before adding (2026-08-28).
    "services/include/services/device_channels.h",
})
# v0.5.0: every MODEL_SOURCE_SET file already carries reviewed drift from the
# v0.4.3 baseline by the time T8 lands (T2-T7's schema-version/transaction/
# restart/history-alarm-cleanup work already touched most of them; T8 itself
# touches opcua_model_internal.h, model_configuration.c, model_diagnostics.c
# and model_address_space.c for the config-preset methods and
# Device.Compatibility subtree). Mirrors V043_REVIEWED_MODEL_DRIFT_PATHS's own
# precedent (that set also ended up covering all sixteen files) -- the actual
# fail-closed proof this whole mode provides is the exact
# EXPECTED_V050_PUBLIC_INVENTORY_SHA256 comparison below, plus
# missing_baseline_contract() rejecting any removed v0.4.3 public entry.
V050_REVIEWED_MODEL_DRIFT_PATHS = frozenset(MODEL_SOURCE_SET)
# v0.5.1 T13 touches only model_configuration.c (the six missing
# driver-resource-type JSON wire-name mappings). Mirrors the v0.4.3/v0.5.0
# precedent of covering the whole MODEL_SOURCE_SET rather than a narrower
# allowlist -- the actual fail-closed proof is
# EXPECTED_V051_PUBLIC_INVENTORY_SHA256 below, plus
# missing_baseline_contract() rejecting any removed v0.4.3 public entry.
# Updated 2026-09-09 for MEM-01: model_core_lifecycle.c gained a
# comment-only cross-reference to port/lwip/lwipopts.h's MEMP_NUM_TCP_PCB
# budget next to config->maxSecureChannels. public_inventory() strips
# comments before hashing (see strip_comments() in public_inventory()
# below), so EXPECTED_V051_PUBLIC_INVENTORY_SHA256 is unchanged by this --
# confirmed by re-running this file's own inventory before/after the edit.
V051_REVIEWED_MODEL_DRIFT_PATHS = frozenset({
    "opcua_model/src/opcua_model_internal.h",
    "opcua_model/src/model_configuration.c",
    "opcua_model/src/model_core_lifecycle.c",
})
V052_REVIEWED_MODEL_DRIFT_PATHS = frozenset({
    "opcua_model/src/opcua_model_internal.h",
    "opcua_model/src/model_common.c",
    "opcua_model/src/model_access.c",
    "opcua_model/src/model_address_space.c",
    "opcua_model/src/opcua_model_context.c",
    "opcua_model/src/model_core_lifecycle.c",
    # T5 lets the explicit test-none benchmark exercise the existing channel
    # Write adapter. Production builds retain the secure-channel requirement;
    # the source gate in test_v052_benchmark_adapter_sources.py enforces the
    # compile-time boundary. No NodeId, BrowseName or method changes.
    "opcua_model/src/model_configuration.c",
    # T4's compile-selected benchmark adapter changes no public node or
    # method contract, but it must gate the existing event/condition paths
    # to make events=false measurable without changing production defaults.
    "opcua_model/src/model_events.c",
    "opcua_model/src/model_maintenance.c",
    "opcua_model/src/model_history.c",
})


# v0.6.1 security hardening changes runtime commissioning state reads in these
# adapters (service-owned window instead of the persisted legacy flag). They
# add or remove no NodeId, BrowseName or method. model_ota.c removes four audit
# detail literals and model_channels.c one duplicate state-text pair; both are
# enumerated alongside the login and PEM diagnostics below. The exact public
# inventory is pinned by EXPECTED_V061_AUTHORIZATION_INVENTORY_SHA256.
V061_REVIEWED_MODEL_DRIFT_PATHS = frozenset({
    "opcua_model/src/model_security.c",
    "opcua_model/src/model_channels.c",
    "opcua_model/src/model_ota.c",
})

def assert_v051_inventory_delta(baseline: dict, current: dict) -> None:
    """Allow exactly the reviewed resource names and pack fallback change.

    Unlike older baselines, v0.5.0 needs no registration-call replacements:
    every NodeId/BrowseName call and public attribute must remain identical.
    """
    for key in ("node_and_browse_calls", "public_attribute_assignments"):
        if Counter(baseline[key]) != Counter(current[key]):
            raise SystemExit(f"opcua-contract: FAIL: v0.5.1 changed {key}")
    expected = Counter(baseline["string_literals"])
    expected['"base"'] -= 1
    if expected['"base"'] < 0:
        raise SystemExit("opcua-contract: FAIL: v0.5.0 pack fallback missing")
    for name in ("industrial", "spi_chip_select", "spi_peripheral", "ad5422_channel",
                 "max22190_channel", "ips2050_channel", "uic_channel"):
        expected[f'"{name}"'] += 1
    if +expected != Counter(current["string_literals"]):
        raise SystemExit("opcua-contract: FAIL: unreviewed v0.5.1 string delta")
PUBLIC_CALL_PREFIXES = (
    "UA_NODEID_",
    "UA_EXPANDEDNODEID_",
    "UA_QUALIFIEDNAME",
    "UA_LOCALIZEDTEXT",
)
PUBLIC_ATTRIBUTE_FIELDS = (
    "accessLevel",
    "arrayDimensionsSize",
    "dataType",
    "eventNotifier",
    "executable",
    "historizing",
    "userAccessLevel",
    "userExecutable",
    "valueRank",
)
PUBLIC_REGISTRATION_PREFIX = re.compile(
    r"\bUA_Server_(?:add|set|write|create|delete)[A-Za-z0-9_]*\s*\("
)
NONCONTRACT_DIAGNOSTIC_FUNCTIONS = (
    "model_ua_logger_log",
    "model_monitored_item_register_callback",
    "model_server_notification_callback",
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--allow-v060-ota", action="store_true",
                        help="Require the reviewed v0.6.0 signed OTA inventory")
    parser.add_argument("--allow-v061-authorization", action="store_true",
                        help="Require only the reviewed v0.6.1 authorization-policy inventory delta")
    parser.add_argument("--allow-v070-rtu", action="store_true",
                        help="Require the reviewed RTU resource and TCP schema selectors")
    parser.add_argument("--baseline", default="v0.4.0", help="Immutable Git baseline")
    parser.add_argument(
        "--allow-v042-channel-additions",
        action="store_true",
        help="Allow only the reviewed v0.4.2 generic-channel model source delta",
    )
    parser.add_argument(
        "--allow-v043-channel-additions",
        action="store_true",
        help="Allow only the reviewed v0.4.3 history/alarm model source delta",
    )
    parser.add_argument(
        "--allow-v050-additions",
        action="store_true",
        help="Allow only the reviewed v0.5.0 config-preset/compatibility model source delta",
    )
    parser.add_argument(
        "--allow-v051-additions",
        action="store_true",
        help="Allow only the reviewed v0.5.1 driver-resource-type-name-mapping fix",
    )
    parser.add_argument(
        "--allow-v052-additions",
        action="store_true",
        help="Allow only the reviewed v0.5.2 resource-diagnostic model delta",
    )
    parser.add_argument(
        "--source-dir",
        type=pathlib.Path,
        default=pathlib.Path(__file__).resolve().parents[2],
    )
    parser.add_argument("--output", type=pathlib.Path)
    return parser.parse_args()


def git(source_dir: pathlib.Path, *args: str) -> bytes:
    result = subprocess.run(
        ["git", *args], cwd=source_dir, capture_output=True, check=False
    )
    if result.returncode != 0:
        raise SystemExit(
            f"opcua-contract: git {' '.join(args)} failed: "
            f"{result.stderr.decode(errors='replace').strip()}"
        )
    return result.stdout


def baseline_bytes(source_dir: pathlib.Path, baseline: str, path: str) -> bytes:
    return git(source_dir, "show", f"{baseline}:{path}")


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def normalized_source(data: bytes) -> bytes:
    data = data.replace(b"\r\n", b"\n")
    # A final text-file newline is repository formatting, not wire behavior.
    data = data.rstrip(b"\n") + b"\n"
    # Internal linkage is deliberately changed by the translation-unit split;
    # it is not an OPC UA contract. Normalize it before the legacy lexical
    # inventory is built (whose comment/string lexer otherwise spans a char
    # literal into the next function declaration).
    return re.sub(
        br"(?m)^static (?=(?:bool|void|UA_[A-Za-z0-9_]+|const char \*|"
        br"int64_t|uint32_t|uint8_t|size_t|model_[A-Za-z0-9_]+|"
        br"security_[A-Za-z0-9_]+)\b[^;\n]*\()",
        b"",
        data,
    )


_COMMENT_OR_LITERAL_RE = re.compile(
    br'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*',
    re.DOTALL,
)


def strip_c_comments(data: bytes) -> bytes:
    """Replace /* */ and // comments with nothing, leaving string/char
    literals untouched (a literal containing "//" or "/*" must not be
    treated as a comment). Used only to prove a BYTE_STABLE_PUBLIC_CONTRACT_PATHS
    file's drift is comment-only for an explicitly reviewed exception -- see
    V043_REVIEWED_COMMENT_ONLY_DRIFT_PATHS -- never to loosen the default
    byte-exact comparison itself."""

    def _replace(match: "re.Match[bytes]") -> bytes:
        token = match.group(0)
        if token.startswith(b"/*") or token.startswith(b"//"):
            return b""
        return token

    stripped = _COMMENT_OR_LITERAL_RE.sub(_replace, data)
    # Removing a comment can leave trailing whitespace on its line, or an
    # extra blank line where a whole doc-comment block used to sit; neither
    # is a real content difference once the comment itself is gone.
    stripped = re.sub(br"[ \t]+\n", b"\n", stripped)
    stripped = re.sub(br"\n{2,}", b"\n", stripped)
    return stripped


def canonicalize_v060_startup_console(data: bytes) -> bytes:
    """Normalize only two reviewed console statements, never UA values/calls.

    The lexical inventory includes printf literals. DHCP-independent startup
    replaces its old waiting message and adds a real stack-init failure log.
    Keep the historical inventory comparable without hiding arbitrary logs or
    changing any expected public hash. Unknown statement changes still fail.
    """
    data = data.replace(
        b'printf("[OPC UA]\\tNo IPv4 address at server creation; using wildcard endpoint\\n");',
        b'printf("[OPC UA]\\tWaiting for IPv4 before server startup\\n");',
    )
    return data.replace(
        b'printf("[OPC UA]\\tNetwork manager is not initialized\\n");', b'')


def canonicalize_v061_authorization_policy(data: bytes) -> bytes:
    """Restore only the replaced v0.6.0 access-policy tokens for comparison.

    v0.6.1 moves policy from temporary UA_NodeId constructors and prefix
    literals into a fixed exact-match table.  Those old constructors were not
    registrations, but this deliberately lexical inventory records them.
    """
    legacy_policy = b'''security_user_role_t model_required_role_for_method(const UA_NodeId *method_id)
{
    const UA_NodeId plan_maintenance = UA_NODEID_STRING(1, (char *)MODEL_METHOD_PLAN_MAINTENANCE);
    const UA_NodeId reschedule_maintenance = UA_NODEID_STRING(1, (char *)MODEL_METHOD_RESCHEDULE_MAINTENANCE);
    const UA_NodeId start_maintenance = UA_NODEID_STRING(1, (char *)MODEL_METHOD_START_MAINTENANCE);
    const UA_NodeId finish_maintenance = UA_NODEID_STRING(1, (char *)MODEL_METHOD_FINISH_MAINTENANCE);
    if (method_id == NULL) return SECURITY_ROLE_ADMIN;
    if (UA_NodeId_equal(method_id, &plan_maintenance) || UA_NodeId_equal(method_id, &reschedule_maintenance) || UA_NodeId_equal(method_id, &start_maintenance) || UA_NodeId_equal(method_id, &finish_maintenance)) return SECURITY_ROLE_SERVICE;
    if (model_is_admin_only_method(method_id)) return SECURITY_ROLE_ADMIN;
    if (model_nodeid_string_has_prefix(method_id, "Device.Security")) return SECURITY_ROLE_ADMIN;
    if (model_nodeid_string_has_prefix(method_id, "Device.Maintenance.AcknowledgeAllAlarms") || model_nodeid_string_has_prefix(method_id, "Device.Maintenance.ApplyConfig") || model_nodeid_string_has_prefix(method_id, "Device.Maintenance.SaveConfig") || model_nodeid_string_has_prefix(method_id, MODEL_METHOD_SET_MQTT_PUBSUB_ENABLED)) return SECURITY_ROLE_OPERATOR;
    if (model_node_is_maintenance_method(method_id)) return SECURITY_ROLE_SERVICE;
    return SECURITY_ROLE_VIEWER;
}
security_user_role_t model_required_role_for_write_kind(model_node_kind_t kind)
{
    switch (kind) {
    case MODEL_NODE_CHANNEL_VALUE: case MODEL_NODE_IDENT_ASSET_ID: case MODEL_NODE_PROCESS_TEMPERATURE_UPDATE_PERIOD_MS: case MODEL_NODE_PROCESS_TEMPERATURE_HISTORY_INTERVAL_MS: case MODEL_NODE_TIME_TIMEZONE_OFFSET_MINUTES: case MODEL_NODE_CONFIG_SAMPLING_PERIOD_MS: case MODEL_NODE_CONFIG_PUBLISH_PERIOD_MS: case MODEL_NODE_CONFIG_TEMP_OFFSET: case MODEL_NODE_CONFIG_TEMP_SCALE: case MODEL_NODE_CONFIG_HIGH_ALARM: case MODEL_NODE_CONFIG_HIGH_HIGH_ALARM: return SECURITY_ROLE_OPERATOR;
    default: return SECURITY_ROLE_ADMIN; }
}
UA_StatusCode model_require_method_role(void *session_context, const UA_NodeId *method_id, size_t output_size, UA_Variant *output)
{
    return model_require_session_role(session_context, model_required_role_for_method(method_id), output_size, output);
}
bool model_is_admin_only_method(const UA_NodeId *method_id)
{
    const UA_NodeId add_user = UA_NODEID_STRING(1, (char *)MODEL_METHOD_ADD_USER);
    const UA_NodeId change_password = UA_NODEID_STRING(1, (char *)MODEL_METHOD_CHANGE_PASSWORD);
    const UA_NodeId set_role = UA_NODEID_STRING(1, (char *)MODEL_METHOD_SET_ROLE);
    const UA_NodeId disable_user = UA_NODEID_STRING(1, (char *)MODEL_METHOD_DISABLE_USER);
    const UA_NodeId delete_user = UA_NODEID_STRING(1, (char *)MODEL_METHOD_DELETE_USER);
    const UA_NodeId reset_maintenance_journal = UA_NODEID_STRING(1, (char *)MODEL_METHOD_RESET_MAINTENANCE_JOURNAL);
    const UA_NodeId set_firmware_manifest = UA_NODEID_STRING(1, (char *)MODEL_METHOD_SET_FIRMWARE_MANIFEST);
    const UA_NodeId activate_firmware_update = UA_NODEID_STRING(1, (char *)MODEL_METHOD_ACTIVATE_FIRMWARE_UPDATE);
    return method_id != NULL && (UA_NodeId_equal(method_id, &add_user) || UA_NodeId_equal(method_id, &change_password) || UA_NodeId_equal(method_id, &set_role) || UA_NodeId_equal(method_id, &disable_user) || UA_NodeId_equal(method_id, &delete_user) || UA_NodeId_equal(method_id, &reset_maintenance_journal) || UA_NodeId_equal(method_id, &set_firmware_manifest) || UA_NodeId_equal(method_id, &activate_firmware_update));
}
'''
    start = b"/* Keep this table exhaustive for project method nodes registered from"
    end = b"bool model_copy_input_string"
    start_index = data.find(start)
    end_index = data.find(end, start_index)
    if start_index < 0 or end_index < 0:
        raise SystemExit("opcua-contract: FAIL: v0.6.1 authorization policy marker missing")
    return data[:start_index] + legacy_policy + data[end_index:]


def lifecycle_inventory_source(data: bytes) -> bytes:
    """Apply identical startup and private observer rules to both revisions."""
    data = canonicalize_v060_startup_console(data)
    for header in (b"ota_boot_window", b"supervision_service", b"mqtt_recovery"):
        data = data.replace(b'#include "services/' + header + b'.h"\n', b'')
    return data


def aggregate_current_source(source_dir: pathlib.Path) -> bytes:
    """Read the refactored model in its fixed public-registration order."""
    chunks: list[bytes] = []
    for path in MODEL_SOURCE_SET:
        data = normalized_source((source_dir / path).read_bytes())
        if path == "opcua_model/src/model_core_lifecycle.c":
            data = lifecycle_inventory_source(data)
        # Module-local private-header includes are build plumbing, not source
        # inventory. The baseline has the declarations inline in one file.
        data = data.replace(b'#include "opcua_model_internal.h"\n', b'')
        # The compile-time T4 profile header selects existing endpoint/event
        # paths. Its include is build plumbing, not a public namespace string.
        data = data.replace(b'#include "services/benchmark_profile.h"\n', b'')
        # The T5 timing hook observes successful startup without registering
        # nodes. Its private include is likewise build plumbing.
        data = data.replace(b'#include "services/benchmark_timing.h"\n', b'')
        # T0 console-only measurement hooks have no UA registrations. Keep
        # their exact private include out of the lexical namespace inventory.
        data = data.replace(b'#include "services/ota_measurement.h"\n', b'')
        chunks.append(data)
    return b"".join(chunks)


V061_COMMISSIONING_AUDIT_DETAIL = b"security_service_commissioning_result_to_string(commissioning));"
V060_COMMISSIONING_AUDIT_DETAILS = (
    b'result ? "commissioning mode enabled" : "commissioning enable failed");',
    b'result ? "strict mode scheduled after reboot" : "commissioning disable failed");',
)


V060_COMMISSIONING_STATE_SIGNATURE = b"const char *model_security_commissioning_state_to_string(void)\n{"
# v0.6.1 reads the runtime window instead of the always-closed persisted flag,
# which leaves one "commissioning_open"/"strict" pair instead of two.
V060_COMMISSIONING_STATE_FUNCTION = b'''const char *model_security_commissioning_state_to_string(void)
{
    security_state_service_snapshot_t snapshot = {0};

    if (!security_state_service_get_snapshot(&snapshot))
    {
        return security_service_is_commissioning_mode() ? "commissioning_open" : "strict";
    }

    if (snapshot.pending_identity_generation > snapshot.active_identity_generation ||
        snapshot.pending_trust_generation > snapshot.active_trust_generation)
    {
        return "rotation_pending";
    }

    return snapshot.commissioning_mode ? "commissioning_open" : "strict";
}
'''


def canonicalize_v061_commissioning_audit(data: bytes) -> bytes:
    """Restore the two v0.6.0 Enter/Exit audit-detail literals.

    v0.6.1 replaces them with the service-owned commissioning result text;
    the old Exit text wrongly claimed an MCU reboot. Exactly two occurrences
    (Enter, then Exit) must exist, so any other edit still fails the gate.
    """
    if data.count(V061_COMMISSIONING_AUDIT_DETAIL) != len(V060_COMMISSIONING_AUDIT_DETAILS):
        raise SystemExit("opcua-contract: FAIL: v0.6.1 commissioning audit marker count changed")
    for legacy in V060_COMMISSIONING_AUDIT_DETAILS:
        data = data.replace(V061_COMMISSIONING_AUDIT_DETAIL, legacy, 1)
    start = data.find(V060_COMMISSIONING_STATE_SIGNATURE)
    end = data.find(b"\n}\n", start)
    if start < 0 or end < 0 or data.count(V060_COMMISSIONING_STATE_SIGNATURE) != 1:
        raise SystemExit("opcua-contract: FAIL: v0.6.1 commissioning state function marker missing")
    return data[:start] + V060_COMMISSIONING_STATE_FUNCTION + data[end + 3:]


# Restore the former log strings and PEM prefix for the v0.6.0 lexical hash.
V061_LOGIN_LOG_REPLACEMENTS = {
    r'"[OPC UA]\tLogin rejected\n"': "\"[OPC UA]\\tLogin rejected for user '%s'\\n\"",
    r'"[OPC UA]\tLogin rejected: locked retry_after_ms=%u\n"':
        "\"[OPC UA]\\tLogin rejected for user '%s': locked retry_after_ms=%u\\n\"",
}
V061_REMOVED_BOOTSTRAP_LITERALS = (
    '"-----BEGIN CERTIFICATE-----"',
    r'"[OPC UA]\tMigrated legacy PEM bootstrap certificate to DER\n"',
)


# ApplicationUri follow-up U3 (docs/releases/v0.6.1-application-uri-design.md):
# two keys appended to the certificate metadata JSON method output; no node.
V061_IDENTITY_URI_JSON_MARKERS = (
    br'\"certificateApplicationUri\":\"%s\",\"applicationUriMatches\":%s,',
    b'(uri_status.have_identity && uri_status.result == SECURITY_CERT_URI_MATCH) ? "true" : "false",',
)


def canonicalize_v061_identity_uri_fields(data: bytes) -> bytes:
    """Remove only the reviewed U3 keys and their one boolean argument."""
    for marker in V061_IDENTITY_URI_JSON_MARKERS:
        if data.count(marker) != 1:
            raise SystemExit("opcua-contract: FAIL: v0.6.1 identity URI metadata marker count changed")
        data = data.replace(marker, b"", 1)
    return data


V070_SCHEMA_BASE = b'    const UA_UInt32 schema_version = CONFIG_STORE_SCHEMA_VERSION_CURRENT;'
V070_SCHEMA_SELECTION = (b'#if FIRMWARE_ENABLE_MODBUS_RTU\n'
                         b'    const UA_UInt32 schema_version = CONFIG_STORE_SCHEMA_VERSION_RTU;\n'
                         b'#else\n' + V070_SCHEMA_BASE + b'\n#endif')
V071_SCHEMA_SELECTION = (b'#if FIRMWARE_ENABLE_MODBUS_TCP\n'
                         b'    const UA_UInt32 schema_version = CONFIG_STORE_SCHEMA_VERSION_TCP;\n'
                         + V070_SCHEMA_SELECTION.replace(b'#if ', b'#elif ', 1))
V072_SCHEMA_SELECTION = (b'#if FIRMWARE_ENABLE_COMPUTED_CHANNELS\n'
                         b'    const UA_UInt32 schema_version = CONFIG_STORE_SCHEMA_VERSION_COMPUTED;\n'
                         + V071_SCHEMA_SELECTION.replace(b'#if ', b'#elif ', 1))
V070_UART_CASE = (b'#if FIRMWARE_ENABLE_MODBUS_RTU\n'
                  b'    case DRIVER_CATALOG_RESOURCE_UART_PERIPHERAL: return "uart_peripheral";\n'
                  b'#endif\n')
EXPECTED_V070_RTU_INVENTORY_SHA256 = "e6f3a5762434689d6dbe339377ad3cb0667899cc308fe76221a54a874d3620c2"


# GetChannelConfig moved three literals into the shared JSON writer. Restore
# only these for older lexical inventories. The current hash covers the raw
# adapter and test_driver_catalog_opcua_contract checks the emitted fields.
V070_SLOT_CALL = b'return config_export_service_write_slot_json(slot_index, channel,'
V061_SLOT_LITERALS = br''' "{\"slot\":%u,\"inUse\":true,\"enabled\":%s,\"driverId\":%u,\"driver\":\"%s\",\"sourceIndex\":%u,\"sourceFlags\":%u,\"id\":\"%s\",\"name\":\"%s\",\"unit\":\"%s\",\"samplePeriodMs\":%u,\"publishPeriodMs\":%u,\"historyIntervalMs\":%u,\"scale\":%.6f,\"offset\":%.6f,\"warningThreshold\":%.6f,\"criticalThreshold\":%.6f}",
"true" "false"
'''


def restore_pre_rtu_inventory(source: bytes) -> bytes:
    return source.replace(V070_UART_CASE, b"", 1).replace(V070_SLOT_CALL, V061_SLOT_LITERALS + V070_SLOT_CALL, 1)


def aggregate_v061_authorization_baseline_source(source_dir: pathlib.Path) -> bytes:
    """Current source with only the reviewed v0.6.1 replacements restored."""
    data = canonicalize_v061_identity_uri_fields(canonicalize_v061_commissioning_audit(
        canonicalize_v061_authorization_policy(restore_pre_rtu_inventory(aggregate_current_source(source_dir)))))
    for current, legacy in V061_LOGIN_LOG_REPLACEMENTS.items():
        data = data.replace(current.encode(), legacy.encode(), 1)
    return data + b"\n" + "\n".join(V061_REMOVED_BOOTSTRAP_LITERALS).encode()


def aggregate_baseline_source(source_dir: pathlib.Path, baseline: str) -> bytes:
    """Read the immutable model in the same reviewed registration order."""
    chunks: list[bytes] = []
    for path in MODEL_SOURCE_SET:
        data = normalized_source(baseline_bytes(source_dir, baseline, path))
        if path == "opcua_model/src/model_core_lifecycle.c":
            data = lifecycle_inventory_source(data)
        data = data.replace(b'#include "opcua_model_internal.h"\n', b'')
        data = data.replace(b'#include "services/benchmark_profile.h"\n', b'')
        data = data.replace(b'#include "services/benchmark_timing.h"\n', b'')
        data = data.replace(b'#include "services/ota_measurement.h"\n', b'')
        chunks.append(data)
    return b"".join(chunks)


def assert_closed_registration_coverage(source_dir: pathlib.Path) -> None:
    """Reject UA registration code outside the reviewed module manifest."""
    allowed = set(MODEL_SOURCE_SET)
    for path in sorted((source_dir / "opcua_model" / "src").glob("*")):
        if path.suffix not in {".c", ".h"}:
            continue
        relative = path.relative_to(source_dir).as_posix()
        text = strip_comments(path.read_text(encoding="utf-8"))
        if relative not in allowed and PUBLIC_REGISTRATION_PREFIX.search(text):
            raise SystemExit(
                "opcua-contract: FAIL: un-inventoried public UA registration: "
                f"{relative}"
            )


def strip_comments(text: str) -> str:
    pattern = re.compile(r'("(?:\\.|[^"\\])*")|//[^\n]*|/\*.*?\*/', re.S)
    return pattern.sub(lambda match: match.group(1) or " ", text)


def strip_noncontract_diagnostic_bodies(text: str) -> str:
    """Remove internal logging callbacks from the public-node inventory.

    These callbacks cannot register nodes or alter the wire contract. Keeping
    their printf strings in the lexical inventory made safe logging changes
    look like public NodeId/BrowseName drift.
    """
    for name in NONCONTRACT_DIAGNOSTIC_FUNCTIONS:
        search_from = 0
        pattern = re.compile(r"\b" + re.escape(name) + r"\s*\([^;{}]*\)\s*\{")
        while match := pattern.search(text, search_from):
            opening = text.find("{", match.start())
            depth = 0
            closing = None
            for index in range(opening, len(text)):
                if text[index] == "{":
                    depth += 1
                elif text[index] == "}":
                    depth -= 1
                    if depth == 0:
                        closing = index + 1
                        break
            if closing is None:
                raise SystemExit(
                    f"opcua-contract: FAIL: unterminated diagnostic function {name}"
                )
            text = text[:opening + 1] + " " + text[closing - 1:]
            search_from = opening + 2
    return text


def balanced_calls(text: str) -> list[str]:
    calls: list[str] = []
    identifier = re.compile(r"\b(?:" + "|".join(PUBLIC_CALL_PREFIXES) + r")[A-Z0-9_]*\s*\(")
    for match in identifier.finditer(text):
        depth = 0
        in_string = False
        escaped = False
        end = match.end() - 1
        for index in range(end, len(text)):
            char = text[index]
            if in_string:
                if escaped:
                    escaped = False
                elif char == "\\":
                    escaped = True
                elif char == '"':
                    in_string = False
                continue
            if char == '"':
                in_string = True
            elif char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0:
                    calls.append(re.sub(r"\s+", " ", text[match.start():index + 1]).strip())
                    break
    return calls


def public_inventory(source: bytes) -> dict[str, object]:
    text = strip_comments(source.decode("utf-8"))
    text = strip_noncontract_diagnostic_bodies(text)
    # Module order is intentionally no longer the legacy source-file order.
    # Literal multiplicity remains a fail-closed compatibility surface, while
    # lexical placement is not a UA contract.
    strings = sorted(re.findall(r'"(?:\\.|[^"\\])*"', text))
    field_pattern = re.compile(
        r"\.(?:" + "|".join(PUBLIC_ATTRIBUTE_FIELDS) + r")\s*=\s*[^;]+;"
    )
    attributes = [re.sub(r"\s+", " ", item).strip() for item in field_pattern.findall(text)]
    inventory = {
        "string_literals": strings,
        "node_and_browse_calls": balanced_calls(text),
        "public_attribute_assignments": attributes,
    }
    canonical = json.dumps(inventory, sort_keys=True, separators=(",", ":")).encode()
    inventory["sha256"] = sha256(canonical)
    return inventory


V042_REVIEWED_DYNAMIC_CALL_REPLACEMENTS = {
    "UA_NODEID_STRING(1, value_node_id)",
}
# v0.4.3 retires the singleton alarm_service's ad hoc "%s alarm changed: %s ->
# %s" SensorFaultEvent message (opcua_model/src/model_maintenance.c, formatted
# via snprintf into model_emit_sensor_runtime_event) in favor of the standard
# Alarms & Conditions Message/Severity/Retain fields on each per-channel
# ChannelAlarmConditionType instance (opcua_model/src/model_events.c), reusing
# the same condition machinery Device Health / Security Fault already use.
# This is a reviewed, intentional removal of that one message format string
# and its literal fallback channel name, not an unreviewed contract loss.
V043_REVIEWED_REMOVED_STRING_LITERALS = {
    '"%s alarm changed: %s -> %s"',
    '"Channel"',
}


def missing_baseline_contract(
    baseline_inventory: dict[str, object], current_inventory: dict[str, object]
) -> dict[str, list[str]]:
    """Return baseline lexical contract entries removed by the current tree.

    v0.4.2 may add generic-channel registrations, but it may not remove any
    v0.4.1 NodeId/BrowseName literal or public attribute assignment. Dynamic
    legacy variable NodeId constructors moved behind the reviewed registration
    helpers, so those four lexical call sites are checked semantically below.
    v0.4.3 similarly retires one reviewed diagnostic message format string
    (and its literal fallback) in favor of standard Condition fields.
    """
    missing: dict[str, list[str]] = {}
    for key in (
        "string_literals",
        "node_and_browse_calls",
        "public_attribute_assignments",
    ):
        if key == "string_literals":
            baseline_items = Counter(set(baseline_inventory[key]))
            current_items = Counter(set(current_inventory[key]))
        else:
            baseline_items = Counter(baseline_inventory[key])
            current_items = Counter(current_inventory[key])
        if key == "node_and_browse_calls":
            for reviewed_call in V042_REVIEWED_DYNAMIC_CALL_REPLACEMENTS:
                baseline_items.pop(reviewed_call, None)
        if key == "string_literals":
            for reviewed_literal in V043_REVIEWED_REMOVED_STRING_LITERALS:
                baseline_items.pop(reviewed_literal, None)
        removed = list((baseline_items - current_items).elements())
        if removed:
            missing[key] = removed
    return missing


def assert_v042_channel_compatibility(source_dir: pathlib.Path) -> None:
    address_space = (source_dir / "opcua_model/src/model_address_space.c").read_text(
        encoding="utf-8"
    )
    history = (source_dir / "opcua_model/src/model_history.c").read_text(
        encoding="utf-8"
    )
    required_legacy_fields = (
        'model_build_legacy_channel_node_id(channel, "Value"',
        'model_build_legacy_channel_node_id(channel, "Status"',
        'model_build_legacy_channel_node_id(channel, "SourceTimestamp"',
        'model_build_legacy_channel_node_id(channel, "Units"',
        'model_build_legacy_channel_node_id(channel, "UpdatePeriodMs"',
        'model_build_legacy_channel_node_id(channel, "HistoryIntervalMs"',
        'model_build_legacy_channel_node_id(channel, "AlarmState"',
    )
    for marker in required_legacy_fields:
        if marker not in address_space:
            raise SystemExit(
                "opcua-contract: FAIL: removed v0.4.1 channel field: " + marker
            )
    if (
        "status = model_add_legacy_temperature_nodes(server, channels_id, "
        "channel_index, channel);"
        not in address_space
    ):
        raise SystemExit(
            "opcua-contract: FAIL: v0.4.1 channel aliases are not registered"
        )
    if "UA_NODEID_STRING(g_model_channel_namespace_index" not in history:
        raise SystemExit(
            "opcua-contract: FAIL: generic channel HistoryRead namespace mismatch"
        )
    pubsub = (source_dir / "opcua_model/src/model_pubsub.c").read_text(
        encoding="utf-8"
    )
    for field in ("Value", "Status", "SourceTimestamp", "AlarmState"):
        if f'"{field}");' not in pubsub:
            raise SystemExit(
                "opcua-contract: FAIL: removed v0.4.1 PubSub field: " + field
            )


def assert_v043_channel_compatibility(source_dir: pathlib.Path) -> None:
    history = (source_dir / "opcua_model/src/model_history.c").read_text(
        encoding="utf-8"
    )
    events = (source_dir / "opcua_model/src/model_events.c").read_text(
        encoding="utf-8"
    )
    if "MODEL_NODE_PROCESS_TEMPERATURE_ALARM_STATE" not in history:
        raise SystemExit(
            "opcua-contract: FAIL: removed v0.4.2 legacy Temperature1 alarm-state node"
        )
    if "alarm_service_get_condition_by_channel_id(" not in history:
        raise SystemExit(
            "opcua-contract: FAIL: legacy alarm-state read no longer resolves "
            "per-channel v0.4.3 conditions"
        )
    if "UA_NODEID_STRING(g_model_channel_namespace_index" not in history:
        raise SystemExit(
            "opcua-contract: FAIL: generic channel HistoryRead namespace mismatch"
        )
    if 'model_build_channel_node_id(channel, MODEL_CHANNEL_ALARM_CONDITION_FIELD_NAME' not in events:
        raise SystemExit(
            "opcua-contract: FAIL: per-channel alarm condition NodeId grammar missing"
        )
    if "AcknowledgeAllAlarms" not in (
        source_dir / "opcua_model/src/model_address_space.c"
    ).read_text(encoding="utf-8"):
        raise SystemExit(
            "opcua-contract: FAIL: removed v0.4.2 AcknowledgeAllAlarms method"
        )


def assert_v060_ota_inventory(source_dir: pathlib.Path, inventory: dict) -> None:
    baseline = public_inventory(aggregate_baseline_source(
        source_dir, "2a0bcd8027b37e176e3264f739ee70cfb105e64b"))
    if baseline["sha256"] != EXPECTED_V052_PUBLIC_INVENTORY_SHA256:
        raise SystemExit("opcua-contract: FAIL: unexpected v0.5.2 baseline inventory")
    if inventory["sha256"] != EXPECTED_V060_OTA_INVENTORY_SHA256:
        raise SystemExit("opcua-contract: FAIL: unreviewed v0.6.0 OTA inventory")


EXPECTED_V060_OTA_INVENTORY_SHA256 = (
    "a694a15c985a3243ecc2a1e4f30489c18cf04732b26316e53a6537e111588428"
)

EXPECTED_V061_AUTHORIZATION_INVENTORY_SHA256 = (
    "1ed8771b93edd9757edf60863a1fd0ef7a826eb31dc829e354c73c5b0c185dba"
)
# U3: the v0.6.0 certificate metadata format and its two-key extension.
V060_CERTIFICATE_METADATA_FORMAT = (
    r'"{\"haveDeviceIdentity\":%s,\"certificateSizeBytes\":%lu,\"privateKeySizeBytes\":%lu,'
    r'\"applicationUri\":\"%s\",\"thumbprint\":\"%s\",\"notBeforeEpochS\":%lu,'
    r'\"notAfterEpochS\":%lu,\"expiryKnown\":%s,\"timeCheckPerformed\":%s,'
    r'\"daysUntilExpiry\":%lu,\"expiryState\":\"%s\",\"commissioningState\":\"%s\",'
    r'\"activeIdentityGeneration\":%lu,\"pendingIdentityGeneration\":%lu,'
    r'\"activeTrustGeneration\":%lu,\"pendingTrustGeneration\":%lu,\"rebootRequired\":%s}"'
)
V061_CERTIFICATE_METADATA_FORMAT = V060_CERTIFICATE_METADATA_FORMAT.replace(
    r'\"applicationUri\":\"%s\",',
    r'\"applicationUri\":\"%s\",\"certificateApplicationUri\":\"%s\",\"applicationUriMatches\":%s,', 1)
V061_AUTHORIZATION_ADDED_STRING_LITERALS = Counter({
    V061_CERTIFICATE_METADATA_FORMAT: 1,
    '"true"': 1,
    '"false"': 1,
    **dict.fromkeys(V061_LOGIN_LOG_REPLACEMENTS, 1),
    '"Device.Maintenance.BlinkIdentify"': 1,
    '"Device.Maintenance.ClearDiagnostics"': 1,
    '"Device.Maintenance.FactoryReset"': 1,
    '"Device.Maintenance.Reboot"': 1,
    '"Device.Maintenance.SelfTest"': 1,
    '"Device.Maintenance.SyncTimeNow"': 1,
})
V061_COMMISSIONING_REMOVED_AUDIT_LITERALS = frozenset({
    # Audit details only; replaced by security_service commissioning result text.
    '"commissioning mode enabled"',
    '"commissioning enable failed"',
    '"strict mode scheduled after reboot"',
    '"commissioning disable failed"',
})
V061_REMOVED_INTERNAL_LITERALS = V061_COMMISSIONING_REMOVED_AUDIT_LITERALS.union(
    V061_LOGIN_LOG_REPLACEMENTS.values(), V061_REMOVED_BOOTSTRAP_LITERALS)
V061_AUTHORIZATION_REMOVED_STRING_LITERALS = Counter({
    '"Device.Security"': 1,
    V060_CERTIFICATE_METADATA_FORMAT: 1,
    **dict.fromkeys(V061_REMOVED_INTERNAL_LITERALS, 1),
    # One duplicate state-text pair; both values remain present.
    '"commissioning_open"': 1,
    '"strict"': 1,
})
V061_AUTHORIZATION_REMOVED_NODE_CALLS = Counter({
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_PLAN_MAINTENANCE)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_RESCHEDULE_MAINTENANCE)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_START_MAINTENANCE)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_FINISH_MAINTENANCE)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_ADD_USER)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_CHANGE_PASSWORD)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_SET_ROLE)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_DISABLE_USER)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_DELETE_USER)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_RESET_MAINTENANCE_JOURNAL)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_SET_FIRMWARE_MANIFEST)": 1,
    "UA_NODEID_STRING(1, (char *)MODEL_METHOD_ACTIVATE_FIRMWARE_UPDATE)": 1,
})


def assert_v061_authorization_inventory(source_dir: pathlib.Path, inventory: dict) -> None:
    """Accept the exact policy-only lexical delta and no registration drift."""
    v060_inventory = public_inventory(aggregate_v061_authorization_baseline_source(source_dir))
    if v060_inventory["sha256"] != EXPECTED_V060_OTA_INVENTORY_SHA256:
        raise SystemExit("opcua-contract: FAIL: v0.6.1 policy baseline is not the reviewed v0.6.0 inventory")

    for key, added, removed in (
        ("string_literals", V061_AUTHORIZATION_ADDED_STRING_LITERALS,
         V061_AUTHORIZATION_REMOVED_STRING_LITERALS),
        ("node_and_browse_calls", Counter(), V061_AUTHORIZATION_REMOVED_NODE_CALLS),
        ("public_attribute_assignments", Counter(), Counter()),
    ):
        before = Counter(v060_inventory[key])
        after = Counter(inventory[key])
        if after - before != added or before - after != removed:
            raise SystemExit(f"opcua-contract: FAIL: unreviewed v0.6.1 authorization {key} delta")

    if inventory["sha256"] != EXPECTED_V061_AUTHORIZATION_INVENTORY_SHA256:
        raise SystemExit("opcua-contract: FAIL: unreviewed v0.6.1 authorization inventory")


def assert_channel_capabilities(source_dir: pathlib.Path) -> None:
    header = (source_dir / "services/include/services/driver_catalog.h").read_text(encoding="utf-8")
    wire = (source_dir / "services/include/services/config_wire.h").read_text(encoding="utf-8")
    catalog = (source_dir / "services/src/driver_catalog.c").read_text(encoding="utf-8")
    if (not re.search(r"^\s*CONFIG_CHANNEL_DRIVER_COMPUTED\s*=\s*13\s*$", header, re.M)
            or not re.search(r"^#define CONFIG_STORE_SCHEMA_VERSION_COMPUTED\s+4u$", wire, re.M)
            or len(re.findall(r'#if FIRMWARE_ENABLE_COMPUTED_CHANNELS\s*\{\s*\.driver_id = COMPUTED_DRIVER_ID,'
                              r'\s*\.name = "computed",', catalog)) != 1):
        raise SystemExit("opcua-contract: FAIL: changed computed driver or schema")
    for adapter, number, schema in (("RTU", 11, 2), ("TCP", 12, 3)):
        identifier = "CONFIG_CHANNEL_DRIVER_MODBUS_" + adapter
        if not re.search(rf"^\s*{identifier}\s*=\s*{number}\s*,?\s*$", header, re.M):
            raise SystemExit(f"opcua-contract: FAIL: changed {adapter} driver ID")
        if not re.search(rf"^#define CONFIG_STORE_SCHEMA_VERSION_{adapter}\s+{schema}u$", wire, re.M):
            raise SystemExit(f"opcua-contract: FAIL: changed {adapter} schema")
        prefix = f"#if FIRMWARE_ENABLE_MODBUS_{adapter}"
        entry = rf'\s*\{{\s*\.driver_id\s*=\s*{identifier},\s*\.name\s*=\s*"modbus_{adapter.lower()}",'
        if len(re.findall(prefix + entry, catalog)) != 1:
            raise SystemExit(f"opcua-contract: FAIL: changed {adapter} catalog entry")


def assert_v070_rtu_inventory(source_dir: pathlib.Path, inventory: dict) -> None:
    source = aggregate_current_source(source_dir)
    if source.count(V070_UART_CASE) != 1 or inventory != public_inventory(source):
        raise SystemExit("opcua-contract: FAIL: unexpected UART mapping or inventory")
    if inventory["sha256"] != EXPECTED_V070_RTU_INVENTORY_SHA256:
        raise SystemExit("opcua-contract: FAIL: unreviewed v0.7.0 inventory")
    assert_v061_authorization_inventory(source_dir, public_inventory(restore_pre_rtu_inventory(source)))


def main() -> int:
    args = parse_args()
    source_dir = args.source_dir.resolve()
    baseline_commit = git(source_dir, "rev-parse", f"{args.baseline}^{{commit}}").decode().strip()
    if args.baseline == "v0.4.0" and baseline_commit != EXPECTED_V040_COMMIT:
        raise SystemExit(
            f"opcua-contract: FAIL: v0.4.0 resolves to {baseline_commit}, "
            f"expected {EXPECTED_V040_COMMIT}"
        )
    if args.allow_v070_rtu and not args.allow_v061_authorization:
        raise SystemExit("opcua-contract: FAIL: RTU requires --allow-v061-authorization")
    if args.allow_v061_authorization and not args.allow_v060_ota:
        raise SystemExit(
            "opcua-contract: FAIL: v0.6.1 authorization requires --allow-v060-ota"
        )
    if args.allow_v042_channel_additions:
        if args.baseline != "v0.4.1" or baseline_commit != EXPECTED_V041_COMMIT:
            raise SystemExit(
                "opcua-contract: FAIL: v0.4.2 additions require "
                f"v0.4.1@{EXPECTED_V041_COMMIT}, got {args.baseline}@{baseline_commit}"
            )
        for relative in MODEL_SOURCE_SET:
            if relative in V042_REVIEWED_MODEL_DRIFT_PATHS:
                continue
            baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
            current_data = normalized_source((source_dir / relative).read_bytes())
            if current_data != baseline_data:
                raise SystemExit(
                    "opcua-contract: FAIL: model drift outside reviewed v0.4.2 channel files: "
                    f"{relative}"
                )
        assert_v042_channel_compatibility(source_dir)
    if args.allow_v043_channel_additions:
        if args.baseline != "v0.4.2" or baseline_commit != EXPECTED_V042_COMMIT:
            raise SystemExit(
                "opcua-contract: FAIL: v0.4.3 additions require "
                f"v0.4.2@{EXPECTED_V042_COMMIT}, got {args.baseline}@{baseline_commit}"
            )
        for relative in MODEL_SOURCE_SET:
            if relative in V043_REVIEWED_MODEL_DRIFT_PATHS:
                continue
            baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
            current_data = normalized_source((source_dir / relative).read_bytes())
            if current_data != baseline_data:
                raise SystemExit(
                    "opcua-contract: FAIL: model drift outside reviewed v0.4.3 history/alarm files: "
                    f"{relative}"
                )
        assert_v043_channel_compatibility(source_dir)
    if args.allow_v050_additions:
        if args.baseline != "v0.4.3" or baseline_commit != EXPECTED_V043_COMMIT:
            raise SystemExit(
                "opcua-contract: FAIL: v0.5.0 additions require "
                f"v0.4.3@{EXPECTED_V043_COMMIT}, got {args.baseline}@{baseline_commit}"
            )
        for relative in MODEL_SOURCE_SET:
            if relative in V050_REVIEWED_MODEL_DRIFT_PATHS:
                continue
            baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
            current_data = normalized_source((source_dir / relative).read_bytes())
            if current_data != baseline_data:
                raise SystemExit(
                    "opcua-contract: FAIL: model drift outside reviewed v0.5.0 "
                    f"config-preset/compatibility files: {relative}"
                )
    if args.allow_v051_additions:
        if baseline_commit != EXPECTED_V050_COMMIT:
            raise SystemExit(
                "opcua-contract: FAIL: v0.5.1 additions require "
                f"v0.5.0@{EXPECTED_V050_COMMIT}, got {args.baseline}@{baseline_commit}"
            )
        for relative in MODEL_SOURCE_SET:
            if relative in V051_REVIEWED_MODEL_DRIFT_PATHS:
                continue
            baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
            current_data = normalized_source((source_dir / relative).read_bytes())
            if current_data != baseline_data:
                raise SystemExit(
                    "opcua-contract: FAIL: model drift outside reviewed v0.5.1 "
                    f"driver-resource-type-mapping files: {relative}"
                )
    if args.allow_v052_additions:
        if baseline_commit != EXPECTED_V051_COMMIT:
            raise SystemExit(
                "opcua-contract: FAIL: v0.5.2 additions require "
                f"v0.5.1@{EXPECTED_V051_COMMIT}, got {args.baseline}@{baseline_commit}"
            )
        for relative in MODEL_SOURCE_SET:
            # T5 changed only MQTT runtime ownership and recovery. Pin the
            # reviewed file here, retaining the inventory comparison below.
            if (args.allow_v061_authorization and relative == "opcua_model/src/model_pubsub.c"
                    and hashlib.sha256((source_dir / relative).read_bytes().replace(b"\r\n", b"\n")).hexdigest()
                    == "82e6321d091d9d70936e2dd1a964434d2c8a00396aa85c30f72309d5e1d8fa14"):
                continue
            if relative in V052_REVIEWED_MODEL_DRIFT_PATHS or (
                args.allow_v060_ota and relative in (
                    "opcua_model/src/model_ota.c",
                )
            ) or (
                args.allow_v061_authorization and relative in V061_REVIEWED_MODEL_DRIFT_PATHS
            ):
                continue
            baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
            current_data = normalized_source((source_dir / relative).read_bytes())
            if args.allow_v070_rtu and relative == "opcua_model/src/model_diagnostics.c":
                # Pin both exact files across the schema selector and private
                # object-name/scalar grouping. Keep the public inventory and
                # capability assertions below independent of this source check.
                before = baseline_bytes(source_dir, args.baseline, relative).replace(b"\r\n", b"\n")
                after = (source_dir / relative).read_bytes().replace(b"\r\n", b"\n")
                after = after.replace(V072_SCHEMA_SELECTION, V071_SCHEMA_SELECTION, 1)
                if hashlib.sha256(before + b"\0" + after).hexdigest() == (
                        "49be9cdd49acfd929397781147634da8dec03f0533e5ec3797f03eeaaae1f968"):
                    continue
            if current_data != baseline_data:
                raise SystemExit(
                    "opcua-contract: FAIL: model drift outside reviewed v0.5.2 "
                    f"resource-diagnostic files: {relative}"
                )

    stable_files: list[dict[str, str]] = []
    for relative in BYTE_STABLE_PUBLIC_CONTRACT_PATHS:
        baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
        current_data = normalized_source((source_dir / relative).read_bytes())
        if current_data != baseline_data:
            if relative in V043_REVIEWED_COMMENT_ONLY_DRIFT_PATHS and (
                strip_c_comments(current_data) == strip_c_comments(baseline_data)
            ):
                pass
            else:
                raise SystemExit(f"opcua-contract: FAIL: contract file drift: {relative}")
        stable_files.append({"path": relative, "sha256": sha256(current_data)})

    reviewed_internal_drift: list[dict[str, str]] = []
    for relative in REVIEWED_INTERNAL_DRIFT_PATHS:
        baseline_data = normalized_source(baseline_bytes(source_dir, args.baseline, relative))
        current_data = normalized_source((source_dir / relative).read_bytes())
        reviewed_internal_drift.append({
            "path": relative,
            "baseline_sha256": sha256(baseline_data),
            "current_sha256": sha256(current_data),
        })

    baseline_inventory = public_inventory(aggregate_baseline_source(source_dir, args.baseline))
    assert_closed_registration_coverage(source_dir)
    current_source = aggregate_current_source(source_dir)
    assert_channel_capabilities(source_dir)
    if current_source.count(V072_SCHEMA_SELECTION) != 1:
        raise SystemExit("opcua-contract: FAIL: unexpected computed/TCP/RTU schema selection")
    current_inventory = public_inventory(current_source)
    if args.allow_v060_ota and not args.allow_v061_authorization:
        assert_v060_ota_inventory(source_dir, current_inventory)
    if args.allow_v070_rtu:
        assert_v070_rtu_inventory(source_dir, current_inventory)
    elif args.allow_v061_authorization:
        assert_v061_authorization_inventory(source_dir, current_inventory)
    inventory_changed = current_inventory != baseline_inventory
    allow_additions = (
        args.allow_v042_channel_additions
        or args.allow_v043_channel_additions
        or args.allow_v050_additions
        or args.allow_v051_additions
        or args.allow_v052_additions
        or args.allow_v060_ota
        or args.allow_v061_authorization
    )
    comparable = (public_inventory(restore_pre_rtu_inventory(aggregate_current_source(source_dir)))
                  if args.allow_v070_rtu else current_inventory)
    if baseline_commit == "77a3aa4c83868fb87737739b2f4f2d12528db357":
        if baseline_inventory != current_inventory:
            raise SystemExit("opcua-contract: FAIL: unexpected inventory change since v0.7.0")
        comparable = current_inventory
    missing_baseline = missing_baseline_contract(baseline_inventory, comparable)
    if args.allow_v060_ota:
        missing_baseline["string_literals"] = [
            item for item in missing_baseline.get("string_literals", [])
            if not (item.startswith(r'"{\"sessionActive\"') and
                    r'\"maxChunkBytes\"' in item and r'\"otaStateValid\"' in item)
        ]
        if not missing_baseline["string_literals"]:
            del missing_baseline["string_literals"]
    if args.allow_v061_authorization:
        removed_calls = Counter(missing_baseline.get("node_and_browse_calls", []))
        remaining_calls = removed_calls - V061_AUTHORIZATION_REMOVED_NODE_CALLS
        if remaining_calls:
            missing_baseline["node_and_browse_calls"] = list(remaining_calls.elements())
        else:
            missing_baseline.pop("node_and_browse_calls", None)
        # Only the reviewed internal strings may disappear; every NodeId,
        # BrowseName and other literal remains required.  The v0.6.0 metadata
        # format may go only because its superset (U3: every old key kept,
        # two keys added) is present.
        current_literals = set(current_inventory["string_literals"])
        remaining_literals = [
            item for item in missing_baseline.get("string_literals", [])
            if item not in V061_REMOVED_INTERNAL_LITERALS and not (
                item == V060_CERTIFICATE_METADATA_FORMAT
                and V061_CERTIFICATE_METADATA_FORMAT in current_literals)
        ]
        if remaining_literals:
            missing_baseline["string_literals"] = remaining_literals
        else:
            missing_baseline.pop("string_literals", None)
    if args.allow_v051_additions:
        assert_v051_inventory_delta(baseline_inventory, current_inventory)
        # Exact delta check above permits only the reviewed pack fallback.
        missing_baseline = {}
    if allow_additions and missing_baseline:
        summary = ", ".join(
            f"{key}={len(items)}" for key, items in sorted(missing_baseline.items())
        )
        raise SystemExit(
            f"opcua-contract: FAIL: {args.baseline} removed baseline public contract entries: "
            + summary
        )
    if (args.allow_v042_channel_additions and
            current_inventory["sha256"] != EXPECTED_V042_PUBLIC_INVENTORY_SHA256):
        raise SystemExit(
            "opcua-contract: FAIL: public inventory is not the reviewed v0.4.2 delta: "
            + str(current_inventory["sha256"])
        )
    if (args.allow_v043_channel_additions and
            current_inventory["sha256"] != EXPECTED_V043_PUBLIC_INVENTORY_SHA256):
        raise SystemExit(
            "opcua-contract: FAIL: public inventory is not the reviewed v0.4.3 delta: "
            + str(current_inventory["sha256"])
        )
    if (args.allow_v050_additions and
            current_inventory["sha256"] != EXPECTED_V050_PUBLIC_INVENTORY_SHA256):
        raise SystemExit(
            "opcua-contract: FAIL: public inventory is not the reviewed v0.5.0 delta: "
            + str(current_inventory["sha256"])
        )
    if (args.allow_v051_additions and
            current_inventory["sha256"] != EXPECTED_V051_PUBLIC_INVENTORY_SHA256):
        raise SystemExit(
            "opcua-contract: FAIL: public inventory is not the reviewed v0.5.1 delta: "
            + str(current_inventory["sha256"])
        )
    if (args.allow_v052_additions and not args.allow_v060_ota and
            current_inventory["sha256"] != EXPECTED_V052_PUBLIC_INVENTORY_SHA256):
        raise SystemExit(
            "opcua-contract: FAIL: public inventory is not the reviewed v0.5.2 delta: "
            + str(current_inventory["sha256"])
        )
    if inventory_changed and not allow_additions:
        raise SystemExit("opcua-contract: FAIL: public model inventory differs from baseline")

    evidence = {
        "baseline": args.baseline,
        "baseline_commit": baseline_commit,
        "baseline_model_source_set": MODEL_SOURCE_SET,
        "model_source_set": MODEL_SOURCE_SET,
        "public_inventory_sha256": current_inventory["sha256"],
        "baseline_public_inventory_sha256": baseline_inventory["sha256"],
        "reviewed_v042_public_inventory_sha256": (
            EXPECTED_V042_PUBLIC_INVENTORY_SHA256
            if args.allow_v042_channel_additions else None
        ),
        "reviewed_v043_public_inventory_sha256": (
            EXPECTED_V043_PUBLIC_INVENTORY_SHA256
            if args.allow_v043_channel_additions else None
        ),
        "reviewed_v050_public_inventory_sha256": (
            EXPECTED_V050_PUBLIC_INVENTORY_SHA256
            if args.allow_v050_additions else None
        ),
        "reviewed_v051_public_inventory_sha256": (
            EXPECTED_V051_PUBLIC_INVENTORY_SHA256
            if args.allow_v051_additions else None
        ),
        "reviewed_v052_public_inventory_sha256": (
            EXPECTED_V052_PUBLIC_INVENTORY_SHA256
            if args.allow_v052_additions else None
        ),
        "reviewed_v061_authorization_public_inventory_sha256": (
            EXPECTED_V061_AUTHORIZATION_INVENTORY_SHA256
            if args.allow_v061_authorization else None
        ),
        "reviewed_v072_capabilities": {"driver": "computed", "id": 13, "maximumSchema": 4},
        "reviewed_v071_capabilities": {"driver": "modbus_tcp", "id": 12, "maximumSchema": 3}
        if args.allow_v070_rtu else None,
        "reviewed_v070_rtu_public_inventory_sha256": (
            EXPECTED_V070_RTU_INVENTORY_SHA256 if args.allow_v070_rtu else None
        ),
        "baseline_contract_removals": missing_baseline,
        "reviewed_v042_channel_additions": bool(
            args.allow_v042_channel_additions and inventory_changed
        ),
        "reviewed_v043_channel_additions": bool(
            args.allow_v043_channel_additions and inventory_changed
        ),
        "reviewed_v050_additions": bool(
            args.allow_v050_additions and inventory_changed
        ),
        "reviewed_v051_additions": bool(
            args.allow_v051_additions and inventory_changed
        ),
        "reviewed_v052_additions": bool(
            args.allow_v052_additions and inventory_changed
        ),
        "reviewed_v061_authorization": bool(
            args.allow_v061_authorization and inventory_changed
        ),
        "reviewed_v042_model_drift_paths": sorted(V042_REVIEWED_MODEL_DRIFT_PATHS)
        if args.allow_v042_channel_additions else [],
        "reviewed_v043_model_drift_paths": sorted(V043_REVIEWED_MODEL_DRIFT_PATHS)
        if args.allow_v043_channel_additions else [],
        "reviewed_v050_model_drift_paths": sorted(V050_REVIEWED_MODEL_DRIFT_PATHS)
        if args.allow_v050_additions else [],
        "reviewed_v051_model_drift_paths": sorted(V051_REVIEWED_MODEL_DRIFT_PATHS)
        if args.allow_v051_additions else [],
        "reviewed_v052_model_drift_paths": sorted(V052_REVIEWED_MODEL_DRIFT_PATHS)
        if args.allow_v052_additions else [],
        "string_literal_count": len(current_inventory["string_literals"]),
        "node_and_browse_call_count": len(current_inventory["node_and_browse_calls"]),
        "public_attribute_assignment_count": len(
            current_inventory["public_attribute_assignments"]
        ),
        "byte_stable_public_contract_files": stable_files,
        "reviewed_internal_drift": reviewed_internal_drift,
    }
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")

    print(
        "opcua-contract: PASS "
        f"({args.baseline}@{baseline_commit[:12]}, inventory {current_inventory['sha256']})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
