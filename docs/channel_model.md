# Generic OPC UA channel model

Firmware creates the public channel topology once during OPC UA server
startup from caller-owned snapshots of the service channel registry. Services
remain the sole owners of metadata, runtime values, quality, source timestamps,
driver lifecycle, and writes. Structural configuration changes therefore use
the existing controlled reboot path. As of v0.5.0, a transaction that changes
the running model (including any channel add/remove/modify) synchronously
triggers a full, controlled OPC UA server restart — the same server-process
codepath as a cold boot, not a second, live-namespace-mutation
implementation — rather than a lighter live topology regeneration; see
"Reconfiguration and restart (v0.5.0)" below. This is a deliberate,
permanent architectural choice (`ROADMAP.md`'s own guidance: do not
implement fragile live mutation merely to avoid a short reconnect), not
deferred work.

## Hierarchy and deterministic NodeIds

Every configured runtime channel is a component of the existing
`ns=1;s=Device.Channels` object. Generic objects and children use the namespace
URI `urn:maronari:rp2-industrial-opcua:channel-model`; clients resolve that URI
instead of assuming its runtime namespace index:

```text
nsu=urn:maronari:rp2-industrial-opcua:channel-model;s=Device.Channels.c_<encoded-id>
nsu=urn:maronari:rp2-industrial-opcua:channel-model;s=Device.Channels.c_<encoded-id>.<field>
```

`<encoded-id>` is the uppercase hexadecimal encoding of every byte in the
validated, nonempty channel ID. It is reversible and prevents collisions with
the `.` field separator or reserved suffixes. NodeIds never use registry slot,
registration order, generation, address, boot state, driver pointer, or display
name. The object BrowseName is the exact channel ID and its DisplayName is the
configured channel name.

| BrowseName | OPC UA type | Source |
| --- | --- | --- |
| `Value` | Exact channel built-in type | One coherent runtime snapshot |
| `Description` | `String` | Configured description |
| `ChannelKind` | `UInt32` | Channel kind enum |
| `DriverId` | `UInt32` | Stable configured driver ID |
| `SourceIndex` | `UInt32` | Stable configured source index |
| `SourceFlags` | `UInt32` | Stable configured source flags |
| `SamplePeriodMs` | `UInt32` | Runtime settings |
| `PublishPeriodMs` | `UInt32` | Runtime settings |
| `Historizing` | `Boolean` | Validated channel capability |
| `Writable` | `Boolean` | Validated channel capability |

When a unit is configured, `Value.EngineeringUnits` is an `EUInformation`
property. When both finite range bounds are configured, `Value.EURange` is a
`Range` property. The exact `Value` built-in type is `Float`, `Double`, `Int32`,
`UInt32`, `Int64`, `UInt64`, `Boolean`, or bounded `String`.

## Quality, timestamp, and writes

Each Value read uses one copied registry snapshot for value, StatusCode, and
source timestamp. Quality maps as follows:

| Service quality | OPC UA StatusCode |
| --- | --- |
| `GOOD` | `Good` |
| `UNCERTAIN` | `Uncertain` |
| `BAD` or unknown | `BadNotConnected` |

The service timestamp is UTC Unix time in microseconds and is converted exactly
to `UA_DateTime`. `UINT64_MAX` denotes an unavailable timestamp; the source
timestamp is then omitted and model/server time is not substituted. Unix epoch
zero remains valid.

A `Value` node is writable only when the validated channel capability is
writable and the session is authenticated, encrypted, and has Operator,
Service, or Admin role. The adapter accepts only the exact scalar built-in type
and a string of at most 63 data bytes. It calls the channel-manager write API;
the OPC UA layer never calls a driver vtable or inspects driver-private state.
Driver I/O occurs outside the registry critical section, and publication is
discarded if the channel generation changes while the operation is active.

## History (v0.4.3)

