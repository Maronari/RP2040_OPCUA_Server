# RP2350 OPC UA Device Platform

This repository contains firmware for an RP2350-based
industrial OPC UA device with PSRAM and W5500 Ethernet. The reference target is
`waveshare_core2350b_16mb_psram8mb`; the default application target is
`device_profile_basic`.

## Release Status

The v0.7.2 development build supports optional read-only
[computed channels](docs/channel_model.md#computed-channels-v072).
Set `FIRMWARE_ENABLE_COMPUTED_CHANNELS=ON` to install driver 13. The default is OFF.
Signed profiles that use it require schema 4. Existing profiles keep schemas 1-3.
The default OTA signing input also has computed channels OFF.
See the [profile example](docs/examples/computed_channels.json) and
[T6 build results and open checks](docs/releases/v0.7.2-verification.md).
See the [numeric kernel](docs/releases/v0.7.2-t1-verification.md),
[dependency graph](docs/releases/v0.7.2-t2-verification.md),
[transaction tests](docs/releases/v0.7.2-t4-verification.md) and
[consumer checks and measurement limits](docs/releases/v0.7.2-t5-verification.md).

The [v0.7.1 development build](docs/releases/v0.7.1-verification.md)
adds a read-only Modbus TCP client for up to two IPv4 endpoints and
eight mappings. The industrial pack enables TCP and RTU independently.
Set `FIRMWARE_ENABLE_MODBUS_TCP=OFF` to omit TCP. The production base
pack excludes both. Use a [signed schema 3 profile](docs/channel_model.md#modbus-tcp-client-v071)
with a trusted configuration key. Validate the installed drivers before
import or downgrade. Hardware load and recovery checks remain open.

The [v0.7.0 release](docs/releases/v0.7.0-verification.md)
supports a read-only Modbus RTU master (FC03/04) on the industrial pack.
Use a [signed schema 2 profile](docs/channel_model.md#modbus-rtu-configuration-v070)
to configure up to eight channels on one bus. The build needs a trusted
public configuration key to accept signed imports. Set
`FIRMWARE_ENABLE_MODBUS_RTU=OFF` to omit the driver. The reference profile
excludes it. Failed or stale points contribute to Device Health `OFF_SPEC`.
See [RTU quality and diagnostics](docs/channel_model.md#rtu-quality-and-diagnostics)
for recovery behavior and per-slave counters. The [review follow-up](docs/releases/v0.7.0-fixes-verification.md)
covers regression tests and updated build sizes. RS-485 electrical qualification remains open.

The current builds carry version 0.7.1. No release tag or hardware
qualification is implied. The industrial adapter is **compile/mock validated,
not hardware qualified**. See the [changelog](CHANGELOG.md) for compatibility
and downgrade requirements.

The preceding v0.6.2
[T7.1 artifact review](docs/releases/v0.6.2-t7.1-verification.md)
resolves the version and Bank A size findings from the
[T7 acceptance review](docs/releases/v0.6.2-t7-verification.md).
Release signing, reference hardware, endurance and client checks remain open.

The v0.6.2 baseline gates runtime watchdog service on seven progress
reports. The [supervision limits and host results](docs/releases/v0.6.2-t2.2-verification.md)
are provisional pending RP2350 measurements. The [boot journal](docs/releases/v0.6.2-t3-verification.md)
retains reset evidence after OTA confirmation. Read a Flash dump offline with
`python static/tools/dump_diag_journal.py dump.bin`.

The [T6 host campaign](docs/releases/v0.6.2-t6-verification.md) exercises
allocation and Flash failures, corrupt configuration, driver timeouts,
link flaps and interrupted commits. Run with native GCC, CMake, Python
and cryptography from the repository root.

```sh
cmake -S static/tests/fault_campaign -B build-fault -DCMAKE_C_COMPILER=gcc
cmake --build build-fault --target fault_campaign
```

The report is written to `build-fault/campaign.json`. The host target is
separate from firmware builds and adds no device control surface.

[Runtime recovery](docs/releases/v0.6.2-t5-verification.md) covers link and
lease loss, MQTT reconnects, stale time, optional PSRAM allocations, history
storage failures and SecureChannel capacity. These paths have host coverage.
The network heap still requires working PSRAM at boot.

The [industrial profile](docs/releases/v0.6.2-t4-verification.md) now gates
the RP2350 and TPS3851 watchdogs together. Nine board signals contribute to
DeviceHealth. This profile has compile and mock coverage only. Confirm CWD
strapping and measure WDI timing before board qualification.

[`v0.6.1` — Security and Provisioning Hardening](https://github.com/Maronari/RP2040_OPCUA_Server/releases/tag/v0.6.1)
is the latest published release. The signed OTA archive and factory UF2 are for
the Core2350B + W5500 reference configuration. The release adds an enforced
permission matrix, a factory-password block, a bounded commissioning window,
recoverable identity and trust rotation, signed configuration packages and a
persistent audit journal.

**The published 0.6.1 image has not run on a board yet.** Board evidence comes
from earlier builds of the same branch. Test it on a bench before installing it
on devices in service. The
[verification report](docs/releases/v0.6.1-verification.md) lists the evidence,
the open items and the accepted exceptions: no UaExpert pass and no hardware
power-cut test. See also the [permission matrix](docs/security-permissions.md)
and the [threat model](docs/security-threat-model.md).

[`v0.6.0` — Signed OTA and Recoverable Boot](https://github.com/Maronari/RP2040_OPCUA_Server/releases/tag/v0.6.0)
added signed package verification, a bounded boot confirmation window, recovery
to the previous working image, and OPC UA OTA diagnostics.

For migration from `v0.5.2`, install the new loader and initial signed
image over USB or SWD. Follow the [migration procedure](docs/releases/v0.6.0.md#approved-legacy-client-migration)
before sending signed OTA updates. The [v0.6.0 reference-board verification report](docs/releases/v0.6.0-t6-verification.md)
records the power-cut tests, package rejection cases, and recovery timing.
Industrial firmware is compile/mock validated. Industrial hardware
qualification and manual UaExpert verification remain open.

## Benchmark Baseline

The [v0.5.2 reference-board baseline](docs/releases/v0.5.2-baseline.md) records
two measured profiles. Explicit synthetic benchmark builds cover 1, 4, 8, or
16 channels at 1 or 10 Hz with independently selectable events and history.
They preserve the persisted `dev_benchmark` preset. The plaintext endpoint is
available only in the explicit test profile.

The test-only `resource-exhaustion` image runs before configuration, network
and OPC UA startup. The reference board passed 100 bounded fill/fail/free
cycles each for FreeRTOS Heap and PSRAM.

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
- Signed OTA with an A/B/C Flash layout, redundant boot state, bounded health
  confirmation, and authenticated fallback.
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
  an authenticated Admin session over a secure channel.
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
- Production OPC UA startup requires successful network interface initialization.
  The wildcard TCP listener can start before an Ethernet link or a DHCP lease is
  available. Synthetic benchmark profiles retain lease-inclusive startup timing.
- The [T5 packaging and signing report](docs/releases/v0.6.0-t5-verification.md)
  documents the factory and OTA artifacts, build provenance, and required GitHub
  protections.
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

CI builds Debug and Release for both driver packs and a second industrial
Debug image with RTU disabled. It checks the configured option against the
requested matrix entry and the linked symbols in both application images.
GNU builds with RTU enabled retain full DWARF using zlib-compressed debug
sections. This reduces ELF storage without changing Flash load or SRAM.
Release uses `-Os`
for C, C++ and assembly. The GNU loader verifier retains its target-specific
`-O2` timing setting. Configure the reference Release build as follows.

```sh
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DFIRMWARE_DRIVER_PACK=base -DOTA_BUILD_BOOTLOADER=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-release --target all ota_artifacts
python static/tools/verify_version_integrity.py --build-dir build-release --expected-build-type Release --expected-tag v0.7.1 --require-ota-payload
```

These commands check an unsigned build. The reference Release job alone
supplies signing inputs on tag pushes. The protected workflow still requires
the public OTA and configuration policies and separate signing approval.

The reference Debug checks include these artifacts:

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
- `firmware` builds both packs in Debug and Release and checks size, version,
  optimization, OTA payload identity and artifact integrity.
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
