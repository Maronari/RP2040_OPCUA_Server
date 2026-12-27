# RP2350 OPC UA Device Platform

This repository contains firmware for an RP2350-based
industrial OPC UA device with PSRAM and W5500 Ethernet. The reference target is
`waveshare_core2350b_16mb_psram8mb`; the default application target is
`device_profile_basic`.

`v0.5.1` (Driver SDK and Industrial Board Driver Integration) is released at
tag commit `2881230c2ccbb98b8701730c4de930dc95da30fc`. Its industrial drivers
are **compile/mock validated, not hardware qualified**; release publication
does not complete the missing checks recorded in
[the v0.5.1 release plan](docs/releases/v0.5.1.md).

The current development target is `v0.6.1` (Security and Provisioning Hardening).
See [the implementation plan](docs/releases/v0.6.1.md),
[permission matrix](docs/security-permissions.md) and
[working threat model](docs/security-threat-model.md). The owner confirmed
v0.6.0 completion on 2026-12-08; it has no separate commit or release SHA.
Build metadata reports `0.6.1`, but v0.6.1 is not released yet. The
[verification report](docs/releases/v0.6.1-verification.md) lists the evidence
and the accepted exceptions: no UaExpert pass and no hardware power-cut test.

The [T0 design freeze](docs/releases/v0.6.0-t0-freeze.md) fixes the signed-OTA
contracts and checked engineering budgets.

The [T1 native verifier](docs/releases/v0.6.0-t1-verification.md) adds bounded
signed-manifest/image verification using isolated vendored mbedTLS primitives.
T2 adds the A/B/C Flash layout, redundant boot metadata and authenticated
loader recovery. The loader requires an explicitly provisioned verification
policy. On 2026-12-20 a bench-signed image was installed and confirmed on the
reference board, and an unhealthy candidate was rolled back.

The opt-in [T0 measurement builds and collection procedure](docs/releases/v0.6.0-measurements.md)
cover startup timestamps, stack observations and a separately guarded RAM
Flash experiment. Preparation/build success does not establish hardware results.

Production OPC UA startup does not require a DHCP lease or an Ethernet cable. The
network interface must initialize successfully; an addressless boot uses the
existing wildcard TCP listener so clients can connect when an address arrives.
This startup behavior is a prerequisite for OTA readiness measurements, not
an implemented OTA confirmation policy.
Explicit synthetic benchmark builds retain their previous lease-inclusive
startup timing.

The owner confirmed completion of `v0.5.2` on 2026-10-24, with source baseline
`2a0bcd8027b37e176e3264f739ee70cfb105e64b`. No local `v0.5.2` tag was present.
Its [measured baseline](docs/releases/v0.5.2-baseline.md) retains two passing
reference-board profiles and 190 explicit `not-run` cells. Historical manual
UaExpert evidence remains unrecorded; completion does not assert that check passed.
See [the v0.5.2 plan](docs/releases/v0.5.2.md) and verification report for details.
The T3 resource subtree `Device.Diagnostics.OpcUa` adds read-only
service/admin diagnostics for sessions, secure channels, subscriptions,
monitored items, Publish requests, event queues, ServiceFault rejections and
event drops; see [verification status](docs/releases/v0.5.2-verification.md).
T4 adds explicit test-only synthetic benchmark firmware profiles for 1/4/8/16
channels at 1/10 Hz, with independent event/history switches and either the
normal Basic256Sha256/SignAndEncrypt endpoint or an explicitly selected
plaintext test endpoint. These profiles do not replace or renumber the
persisted `dev_benchmark` preset.
T5 measurement semantics and remaining timing-evidence requirements are
described in [the client measurement guide](docs/releases/v0.5.2-t5-client.md).
T2 also has a dedicated `resource-exhaustion` reference-board image. It runs
before configuration, network and OPC UA startup, performs 100 bounded
fill/fail/free cycles for FreeRTOS Heap and PSRAM, and emits one validated JSON
record over USB serial. It is a test-only profile and does not write persistent
configuration. The reference board passed all 100 Heap and 100 PSRAM cycles on
2026-10-11; this result does not qualify the industrial board.