Every channel with `Historizing == true` retains its own typed sample ring:
256 samples in PSRAM, plus 256 samples in a Flash-backed ring that survives
reboot and power loss (see [docs/known_limits.md](known_limits.md) and
[docs/flash-storage.md](flash-storage.md)). `HistoryRead`/`HistoryReadRaw`
return the channel's exact built-in type for every sample, not only `Float`.
A single response page never returns more than `HISTORY_SERVICE_MAX_RETURN_COUNT`
(128) samples for one node; a bounded continuation point lets a client page
through the rest of a channel's retained window. The model retains at most 16
session-owned continuation points for 30 seconds. Points are also bound to the
channel NodeId, requested range, direction, and ring generation. Exhaustion
returns `BadNoContinuationPoints`; foreign, malformed, expired, released, or
session-closed points return `BadContinuationPointInvalid`. Rebinding or evicting
a sample invalidates outstanding points. A new sample also invalidates a
descending point because it shifts the offset from the newest record.
Restart the range query on `BadContinuationPointInvalid`. Ascending
points remain usable after an append without eviction. The Flash-backed ring is a
non-transactional cyclic buffer: losing the most recent, not-yet-flushed
samples after power loss is accepted, documented behavior, but a torn or
unreadable sample is detected and skipped, never exposed as valid data.

## Alarms (v0.4.3)

Every numeric or `Boolean` channel present at startup gets one independent
Alarms & Conditions instance, `Types.Conditions.ChannelAlarmConditionType`
(a subtype of `SystemOffNormalAlarmType`), reachable as:

```text
nsu=urn:maronari:rp2-industrial-opcua:channel-model;s=Device.Channels.c_<encoded-id>.AlarmCondition
```

Numeric channels support high, high-high, low, and low-low thresholds with
configurable hysteresis and debounce; `Boolean` channels get a discrete active
state. A channel with invalid or stale quality enters a distinct fault state
that does not overwrite its last good-quality process/discrete state, so an
operator can tell "process out of range" apart from "sensor unavailable" by
reading both fields. Acknowledgement is independent per condition, in addition
to the preserved `Device.Maintenance.AcknowledgeAllAlarms` Method. Alarm
transitions are live OPC UA events only; Flash persistence for alarm history
is out of scope for this release (scheduled for v0.8.1, OPC UA Part 11
Historical Event Access).

## Reconfiguration and restart (v0.5.0)

A configuration transaction that adds, removes, or modifies a channel (or
otherwise changes anything `model_config_requires_server_reboot()`
considers structural) always trips that diagnostic, and the same commit
step that persists the transaction arms a full OPC UA server restart. The
actual teardown/rebuild is deferred until the current
`UA_Server_run_iterate()` returns, because deleting the server inside its own
Method callback would invalidate the active call stack; it runs before another
client request can be served. Depending on transport timing, the applying
client can receive the Method result or observe the connection close first.
Client-visible sequence: every existing
session/subscription is lost (the same reconnect contract as a firmware
reboot), the client must reconnect, and after reconnecting it sees the new
configuration's address space, rebuilt through the identical
`model_build_address_space()`/`model_core_init()` codepath cold boot uses —
never a second, parallel construction path. A transaction that does not
require a restart (for example, an alarm-threshold or hysteresis change)
leaves the running server, its sessions, and its subscriptions completely
untouched. Sample- or publish-period changes are structural because those
properties are materialized in the address space; they therefore trigger the
same restart and reconnect sequence. Alarm thresholds, hysteresis, debounce,
scale/offset and history interval are runtime-only examples that do not.

**Per-channel history/alarm state on delete/modify (v0.5.0 T7)**: deleting
a channel, or modifying it in a way that changes its `driver_id` or value
type (same `channel_id`, different backing driver/type — treated
identically to delete+recreate), zeroes that channel's history ring
(PSRAM and Flash) and alarm condition instance/acknowledgement state before
the restart above runs, so no client ever observes a namespace exposing a
channel whose backing history/alarm state has already been cleared. An
untouched channel, or one whose only change is a non-identity field (e.g.
sample period), keeps its history/alarm state across the transaction. No
orphan-record audit trail is preserved — see `docs/releases/v0.5.0.md`
scope decision 7 for the full reasoning, including why this is scope
beyond `ROADMAP.md`'s literal v0.5.0 text and the accepted tradeoff against
ISA-18.2-style independent alarm-history retention.

## Compatibility and release boundary

The established `ns=1;s=Device.Channels.Temperature1` nodes remain available
for their documented deprecation period. Their value, quality, and source
timestamp are a stateless view of the same registry-owned sample as the generic
channel Value. The legacy `AlarmState` node now projects the new per-channel
condition's process/discrete state and quality fault into the original
two-level (`Normal`/`High`/`High High`/`Invalid`) string contract; `Low` and
`Low Low` have no legacy equivalent and are reported as `High`/`High High`.

