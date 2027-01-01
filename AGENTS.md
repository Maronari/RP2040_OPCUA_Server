# Contributor Instructions

`ROADMAP.md` is the authoritative implementation plan for this repository.
Read it before planning or changing code.

If this file, the applicable release plan, and `ROADMAP.md` disagree, stop
before editing and report the conflict. Do not modify `ROADMAP.md` while
implementing or releasing a version. Roadmap changes require a separate,
explicit roadmap-maintenance task. Do not modify this file or the applicable
release plan unless the task explicitly includes instruction or release-plan
maintenance.

## Scope and release discipline

- Work only on the development target named at the top of the roadmap.
  Follow `docs/releases/v0.7.2.md` for **v0.7.2 — Computed Channels and Edge Functions**.
  Use the v0.7.1 tag (PR #29) at
  `0bf6a797a0dbeb83353639f1768797f0cd8699a4` as the development baseline.
  Retain v0.7.0 at `77a3aa4c83868fb87737739b2f4f2d12528db357`.
  Retain merged v0.6.2 at `ba7c71e02ef464607290eb554edbbee7f83a310b`,
  v0.6.1 at `0a395caae59e86d803e74a7f98911be2da294cdb` and historical
  v0.5.2 compatibility and benchmark comparisons.
- Do not pull features, persistence, refactors, or abstractions from later
  releases into the current release. Do not change release scope or `ROADMAP.md` unless explicitly requested. If the requested work is outside the current target, report it and stop before implementation.
- Stop when the current release acceptance criteria are met. Do not add
  speculative APIs or companion features.
- Do not implement any item explicitly deferred beyond v1.0.0.
- Preserve existing public NodeIds, BrowseNames, method signatures,
  configuration fields, and behavior unless the roadmap includes a documented
  deprecation and migration path.
  The v0.6.0 roadmap explicitly approves rejecting CRC-only unsigned OTA
  activation. Preserve method signatures and identifiers; follow the signed
  client and initial USB/SWD migration in `docs/releases/v0.6.0.md`.
- When releasing a version, report the roadmap checklist status and release
  commit SHA in the final report without modifying `ROADMAP.md`.

## Required workflow

Before editing:

1. Inspect the affected implementation, public headers, configuration schema,
   stable NodeIds, CMake integration, and verification scripts.
2. Search for existing functionality before adding a new service, helper, or
   abstraction. This repository already contains channel scaffolding, role-based
   security, Events/A&C, Methods, HistoryRead, PubSub/MQTT, persistent
   configuration, OTA staging, certificate/trust management, PSRAM allocation,
   FULL Namespace 0, DI, and AMB support.
3. Write a file-level implementation plan limited to the current roadmap
   version. Identify public-contract and resource-limit effects.
4. Preserve unrelated working-tree changes. Never overwrite or clean files that
   are outside the task.

## Subagents

Do not spawn subagents. The project agents in `.codex/agents` were removed at
the owner's request on 2026-12-19: they duplicated each other's work at high
cost. The primary agent maps the code, implements, builds, verifies and
reviews its own diff before reporting. Names such as `code-mapper`,
`embedded-systems`, `iot-engineer`, `build-engineer` and `code-reviewer` in
release plans and design records are historical role labels, not agents to
launch; the work they describe is done by the primary agent.

## Architecture boundaries

- Services own business and runtime state. OPC UA callbacks are adapters: they
  validate and convert arguments, call service APIs, map service results to
  deterministic OPC UA status codes, and update/publish the model from returned
  state. They must not contain maintenance, configuration, alarm, security, or
  OTA state machines.
- Drivers own hardware. Code under `services/` must not configure or access ADC,
  GPIO, SPI, I2C, Flash, or other peripherals directly.
- Keep service public APIs independent of open62541 types where practical.
- Native drivers are statically compiled firmware. Configuration may select an
  installed driver by stable `driver_id`, but must never upload or execute
  driver code, scripts, bytecode, or dynamically loadable modules.
- Build-time driver selection must permit disabled drivers to be removed from
  the ELF. Inactive compiled drivers must not reserve permanent runtime memory.
- Do not duplicate state. Use one service-owned transaction for related
  maintenance state, state NodeId/text, planned fields, and condition metadata.

## Embedded-system rules

- Bound every queue, ring, journal, continuation point, session table,
  subscription table, log, string, and temporary buffer explicitly.
- Define deterministic behavior at capacity and on invalid input, allocation
  failure, partial initialization, timeout, and rollback. Never silently fall
  back to unsafe defaults.
- Avoid long critical sections and blocking unrelated channels or clients.
- Make cross-task ownership and synchronization explicit; do not retain borrowed
  pointers unless their lifetime is guaranteed and documented.
- Measure SRAM, PSRAM, task-stack, ELF-section, UF2, and BIN impact for changed
  runtime features.
- Use a single version source for runtime firmware revision, OTA metadata,
  configuration export, artifacts, tags, and documentation.

## Automatic C code complexity analysis

Automatically run `uvx lizard --csv <affected-files>` on first-party C
sources and headers (`.c`, `.h`) when creating or modifying them. Pass the
affected file paths explicitly. Exclude generated code and third-party libraries.

- Before editing existing files, record per-function metrics from the current
  working tree and identify functions above the thresholds below.
- After editing, rerun Lizard on all affected files. Compare modified functions
  with their baseline and assess new functions against the thresholds directly.
  Review increases and explain significant changes in the final report.
- Flag cyclomatic complexity (CCN) above 15 as a warning and above 25 as
  critical. Flag function length (NLOC) above 100 as a warning and above 150
  as critical. Warn on more than 6 parameters.
- Prefer readable functions with clear ownership. Preserve timing, resource
  limits and public contracts. Avoid unrelated refactoring or splitting
  functions solely to reduce metrics.
- Lizard is advisory only. Neither findings nor tool failures block builds,
  CI or task completion. Report unavailable measurements and continue with
  all required verification.

## v0.6.0 constraints

- Preserve the v0.5.2 public/configuration contract and benchmark evidence.
  Do not renumber persisted driver/preset IDs or existing public NodeIds.
- Preserve synthetic benchmark profiles and physical `dev_benchmark` behavior.
  Plaintext security remains restricted to explicit test profiles; production
  security, authorization and resource capacities remain unchanged by default.
- Metrics retain bounded collection/output, units, lifetime, overflow,
  synchronization and unavailable-data semantics. Never report missing data as
  zero or present static layout estimates as runtime measurements. Keep SRAM,
  PSRAM, Flash, static sections, runtime peaks and stack watermarks separate.
- `config_channel_driver_id_t` is persisted: append new IDs only, never reuse
  or renumber. Industrial self-test must distinguish passed, unavailable/not
  present and failed; absent hardware is neither a passed test nor a board fault.
- Reuse existing OTA state, Flash coordination, staging, mbedTLS and tools.
  Freeze manifest serialization, signature coverage, trusted-key provisioning,
  compatibility identity, anti-rollback policy and recovery layout before coding.
- Verify SHA-256 and ECDSA P-256 before bootability. Never expose signing
  private keys in firmware, configuration export, logs or committed artifacts.
- Preserve a bootable known-good image. A failed-state flag alone is not rollback.
  Bound attempts, confirmation time, retries, buffers and recovery operations.
- Keep OTA confirmation scoped to the candidate boot window. Define explicit
  watchdog ownership at the handoff to v0.6.2 runtime supervision. Runtime
  feeds must never extend the confirmation deadline or mask rollback.
- Reference-board runnable verification remains RP2350 + W5500. Industrial
  drivers must not initialize on reference boot. Industrial artifacts remain
  **compile/mock validated, not hardware qualified** until ROADMAP section 5.2.
- Keep board pin/bus bindings separate from protocol logic. Hardware-profile
  and board-revision compatibility must be explicit, never inferred from MCU alone.
- Signed OTA is not a claim of hardware secure boot or physical tamper resistance.
  Record key/recovery trust assumptions and development override behavior.
- Follow the owner-approved operational decisions in `docs/releases/v0.6.0.md`:
  user-requested upload and separate activation, one candidate launch attempt,
  measured short confirmation window, OTA-owned recovery during that window, compatible
  configuration rollback and blocked persistent mutations while unconfirmed.
  Do not add automatic update/retry policy or fixed 60-second/three-attempt defaults.
- Signing runs only in a manually approved protected GitHub Environment for
  protected release tags from the main branch with mandatory checks passed.
  Keep the private key in an environment secret, available only to the signing
  job; never grant it to PR or ordinary build jobs or accept arbitrary binaries
  for signing. Repository environment/ruleset configuration requires actual
  platform configuration and evidence; workflow YAML alone does not prove it.

## Build and verification

The reference target is RP2350 + W5500:
`waveshare_core2350b_16mb_psram8mb`. Keep generated output in an out-of-tree
build directory.

Required single Debug build:

```sh
C:\msys64\mingw64\bin\cmake.EXE -DCMAKE_BUILD_TYPE:STRING=Debug -DFIRMWARE_DRIVER_PACK:STRING=base -DPICO_BOARD:STRING=waveshare_core2350b_16mb_psram8mb -DOTA_ROM_PRIMARY_APP:STRING=ON -DOTA_BUILD_BOOTLOADER:STRING=OFF -DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE -DCMAKE_C_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-gcc.exe -DCMAKE_CXX_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-g++.exe --no-warn-unused-cli -S E:/Projects/RP2040_OPCUA_Server -B e:/Projects/RP2040_OPCUA_Server/build -G Ninja
C:\msys64\mingw64\bin\cmake.EXE --build e:/Projects/RP2040_OPCUA_Server/build --config Debug --target all --
```

For every feature:

- Add positive, negative, authorization, illegal-state, and resource-limit tests.
  Add reboot/power-loss tests when persistence is involved.
- For v0.6.0, follow `docs/releases/v0.6.0.md`: host/mock and blocking
  cppcheck, reference Debug and retained industrial builds, signature and
  compatibility rejection, power-loss fault injection, real fallback boot and
  health-confirmation tests. Hardware results require an actual board.
- Verification scripts must exit nonzero on failure. CI release gates must
  actually fail; do not use `continue-on-error`, unconditional `|| true`, or
  smoke tests that assert no behavior.
- Complete one Debug build for the reference target with no new first-party
  warnings.
- Confirm affected behavior with an automated open62541/asyncua client and
  UaExpert when public OPC UA behavior is touched.
  Compare the public contract and exported NodeSet/inventory against the
  v0.7.1 and v0.7.0 tags, merged v0.6.2 source, the v0.6.1 tag and the historical
  v0.5.2 source baseline
  (`2a0bcd8027b37e176e3264f739ee70cfb105e64b`) and
  document every intended addition.
- Record artifact sizes and memory/stack impact. Update public NodeId/schema
  documentation, README, release notes, and tools when affected.
- Report commands actually run and any validation that could not be run. Do not
  claim hardware, UaExpert, or network verification without performing it.

## Definition of done

A change is complete only when its implementation, tests, failure behavior,
resource bounds, documentation, and roadmap acceptance criteria agree. Review
the general definition of done in `ROADMAP.md` in addition to the version-specific
checklist before handing off or releasing.

## Retained v0.7.0 constraints

The owner authorized this transition on 2026-12-28. Preserve signed OTA,
recovery, v0.6.1 authorization, commissioning, trust rotation, signed
configuration and audit behavior. Retain the exceptions recorded in
`docs/releases/v0.6.1-verification.md` and earlier unverified checks.

- Preserve the shared RP2350/TPS3851 health decision, board diagnostics
  and production exclusion of fault injection. Retain the open checks in
  `docs/releases/v0.6.2-t7-verification.md` and
  `docs/releases/v0.6.2-t7.1-verification.md`. The merge alone establishes
  neither a v0.6.2 tag nor completion of those checks.
- Keep RTU acquisition in the driver layer over `uart_bus_t`. Board code
  owns UART setup and ISOW1432 direction control. Never initialize the
  industrial bus on the reference profile.
- Bound grouped reads and per-slave deadlines. Isolate offline slaves,
  preserve sample freshness and expose quality through ordinary channels.
  Keep OPC UA, history and alarm processing protocol-independent.
- Require deterministic host/mock coverage of framing, scheduling,
  mappings, failure and recovery. Section 5.2 governs electrical qualification.

## Retained v0.7.1 constraints

- Preserve the results and exceptions in
  `docs/releases/v0.7.0-verification.md` and
  `docs/releases/v0.7.0-fixes-verification.md`. The tag and successful
  signing run leave live clients, runtime measurements, physical power
  cuts, protection settings and section 5.2 qualification open.
- Preserve read-only Modbus TCP acquisition in the driver layer over
  existing lwIP/W5500 networking. Keep socket ownership explicit. Bound
  connections, partial I/O, deadlines, transaction matching, retry/backoff
  and work per pass. Reserve capacity for OPC UA and other network users.
- Reuse RTU register conversion and normal channel semantics. Preserve
  drivers 11 and 12, schema 1, 2 and 3 profiles, history source isolation and signed
  apply/rollback. Keep TCP independently removable from firmware.
- Verify offline-peer isolation, link loss and server restart without
  reboot, stale quality, diagnostics and health, mixed RTU/TCP operation
  and benchmark load. Keep Modbus writes and server mode out.

## v0.7.2 transition

The owner authorized preparation on 2027-01-01. Start with T0 in
`docs/releases/v0.7.2.md`. Preserve the evidence and exceptions in
`docs/releases/v0.7.1-verification.md` and `docs/releases/v0.7.1-review.md`.

- Use statically compiled read-only numeric operations. Never execute
  uploaded expressions, scripts, bytecode or driver code.
- Bound dependencies, evaluation order, window storage and work per pass.
  Reject missing sources and cycles before activation. Account for both
  working and candidate state during rollback. Preserve mixed polling.
- Use coherent snapshots and propagate the worst input quality. Define
  source time and fresh-sample identity explicitly. Prevent duplicate
  window updates, stale results and publication across profile generations.
- Keep ordinary NodeIds, history, alarms and access control. Preserve signed
  import, reboot recovery and history isolation across dependency changes.
  Verify disabled builds, allocation failures and runtime resource limits.