## What The Firmware Already Implements

- Layered firmware split into `drivers`, `services`, `opcua_model`, `ota`, and
  `app`.
- RP2350 board support with external PSRAM and W5500 Ethernet.
- FreeRTOS + lwIP based OPC UA server runtime using open62541.
- Persistent staged/running configuration with export/import/reset flows.
- Role-aware authentication, trust-list management, identity rotation, and
  security-state persistence.
- DI/AMB-oriented asset and maintenance model with a persisted maintenance
  journal from `v0.3.3`.
- OTA Flash layout, redundant boot state and bounded signed image verification.
- Build-time generated configuration export and OTA/layout manifests.
- A bounded, manager-owned multi-channel runtime with coherent typed snapshots,
  Unix-microsecond source timestamps, explicit driver lifecycle/capabilities,
  and deterministic hardware-resource conflict rejection.
- A discovery-based generic channel address space with the deterministic NodeId,
  metadata, timestamp, quality, and write contract documented in
  [docs/channel_model.md](docs/channel_model.md).
- Per-channel history (typed PSRAM ring plus a Flash-backed ring surviving
  reboot/power loss) exposed through a generalized OPC UA `HistoryRead` with
  bounded continuation points.
- Per-channel Alarms & Conditions (high/high-high/low/low-low with
  hysteresis and debounce for numeric channels, a discrete state for Boolean
  channels, and a quality-fault state that never overwrites the last
  good-quality alarm state) with independent per-condition acknowledgement.
- A real transaction pipeline for runtime configuration (validate -> persist
  staged -> stop -> activate -> verify -> commit/rollback) backed by a
  staged/running/last-known-good Flash region, a real configuration schema
  version with migration functions (Flash-binary and JSON import/export),
  and exhaustive missing-driver reporting.
- A controlled full OPC UA server restart, synchronously triggered by any
  transaction that changes the running model, and per-channel history/alarm
  state cleanup on channel delete/modify.
- Runtime configuration presets (`sensor_node`, `remote_io` and
  `dev_benchmark`, all proven against the full transaction pipeline) and firmware/configuration
  compatibility data (profile, hardware revision, schema version, supported
  drivers/capabilities) exposed through the management model.

## Current Boundaries

- OTA Finalize requires a signed manifest. Use `stage_ota.py --signed-manifest`
  with the payload metadata for upload and verification. Use a separate
  `stage_ota.py --activate` request to commit the verified candidate and
  schedule a reboot. Both signed-manifest attachment and activation require
  an authenticated Admin session over a secure channel. Production signing
  and provisioning remain release gates.
- v0.6.1: remote configuration import accepts a signed
  `RP2CFG01` package (`sign_config.py sign`, then
  `stage_config.py import --package`) bound to the device's
  `productInstanceUri`, hardware/firmware profile and a replay-protected
  sequence. Unsigned JSON import is rejected (`UNSIGNED_REJECTED`) unless the
  Admin commissioning window is open or the firmware is a test profile.
  Firmware without a `CONFIG_SIGNING_POLICY` accepts no signed package
  (`NO_CONFIG_KEYS`). See
  [the signed configuration design](docs/releases/v0.6.1-signed-config-design.md).
- v0.6.1: security audit events are also kept in a bounded
  persistent journal in Flash (trust slot 1, at least the 240 newest records,
  rate limited, with counted drops). It has no OPC UA read path in v0.6.1:
  dump the region over USB or SWD and decode it with
  `static/tools/dump_audit_journal.py`. Unknown usernames in failed logins are
  recorded as `<unknown-user>`. See
  [the audit journal design](docs/releases/v0.6.1-audit-journal-design.md).