## Modbus RTU configuration (v0.7.0)

The industrial pack exposes read-only driver 11 (`modbus_rtu`). The
compatibility node advertises schema 2 when the decoder is present.
`ExportConfig` returns the running profile. Profiles without RTU still
use schema 1. `GetChannelConfig` only shows a staged slot. The existing
Service role and signed configuration policy apply.

1. Start with the entire running profile from `ExportConfig`. The build
   artifact `config_export.json` describes the schema 1 seed and lacks the
   commissioned device identity. Keep the hardware revision, all slots
   and existing device fields. Set `schemaVersion` to 2. In an in-use slot
   set `driverId` to 11, `kind` to 0, `valueType` to 1 (Double),
   `sourceIndex` to 0 and `sourceFlags` to 0. For a first enabled point,
   use `enabled=true`, `flags=1`, `samplePeriodMs=2000`, `scale=1` and
   `offset=0`. Use a unique channel ID and the measured quantity's unit.
2. Merge the following member into the top-level object after `channels`.
   This fragment reads one binary32 holding-register pair from slave 1,
   starting at address 100. Its mapping index matches `sourceIndex` above.

```json
{
  "modbusRtu": {
    "baud": 19200,
    "parity": 1,
    "stopBits": 1,
    "mappings": [
      {"index": 0, "slave": 1, "function": 3, "address": 100, "type": 4, "width": 2, "byteOrder": 0, "wordOrder": 0}
    ]
  }
}
```

3. Use `static/tools/sign_config.py sign` with the device's running
   `productInstanceUri`, an increasing sequence, key ID and the exact
   `--hardware-profile` and `--firmware-profile` from its public signing
   policy. Keep the signing key outside the repository and firmware.
   The signer canonicalizes the document. Use
   `static/tools/stage_config.py import <endpoint> <file.rp2cfg> --package`
   with the existing secure client credentials. Add `--validate-only` for
   a dry run. Without that option the tool calls `ApplyImportedConfig`
   after validation and changes the running profile on success.
4. Reconnect after a structural restart and export the profile again.
   A failed commit can consume the signed sequence. Read the current
   state before retrying and sign with a higher sequence.

Each mapping index 0–7 belongs to exactly one in-use slot, even if disabled.
Use slave addresses 1–247 and FC03 or FC04. Register addresses are zero-based.
Types 0 and 1 are U16 and I16 (width 1). Types 2, 3 and 4 are U32, I32
and binary32 (width 2). Order 0 means high first, 1 means low first.
Use word order 0 for width 1. Scale must be finite and nonzero. The poll
period is 2000–60000 ms in 10 ms increments. See the
[serial settings and field limits](releases/v0.7.0-t0-design.md).

In a full profile, bit 0 of `flags` must equal `enabled`. For example,
use 7 for an enabled point with history and alarms and 6 when disabled.
The slot editor synchronizes the bit and preserves the previous history
and alarm options when a legacy client omits the flags. A new local
GPIO input uses its catalog defaults even when the profile contains RTU
points. `GetChannelConfig` escapes text and uses the profile writer's
Double precision. Its 512-byte buffer includes the terminating NUL.
Overflow returns `BadEncodingLimitsExceeded`.

Use a complete signed profile to bind or reassign a point. Clearing the
last RTU slot drops the extension. Before downgrading or disabling the
driver, verify schema 1 in both RUNNING and LAST_KNOWN_GOOD. An unsupported
committed record blocks initialization to preserve recovery evidence.

Flash records for RTU use the channel ID together with the serial settings,
mapping index and register definition, scale and offset. A different source
under the same ID cannot inherit the previous source's samples except in
the event of a 32-bit hash collision. A period-only edit retains history.
Records from development builds using ID alone are excluded for RTU.
Existing non-RTU history uses the original identifier. If the post-commit
clear times out, the next access checks the committed source before using
the ring. The first write binds and restores the current source.

