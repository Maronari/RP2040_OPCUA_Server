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
custom maintenance-method execution.  The commissioning lifecycle determines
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
and high-high-alarm configuration fields.  A writable channel value also
requires a secure session even for a role otherwise sufficient.

Every other writable custom node kind is Admin-only.  This default is
intentional: adding a new writable node requires an explicit policy-table entry
and a test update before it can be granted a lower role.

## Verification

`static/tools/test_v061_authorization.py` checks that every custom method
registered by the address-space builder has exactly one policy entry, every
writable `model_node_kind_t` has an explicit policy entry, and all four roles,
anonymous sessions, insecure sessions, unknown identifiers, and prefix/suffix
collisions have the expected outcome.  It also pins the namespace-0 condition
paths outside the custom table.  This host test is a policy test; an asyncua
client and UaExpert remain required release evidence for the live server.
