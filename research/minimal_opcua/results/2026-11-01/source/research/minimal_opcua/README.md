# RP2350B minimal OPC UA Read image

This isolated research target measures the baseline of the existing Waveshare
Core2350B + W5500 transport.  It is not a release artifact and does not modify
or link the production application, services, model, OTA implementation,
configuration, sensor/channel code, historization, alarms/events or physical
sensor drivers.

The address space adds exactly one application object and one value:

| NodeId | BrowseName | Type | value source |
| --- | --- | --- | --- |
| `ns=1;s=Benchmark` | `Benchmark` | Object | — |
| `ns=1;s=Benchmark.Value` | `Value` | `UInt32` | one static internal-SRAM cell |

`Benchmark.Value` is read-only.  Its callback only hands open62541 a borrowed
reference to that static RAM cell (`UA_VARIANT_DATA_NODELETE`); it makes no SPI,
sensor, clock, service or external-memory access.  Normal OPC UA protocol
processing can still allocate from the existing PSRAM-backed open62541/lwIP
arenas.  That is deliberately reported separately and is not a claim that an
entire Read request avoids PSRAM.

Security is intentionally `None` for an isolated test network.  The target
uses the default `UA_ServerConfig_setMinimalCustomBuffer` endpoint only, then
caps sessions and secure channels at four each.  It has no credentials and no
production endpoint configuration.

## Runtime design

- one RP2350B core; core 1 is not started;
- CPU frequency is printed from `clock_get_hz(clk_sys)` at boot; W5500 SPI is
  initialized by the reused board driver at 5 MHz and actual SPI0 rate is
  printed using `spi_get_baudrate` after W5500 setup;
- `Init` (priority 2, 2048 words) initializes exactly PSRAM/lwIP/W5500/DHCP and
  creates the other tasks before deleting itself;
- `Network` (priority 2, 2048 words) drains the existing bounded W5500 MACRAW
  RX path once per 1 ms FreeRTOS tick (`configTICK_RATE_HZ=1000`);
- `OPCUA` (priority 2, 16384 words) runs `UA_Server_run_iterate(..., false)` and
  blocks for one scheduler tick after each nonblocking iteration so lower
  priority lwIP/USB tasks can run. No 100 ms polling delay is used.

All application task stacks are static `.bss` allocations.  USB startup log
contains actual FreeRTOS free/minimum heap values plus PSRAM used/peak values at
boot, after task creation and after the server starts.  They are snapshots, not
a substitute for a post-run peak capture.

The target-local `FreeRTOSConfig.h` overlays the shared board port with a
320 KiB FreeRTOS heap and disables production task-diagnostics trace hooks.
Startup also records task stack high-water marks in bytes and the SRAM address
of Value. UTC is intentionally unavailable without a time service: OPC UA
DateTime fields use the port's unknown value; elapsed-time timers and host RTT
use monotonic clocks.

## Build

From the repository root (out of tree):

```powershell
C:\msys64\mingw64\bin\cmake.EXE -S research/minimal_opcua -B build/minimal-opcua -G Ninja -DCMAKE_BUILD_TYPE:STRING=Debug -DCMAKE_C_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-gcc.exe -DCMAKE_CXX_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-g++.exe -DCMAKE_ASM_COMPILER:FILEPATH=D:\Programms\ST\STM32CubeCLT_1.18.0\GNU-tools-for-STM32\bin\arm-none-eabi-gcc.exe
C:\msys64\mingw64\bin\cmake.EXE --build build/minimal-opcua --target rp2350b_minimal_opcua
```

Expected artifact: `build/minimal-opcua/rp2350b_minimal_opcua.uf2`.

The standalone configure applies the same pinned Pico SDK/lwIP and FreeRTOS
patches as the production build, resolving them from the repository root.
It needs initialized submodules; it does not rely on first building the
production target. FULL Namespace 0 and the vendored protocol features remain
compiled into the shared open62541 source; no industrial model, application
history/event workload, MQTT connection or sensor/channel service is created.

## Verify and measure

Use an isolated Ethernet link. The existing bounded target-MAC DHCP helper can
assign `169.254.34.100` from host `169.254.34.198` on this test PC. USB baud is
115200. The 2-second maximum console attachment wait is boot-only and outside
warmup/measurement. SPI rate is reported unavailable before SPI initialization.

After loading the UF2 with picotool readback verification:

```powershell
py -3.12 research/minimal_opcua/verify_live.py opc.tcp://169.254.34.100:4840 --output build/minimal-opcua/live-contract.json
py -3.12 static/tools/run_minimal_opcua_matrix.py opc.tcp://169.254.34.100:4840 --output-dir build/minimal-opcua/full-matrix --firmware-sha ACTUAL_CHECKOUT_COMMIT --firmware-bin build/minimal-opcua/rp2350b_minimal_opcua.bin --firmware-bin-sha ACTUAL_BIN_SHA256 --firmware-revision 0.6.0 --build-type Debug --compiler arm-none-eabi-gcc-13.3.1 --board-revision waveshare_core2350b_16mb_psram8mb --network-description direct100Mbps-W5500-SPI
```

The matrix runner hashes the BIN and checks its SHA-256 before measurement.
Use the SHA recorded for the actual flashed build, not a guessed source/image
identity. The full run is 95 repetitions: five closed-loop runs plus all six
offered rates × three client counts × five repetitions. Warmup is 10 seconds,
measurement 60 seconds per run. `progress.json` records completion atomically;
every cell retains summary JSON and raw operations/errors CSV. A nonempty
directory is rejected. `--smoke` explicitly labels a reduced two-run campaign;
it cannot be presented as the full protocol.

For a direct-PC link keep `serve_test_dhcp.py` running throughout the full
campaign. Its default lifetime is 9000 seconds and it renews the target's
3600-second lease. Do not stop it after the initial ACK: the test exceeds
that lease. Put `--event-log`, `--stop-file` and optionally `--pidfile` in a
fresh campaign directory. The fixture filters the board MAC and uses the
existing host address/interface without persistent adapter changes.
`capture_console.py` captures the complete campaign, bounded to 8 MiB raw
serial data, with additional host UTC event timestamps. Stop sentinels end
the fixtures cleanly after measurement. On Windows, `keep_host_awake.py`
inhibits automatic sleep for its bounded process lifetime; it does not change
the power plan and releases the request on exit.

The client's first asyncua watchdog wake-up is beyond the bounded run budget:
its periodic ServerStatus Reads must not add traffic to the RTT window. A
broken transport fences that client rather than flooding the error log.
Missed slots are separate from failed attempts. The initial interrupted
campaign used the earlier client/fixture and must not be merged with the repeat.

The live verifier checks that only Benchmark/Value was added under Objects,
the scalar is UInt32, writes and scalar index ranges are rejected, the old
UptimeSec node is absent, four clients can Read, and a fifth is refused.
This open62541 version may use BadOutOfMemory specifically for the configured
secure-channel capacity refusal; that status is retained rather than hidden.

Diagnostic-node reads made by the reusable client before/after the RTT window
are unavailable on this image; missing diagnostics are not measured zeros.
Do not compare this dataset with the earlier secure UptimeSec experiment as
if security were the only changed factor. See `COMPARISON.md` for external
reference and cross-platform limitations.

This target is flashed only after an explicit board-backup and hardware-test
step.  Its data plane must not be treated as comparable to another device
without noting differences in open62541 build, Ethernet controller/SPI path,
network topology and client.