Turning historization on or off does not renumber other channels' Flash
slots. At boot the service checks the last intact owner in each slot
against the configured IDs and sources, including channels with history
disabled. This also handles older images that packed only historized
channels into consecutive slots. Re-enabling a channel can recover its
remaining complete pages. Disabling history stops new samples and does
not erase the stored pages. A read error during discovery leaves history
uninitialized for the existing 30-second retry. No slot is written while
its ownership is unresolved.

Moving a channel within the registry keeps its physical Flash slot when
its ID and source are unchanged. Before allocating a slot the service looks
up the existing 32-bit identity, including dormant owners. At capacity only
a dormant owner absent from the configuration can be replaced. A second
live binding to the same identity is rejected.

At capacity, assigning a dormant slot to a replacement is provisional
until the replacement writes a valid record to Flash. If the previous
source returns first, the service checks the physical owner and moves
the replacement's staged samples to another eligible slot. The returning
source resumes its original sequence, even if UTC moved backward.
The replacement keeps its RAM ring and any full page awaiting retry.
If the destination is unavailable, the ownership scan fails or scratch
allocation fails, the service rejects the new claim and retries on a
later sample. It cannot recover unprogrammed RAM samples after power loss.
Once the replacement commits, the displaced source has no retention
guarantee in that slot.

If older firmware wrote one identity to several slots, recovery uses the
slot whose last valid record has the greatest UTC timestamp. Equal times
favor the lowest slot number. Sequences are local to each slot. A clock
rollback can therefore make the most recent write ambiguous. Recovery
does not merge or erase duplicate pages. The other slots become available
for reuse. The persisted hash and its collision limits are unchanged.

After failed Flash promotion, successful runtime rollback restores RTU
values, sample times, counters, poll deadlines and peer backoff. An aborted
serial exchange is discarded. If rollback itself fails, acquisition stops.

### RTU quality and diagnostics

| Point state | OPC UA Value status | Sample behavior |
|---|---|---|
| Waiting for first valid value | BadNotConnected | No sample or usable timestamp |
| Valid value, including recovery | Good | Update value, count and source time once |
| Timeout, CRC, exception, transport or decoding error | BadNotConnected | Retain last good value and timestamp |
| Previously good point aged at least twice its period without explicit failure | Uncertain | Retain last good value and timestamp |

Age starts at completion of the last byte in the reply. The acquisition
tick and available UTC timestamp account for processing delay in whole
milliseconds. A valid reply already two periods old counts as a reply
but cannot produce a sample or clear degradation. A failed point stays
bad even after the stale threshold. Pending polls and quality changes do
not add history samples. Alarm evaluation retains the last process state
and signals a separate quality fault until a valid value arrives.
Use `verify_channel_model.py --expect-status point0=BadNotConnected`
with the normal endpoint and security options to check an offline point.
Repeat the option for additional channels. Use `Good` or `Uncertain` for
the other states.

The first explicit failure, an enabled point still without a sample at
the 1,610 ms initial sweep deadline, or a stale point contributes reason
bit 26 to Device Health `OFF_SPEC`. Board reasons remain visible. Failure
and Check Function keep their higher priority. The RTU reason clears when
all affected points recover. This signal never controls watchdog feeds.

In RTU builds, `sensor_manager_rtu_snapshot(index, &status)` copies one
enabled slave record in ascending slave address order, at most eight.
The zero-based index is independent of the mapping and channel indices.
SensorTask updates the records under the activation mutex. The reader
tries the same mutex without waiting. Ignore output on false, including
contention, invalid index, transition or no committed sample pass yet.
The health service reads a separately guarded aggregate flag. Counters
are local diagnostics, excluded from signed JSON and the OPC UA namespace.

Each accepted group attempt counts once. A valid frame increments replies
even if an individual value fails decoding. Timeouts, CRC failures,
exceptions and other framing or transport errors have separate counters.
Entering stale and returning from degraded to healthy count once per
slave transition. All eight counters saturate at UINT32_MAX. A reboot or
committed bus replacement resets them on first service. A rejected
candidate preserves counters when the previous bus is restored. Changing
the timezone or AssetId through its setter preserves pending requests,
counters and backoff. A latched transmitter failure closes the shared port.
The scheduler attempts to reopen it every two seconds until successful or
the schedule is stopped. Local channels continue and stale checks remain
active. An ordinary timeout backs off only the affected slave.