- v0.6.1: operational security policy
  ([security-operations-policy.md](docs/security-operations-policy.md)).
  Change the factory `admin`/`admin` password and sign in again. Sessions
  opened with the factory password receive `BadUserAccessDenied` for every
  Admin method except `ChangePassword` until reauthentication. New
  passwords need at least 8 bytes (pass 8-byte or longer role passwords to
  `verify_maintenance_workflow.py --bootstrap-users`; its defaults are shorter). Once SNTP has synchronized the clock,
  client certificates outside their validity period are refused
  (`BadCertificateTimeInvalid`). Build-embedded identity and trust assets only
  seed an empty store, so they no longer undo a remote rotation, and a build
  with `OTA_RELEASE_POLICY` refuses an embedded device private key. Lost admin
  password: erase-and-reseed over USB (verified on the reference board) or SWD
  (not run); the image must carry a build trust list.
- v0.6.1: the server certificate must carry the device
  ApplicationUri (`urn:rp2-opcua:<serial>` unless configured) as its URI SAN.
  `GetCertificateState` and `ExportCertificateMetadata` now also report
  `certificateApplicationUri` and `applicationUriMatches`. A mismatch is
  logged and audited (`identity-uri-mismatch`), but the server keeps
  starting so the identity can still be rotated. Issue a matching identity
  with `rotate_identity.py generate` (key written outside the repository,
  owner-only: mode 0600 on POSIX; on Windows a protected DACL with a single
  entry for the current user, verified before the key is written); `rotate_identity.py import` refuses a mismatched certificate
  before upload. See
  [the ApplicationUri design](docs/releases/v0.6.1-application-uri-design.md).

The [T5 packaging and signing report](docs/releases/v0.6.0-t5-verification.md)
describes the generated factory and OTA artifacts, build provenance, and
the GitHub protections required before production signing.
- Alarm history is not persisted to Flash (live OPC UA events only); OPC UA
  Part 11 Historical Event Access is scheduled for v0.8.1. A structural
  configuration transaction always triggers a full controlled OPC UA server
  restart rather than live, in-place namespace mutation — a deliberate,
  permanent architectural choice (see `docs/channel_model.md`), not deferred
  work.
- No physical hardware power-cut test has been performed against the v0.5.0
  configuration transaction pipeline (host-test fault injection only); a
  device that has run v0.4.0-v0.4.3 firmware does not have its configuration
  migrated in place when it upgrades to v0.5.0. See
  `docs/known_limits.md#v050-accepted-residual-risks`.
- The built-in `adc_voltage` channel driver is limited to protected low-voltage
  RP2350 ADC use and is not the industrial `AI0..AI3` implementation from
  `HARDWARE_MVP.md`; industrial analog inputs require the dedicated external
  ADC/frontend driver scheduled by the later hardware-driver work.
- The release baseline is RP2350 + PSRAM + W5500. The older RP2040-oriented
  README positioning is obsolete.

## Repository Layout

```text
.
+-- app/                    # Device-profile targets and generated exports
+-- bootloader/             # OTA bootloader target
+-- cmake/                  # Authoritative build/version inputs
+-- drivers/                # Hardware-facing drivers
+-- ota/                    # OTA layout, state, tooling, and artifacts
+-- opcua_model/            # Modular OPC UA address-space and callback adapters
+-- services/               # Runtime/business services
+-- static/tests/           # Host-test sources
+-- static/tools/           # Verification, staging, and release scripts
+-- .github/workflows/      # Blocking CI jobs
+L-- libraries/             # Pinned third-party sources and SDKs
```

## Reference Build

The authoritative local reference build for this release is the Debug RP2350 +
W5500 workflow from `AGENTS.md`:

```powershell
C:\msys64\mingw64\bin\cmake.EXE -DCMAKE_BUILD_TYPE:STRING=Debug -DPICO_BOARD:STRING=waveshare_core2350b_16mb_psram8mb -DOTA_ROM_PRIMARY_APP:STRING=ON -DOTA_BUILD_BOOTLOADER:STRING=OFF -DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE -DCMAKE_C_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-gcc.exe -DCMAKE_CXX_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-g++.exe --no-warn-unused-cli -S E:/Projects/RP2040_OPCUA_Server -B e:/Projects/RP2040_OPCUA_Server/build -G Ninja
C:\msys64\mingw64\bin\cmake.EXE --build e:/Projects/RP2040_OPCUA_Server/build --config Debug --target all --
```

For Linux CI, the matching workflow configures the same board and build type
with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and builds the default `all` target.

To configure a T4 benchmark image, add the explicit selector and every workload
axis, for example:

```powershell
-DFIRMWARE_BENCHMARK_PROFILE=synthetic -DFIRMWARE_BENCHMARK_CHANNELS=16 -DFIRMWARE_BENCHMARK_RATE_HZ=10 -DFIRMWARE_BENCHMARK_CLIENTS=4 -DFIRMWARE_BENCHMARK_SECURITY=test-none -DFIRMWARE_BENCHMARK_EVENTS=ON -DFIRMWARE_BENCHMARK_HISTORY=ON
```

The T2 allocator test uses the same reference build command with
`-DFIRMWARE_BENCHMARK_PROFILE=resource-exhaustion`. Its generated
`resource_exhaustion_profile.json` records the fixed workload and test-only
status. Capture and validate the board result with:

```powershell
py -3.12 static/tools/capture_resource_exhaustion.py --port COM6 --output static/benchmarks/v0.5.2/evidence/resource-exhaustion-raw.json
py -3.12 static/tools/validate_resource_exhaustion_evidence.py static/benchmarks/v0.5.2/evidence/resource-exhaustion-raw.json
```

The selector accepts only the frozen v0.5.2 matrix and only the reference
`base`/W5500 target. `test-none` cannot be selected without the synthetic test
profile. Benchmark builds ignore persisted configuration and reject runtime
configuration mutations so the exported workload cannot drift. They generate
`build/benchmark_profile.json`; `static/tools/benchmark_profiles.py` verifies
that metadata and the generated `config_export.json` against the profile ID.

## Release Artifacts

The `v0.4.2` release workflow treats these as required artifacts for the
reference Debug build:

- `device_profile_basic.elf`
- `device_profile_basic.uf2`
- `device_profile_basic.bin`
- `build/config_export.json`
- `build/generated/ota_layout/ota_layout.json`
- `build/reports/size.txt`
- `build/reports/sections.txt`
- `build/reports/version_integrity.json`
- `build/reports/opcua_public_contract.json`
- `build/reports/cppcheck.xml`
- `build/reports/cppcheck.txt`

The version verifier checks that the authoritative CMake version, CMake cache,
firmware compile definition, generated config export, generated OTA/layout
manifest, and release-artifact evidence agree. Tag builds must use
`vX.Y.Z == X.Y.Z`.

## Verification

The blocking `v0.4.2` CI split is:

- `host`: the deterministic host/static suite runner plus its explicit injected
  failure proof, the blocking `v0.4.1` public OPC UA inventory comparison, and
  the generic channel-model contract checks.
- `firmware`: reference Debug configure/build, size reporting, version
  verification, and positive/negative artifact checks.
- `analysis`: first-party cppcheck over `drivers`, `services`, `opcua_model`,
  `ota`, `bootloader`, and `app`, excluding generated/vendor noise.

Renode is not a required release gate for this board. Until an asserted RP2350
emulation target exists, emulator work remains an explicit manual experiment.

## Versioning

`cmake/firmware_version.cmake` is the only editable firmware version source.
Runtime firmware revision, CMake project version,
generated config export, OTA/layout metadata, and release verification all
derive from that file.

## Release History

See [CHANGELOG.md](CHANGELOG.md) for the release history and peeled tag commit
SHAs.
