# Device access policy

This document is the v0.6.1 authorization contract for the OPC UA namespace
owned by this firmware.  It records the minimum authenticated role required by
each custom method and writable variable.  A higher role includes the rights of
lower roles.  `Viewer` never grants a write or an operational custom method.

The policy is evaluated by the adapter in `opcua_model/src/model_access.c` for
both `UserExecutable` discovery and the callback/write dispatch.  Callbacks
still validate arguments and state and can reject a role-authorized call.  The
service remains the owner of the underlying state.

## Session rules

Every mutation below requires an authenticated, secure session.  A session
using `SecurityPolicy#None` cannot perform a role above Viewer except in the
explicit benchmark-security test profile.  Anonymous sessions do not receive
custom maintenance-method execution or write access, but they are not refused:
a client whose certificate is trusted can open the encrypted endpoint with an
anonymous user token and read every node not hidden from anonymous sessions
(unchanged since v0.5.2).  The commissioning lifecycle determines
when unsecured endpoints exist; it does not make an anonymous or insecure
session eligible for a protected mutation.

The custom namespace uses exact namespace-1 string NodeIds.  Unknown, null,
numeric, cross-namespace, or prefix/suffix-extended custom method identifiers
fail closed as Admin-only.  The implementation must not grant access based on a
NodeId prefix.

Namespace-0 Alarms & Conditions methods keep their standard routing in
`model_events.c`; the custom-method table does not take ownership of them.
`ConditionRefresh` and `ConditionRefresh2` require Viewer because they are
read-side refresh operations. `Acknowledge` and `AddComment` require Operator
and a secure session because they mutate condition state. Every other
namespace-0 method defaults to Admin until an explicit policy decision is
added.

## Configuration import authentication (v0.6.1)

The import methods keep their roles and signatures. In addition,
`ValidateImportedConfig` and `ApplyImportedConfig` require a signed
`RP2CFG01` package (BeginConfigImport `schemaVersion` `0x80000001`) verified
with a compiled-in configuration key, matching the running
`productInstanceUri`, the hardware/firmware profile and a sequence above the
persisted floor. An unsigned document is accepted only while the Admin-opened
commissioning window is open, or in test-profile firmware; otherwise the result
is `UNSIGNED_REJECTED`. The `Set*` maintenance methods and presets remain
session-authorized and are not signed (owner decision D7,
`releases/v0.6.1-signed-config-design.md`). A session role does not substitute
for a package signature.

## Factory password and password length (v0.6.1)

An Admin session authenticated with the factory password (`admin`) may
call only `Device.Maintenance.ChangePassword` among the Admin methods (the
Admin row below and every method that defaults to Admin, such as unlisted
namespace-0 methods). Every other Admin method returns `BadUserAccessDenied`, its Boolean output (if
any) is false, the refusal is audited as `factory-password-block`, and
`UserExecutable` reports the method as not executable. Operator and Service
methods are unchanged. The restriction is captured when the session
authenticates. Changing the password lets a newly authenticated session use
Admin methods, while every existing factory session, including the one
that changed the password, stays restricted until reauthentication. The rule re-arms after every security-store reseed
(owner decision P1, `security-operations-policy.md`). `AddUser` and
`ChangePassword` return `false` for passwords shorter than 8 bytes (P2).
Client certificates outside their validity period are refused at connect with
`BadCertificateTimeInvalid` while time quality is GOOD (P4). No NodeId,
BrowseName or signature changes.

## Certificate URI diagnostics (v0.6.1)

The JSON returned by `Device.Maintenance.Security.GetCertificateState`
(inside `metadata`) and `Device.Maintenance.Security.ExportCertificateMetadata`
(Service role, unchanged) gains two keys after `applicationUri`:
`certificateApplicationUri` (first URI SAN of the stored certificate, empty
when absent, longer than 127 bytes or not printable ASCII) and
`applicationUriMatches` (true only when any URI SAN equals the ApplicationUri).
Existing keys are unchanged. No NodeId, BrowseName or signature changes
(`releases/v0.6.1-application-uri-design.md`, U3).

## Custom method matrix