`last_exception` and `last_failure` retain the most recent exception code
and RTU failure cause across recovery. Zero denotes no prior event.
`age_ms` is the saturating age of the latest valid published point on that
slave at the last service pass. It is unavailable unless `has_good` is true.
`backoff_ms` reports remaining transport backoff, excluding the wait for
the next scheduled poll. Check individual channels for point quality.

## Modbus TCP client (v0.7.1)

Check SupportedDrivers for driver 12 (`modbus_tcp`) and schema maximum 3.
Only installed adapters are available. Driver 11 stays RTU. A TCP slot
uses an analog Double, sourceFlags 0 and sourceIndex 0–7. A disabled
in-use slot still owns its mapping. The signed full profile contains
`modbusRtu` only if RTU is present, followed by `modbusTcp` as shown in
[the schema 3 example](releases/v0.7.1-t0-design.md#4-configuration-and-public-contract).
Use explicit IPv4, port and unit. Only FC03/04 reads are allowed.

For example, migrate a schema 2 profile by keeping its RTU section,
adding a slot with driverId 12, sourceIndex 0 and samplePeriodMs 2000,
setting schemaVersion to 3 and appending the following member.

```json
"modbusTcp":{"endpoints":[{"index":0,"ipv4":"192.168.10.20","port":502,"unit":255}],
"mappings":[{"index":0,"endpoint":0,"function":3,"address":100,"type":4,"width":2,"byteOrder":0,"wordOrder":0}]}
```

Sign the complete document with sign_config.py and stage the RP2CFG01
package with stage_config.py --package. Use a new sequence for every
attempt. A slot edit cannot create or redirect a mapping. Clearing
the final TCP slot removes the TCP extension and restores schema 2
with RTU or schema 1 without it. Before firmware downgrade verify both
RUNNING and LAST_KNOWN_GOOD with the target decoder. Period changes
preserve history. Endpoint, mapping or scaling changes start a new source.

## Computed channels (v0.7.2)

Check ListDrivers for driver 13 before preparing a signed profile.
A computed channel has ChannelKind 4, ValueType 1 (Double), Writable false,
scale 1 and offset 0. Its sourceIndex addresses a definition. Use existing
channel IDs as inputs. NodeIds, BrowseNames and the Value, status, timestamp,
alarm and history paths follow the ordinary channel model. The ListDrivers
buffer accommodates 896 bytes including the terminator. GetChannelConfig
still has a 512-byte buffer and adds one computed object for driver 13.

Schema 4 retains the existing signed package format. Append the computed
array to the exported profile after any Modbus sections. For example, a
linear result L = 2 * A + 1 and a moving average of its last four samples
use sourceIndex 0 and 1 respectively. This fragment needs matching channel
slots and an existing numeric source A.

The [worked example](examples/computed_channels.json) supplies slots 8 and
9 for L and M. Start with a current full export with those slots free and
an enabled numeric A sampled every 1,000 ms. Set schemaVersion to 4, replace
the two matching slots and add the computed array. Preserve every other
slot and device field. If A has a different ID, update x in definition 0.
Sign the complete document with sign_config.py and use stage_config.py
with --package. The example alone is a fragment and cannot be uploaded.

```json
{"computed":[{"index":0,"op":1,"x":"A","y":"","n":0,"a":2,"b":1},{"index":1,"op":7,"x":"L","y":"","n":4,"a":0,"b":0}]}
```

Operations 1-10 are linear, sum, difference, ratio, minimum, maximum,
moving average, RMS, delta and rate. Use an empty y for unary operations.
Only linear uses a and b. Only average and RMS use n (2-32).
At most eight definitions share 128 window samples and the existing
16 channel slots. Activation validates dependencies and rejects cycles,
missing sources and oversized escaped responses. A firmware image without
computed support rejects schema 4. Before downgrading, verify that both
RUNNING and LAST_KNOWN_GOOD are readable by the target firmware.

Windows restart empty after reboot. Warm-up and quality-only changes
do not create good history samples. Changes to a dependency can change the
derived history identity even when the channel ID stays the same. See
[the design](releases/v0.7.2-t0-design.md) for quality, freshness and
source-time rules and [T5 evidence](releases/v0.7.2-t5-verification.md)
for test coverage.