| Minimum role | Exact NodeIds |
| --- | --- |
| Operator | `Device.Maintenance.AcknowledgeAllAlarms`, `Device.Maintenance.ApplyConfig`, `Device.Maintenance.ApplyConfigPreset`, `Device.Maintenance.SaveConfig`, `Device.Maintenance.SetMqttPubSubEnabled` |
| Service | `Device.Maintenance.Reboot`, `Device.Maintenance.FactoryReset`, `Device.Maintenance.SyncTimeNow`, `Device.Maintenance.BlinkIdentify`, `Device.Maintenance.SelfTest`, `Device.Maintenance.ClearDiagnostics`, `Device.Maintenance.PlanMaintenance`, `Device.Maintenance.RescheduleMaintenance`, `Device.Maintenance.StartMaintenance`, `Device.Maintenance.FinishMaintenance`, `Device.Maintenance.ExportMaintenanceJournal`, `Device.Maintenance.SetDeviceIdentity`, `Device.Maintenance.Configuration.SetLocationPaths`, `Device.Maintenance.SetNetworkConfig`, `Device.Maintenance.SetChannelConfig`, `Device.Maintenance.GetChannelConfig`, `Device.Maintenance.ClearChannelConfig`, `Device.Maintenance.ListDrivers`, `Device.Maintenance.ListConfigPresets`, `Device.Maintenance.GetConfigState`, `Device.Maintenance.ExportConfig`, `Device.Maintenance.BeginConfigImport`, `Device.Maintenance.WriteConfigChunk`, `Device.Maintenance.AbortConfigImport`, `Device.Maintenance.ValidateImportedConfig`, `Device.Maintenance.ApplyImportedConfig`, `Device.Maintenance.GetFirmwareUpdateStatus`, `Device.Maintenance.BeginFirmwareUpdate`, `Device.Maintenance.WriteFirmwareChunk`, `Device.Maintenance.FinalizeFirmwareUpdate`, `Device.Maintenance.AbortFirmwareUpdate`, `Device.Maintenance.Security.GetCertificateState`, `Device.Maintenance.Security.ExportCertificateMetadata`, `Device.Maintenance.Security.GetTrustState`, `Device.Maintenance.Security.ExportTrustList` |
| Admin | `Device.Maintenance.ResetMaintenanceJournal`, `Device.Maintenance.SetFirmwareManifest`, `Device.Maintenance.ActivateFirmwareUpdate`, `Device.Maintenance.Security.BeginTrustListImport`, `Device.Maintenance.Security.WriteTrustListChunk`, `Device.Maintenance.Security.AbortTrustListImport`, `Device.Maintenance.Security.ValidateImportedTrustList`, `Device.Maintenance.Security.ApplyImportedTrustList`, `Device.Maintenance.Security.BeginIdentityRotation`, `Device.Maintenance.Security.WriteIdentityRotationChunk`, `Device.Maintenance.Security.AbortIdentityRotation`, `Device.Maintenance.Security.ValidateStagedIdentity`, `Device.Maintenance.Security.ApplyStagedIdentity`, `Device.Security.SetTrustList`, `Device.Security.EnterCommissioningMode`, `Device.Security.ExitCommissioningMode`, `Device.Maintenance.AddUser`, `Device.Maintenance.ChangePassword`, `Device.Maintenance.SetRole`, `Device.Maintenance.DisableUser`, `Device.Maintenance.DeleteUser` |

User-management methods are registered only with encryption enabled.  The
policy still reserves their NodeIds as Admin-only, so a feature-toggle change
cannot accidentally lower their access requirement.

## Writable variable matrix

The following writable node kinds require Operator: generic channel `Value`,
asset identifier, legacy temperature update/history intervals, timezone offset,
and the staged sampling, publish-period, temperature offset/scale, high-alarm,
and high-high-alarm configuration fields.  Every writable custom DataSource
node, not only channel values, also requires a secure session even for a role
otherwise sufficient: `model_write_value` rejects an insecure write with
`BadSecurityModeInsufficient` before dispatch and `UserAccessLevel` strips the
write bits.  Only the explicit benchmark `SecurityPolicy#None` test profile
(`RP2_BENCHMARK_PROFILE_ENABLED && RP2_BENCHMARK_SECURITY_NONE`) omits this
secure-channel check; role checks still apply there.

Every other writable custom node kind is Admin-only.  This default is
intentional: adding a new writable node requires an explicit policy-table entry
and a test update before it can be granted a lower role.

### Writable variable inventory

The exact writable variables of the `base` firmware. A channel's `Value` is
writable in addition only when that channel is configured writable; the
factory configuration has none. That node is in the channel namespace
`urn:maronari:rp2-industrial-opcua:channel-model` as
`Device.Channels.c_<hex of the channel ID>.Value`; the namespace-1
`Device.Channels.<name>.Value` is always read-only. All of them require
Operator.

| Scope | Nodes |
| --- | --- |
| Fixed | `Device.Identification.AssetId`, `Device.Time.TimeZoneOffsetMinutes`, `Device.Configuration.SamplingPeriodMs`, `Device.Configuration.PublishPeriodMs`, `Device.Configuration.TempOffset`, `Device.Configuration.TempScale`, `Device.Configuration.HighAlarm`, `Device.Configuration.HighHighAlarm` |
| Every channel | `UpdatePeriodMs`, `HistoryIntervalMs` |

## Verification

`static/tools/test_v061_authorization.py` checks that every custom method
registered by the address-space builder has exactly one policy entry, every
writable `model_node_kind_t` has an explicit policy entry, and all four roles,
anonymous sessions, insecure sessions, unknown identifiers, and prefix/suffix
collisions have the expected outcome.  It also pins the namespace-0 condition
paths outside the custom table.  This host test is a policy test; an asyncua
client and UaExpert remain required release evidence for the live server.

`static/tools/verify_access_matrix.py` is the asyncua check of a live device.
It reads the method matrix above from this document, browses every device namespace
except namespace 0 and
compares `UserExecutable` of every method and the write bit of
`UserAccessLevel` of every writable variable for anonymous, Viewer, Operator,
Service and Admin sessions. It fails on a device method without a matrix entry
and on a matrix entry missing from the device, and on any difference between
the writable variables and the inventory above. These are attribute reads; only
a handful of refusals are also probed with calls and writes that change nothing.
Reference board, 2026-12-20: 61 methods, 12 writable variables, 37/37 checks
with an older version (the 12 nodes of that run are the inventory above). That
run did not test the anonymous role: its anonymous client used an open channel,
and the device refused the channel (`BadSecurityPolicyRejected`). The tool now
uses the encrypted channel for the anonymous session, checks separately that no
open endpoint exists, and takes writable channels by ID (`--writable-channel`).
The changed tool has not run on the board yet. Namespace-0 methods and the unconfirmed-OTA mutation block stay with
the host tests.
