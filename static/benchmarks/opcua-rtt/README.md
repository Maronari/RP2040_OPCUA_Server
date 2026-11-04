# OPC UA Read RTT research

This is a separate host-side research experiment, authorized outside the
v0.6.0 release work. It does not replace the v0.5.2 benchmark or its baseline.
An actual 27-run diagnostic-node experiment is recorded in
`REPORT-2026-10-31.md`, with raw CSV/JSON and PNG/SVG in
`evidence/2026-10-31-diagnostic-uint32/`. It used the current firmware's UInt32
UptimeSec node and secure channel, 10 seconds × 3 repetitions. Synthetic
Minimal/Industrial measurements and the original 60 seconds × 5 protocol
remain **not-run**. Local server and mock tests establish client behavior,
not RP2350B performance.

The measured path is client → TCP/W5500/lwIP → open62541 Read → channel
adapter → service-owned runtime snapshot. Reads do not trigger an ADC sample.
The existing synthetic profile publishes a scalar **Double**. The client
resolves the channel namespace URI live and records the actual NodeId and type.
An explicit `--node-id` selects another existing scalar Variable.

## Host implementation

The client uses Python/asyncua to reuse the existing benchmark infrastructure.
The bundled open62541 1.5.7 amalgamation unconditionally selects LWIP/FreeRTOS
in `port/open62541/include/open62541.h` and includes `hardware/watchdog.h`
in `port/open62541/open62541.c`. A native syntax-only compiler probe fails
on that header. A standalone CMake project could use a separately built
upstream Windows/POSIX open62541 package, but that introduces another library
build/dependency. For this fast experiment the installed asyncua is used;
no Pico SDK target or firmware dependency is linked into the host client.

Install on Windows (`py -3.12`) or Linux (`python3`):

```powershell
py -3.12 -m pip install asyncua matplotlib
py -3.12 static/tools/opcua_read_rtt_bench.py --help
```

Record Python/asyncua versions and host OS/network setup for every comparison.
Client RTT includes Python scheduling, encoding and decoding; it is not
wire-only latency or device execution time. A C-client study must be treated
as a separate client configuration.

## Prepare the board

Use the existing **synthetic test firmware**, FULL Namespace 0, base driver
pack, RP2350B + W5500. Do not use the physical-input `dev_benchmark` preset.
Configure the following existing CMake axes in a separate build directory
using the repository's normal reference-board compiler/SDK settings:

| Axis | Minimal | Industrial comparison |
| --- | --- | --- |
| `FIRMWARE_BENCHMARK_PROFILE` | `synthetic` | `synthetic` |
| `FIRMWARE_BENCHMARK_CHANNELS` | `1` | `16` |
| `FIRMWARE_BENCHMARK_CLIENTS` | `1` | `1`, `2`, or `4` |
| `FIRMWARE_BENCHMARK_RATE_HZ` | `10` | `10` |
| `FIRMWARE_BENCHMARK_SECURITY` | `test-none` | `basic256sha256-signandencrypt` |
| `FIRMWARE_BENCHMARK_HISTORY` | `OFF` | `ON` |
| `FIRMWARE_BENCHMARK_EVENTS` | `OFF` | `ON` |

The firmware sampling rate (1 or 10 Hz) is independent of the host Read rate
(10–1000 Read/s). Record the exact flashed image SHA, firmware revision,
profile metadata, compiler/build type, board revision, network connection,
host model and other active clients in the experiment notes. The benchmark
accepts `--firmware-sha`, `--board-revision`, `--network-description`,
`--build-type` and `--compiler` to retain those descriptions in JSON;
unsupplied values remain explicitly unknown. Client checkout provenance is
separate from the supplied flashed-firmware commit.
The benchmark
does not flash or reconfigure the board. Close UaExpert/other clients during
load: the server capacity is four sessions/secure channels.

Before reporting a run as Minimal/Industrial, verify the flashed profile and
live configuration using the existing tools and procedures in
`docs/releases/v0.5.2-t5-client.md`. The old profile validator deliberately
checks firmware version 0.5.2; do not bypass it and claim it validated a 0.6.0
image. Labels supplied to this research client describe the operator's setup;
they are not automatic proof of the device configuration.

Events/History enabled means those features are enabled in the server profile.
This client creates no subscriptions or additional HistoryRead/Method workload.
Use a separate controlled experiment for active subscription/event traffic.

## Run experiments

From the repository root, PowerShell (replace endpoint and metadata with the
actual board values):

```powershell
$endpoint = 'opc.tcp://192.168.1.100:4840'
$fwRevision = 'ACTUAL_FLASHED_REVISION'
$fwProfile = 'ACTUAL_FLASHED_PROFILE_ID'
foreach ($rep in 1..5) {
  foreach ($rate in 10,50,100,200,500,1000) {
    py -3.12 static/tools/opcua_read_rtt_bench.py $endpoint --security None --mode open-loop --rate-hz $rate --clients 1 --max-in-flight 16 --warmup 10 --duration 60 --repetition $rep --configuration-label Minimal --firmware-revision $fwRevision --firmware-profile $fwProfile --hardware-run --output-dir "build/opcua-rtt/minimal/r$rep-hz$rate"
    if ($LASTEXITCODE -ne 0) { throw 'Benchmark failed; inspect its report' }
  }
  py -3.12 static/tools/opcua_read_rtt_bench.py $endpoint --security None --mode closed-loop --clients 1 --warmup 10 --duration 60 --repetition $rep --configuration-label Minimal --firmware-revision $fwRevision --firmware-profile $fwProfile --hardware-run --output-dir "build/opcua-rtt/minimal/closed-r$rep"
  if ($LASTEXITCODE -ne 0) { throw 'Benchmark failed; inspect its report' }
}
```

Linux equivalent:

```bash
endpoint=opc.tcp://192.168.1.100:4840
for rep in 1 2 3 4 5; do
  for rate in 10 50 100 200 500 1000; do
    python3 static/tools/opcua_read_rtt_bench.py "$endpoint" --security None \
      --mode open-loop --rate-hz "$rate" --clients 1 --max-in-flight 16 \
      --warmup 10 --duration 60 --repetition "$rep" --configuration-label Minimal \
      --firmware-revision ACTUAL_FLASHED_REVISION --firmware-profile ACTUAL_FLASHED_PROFILE_ID \
      --hardware-run --output-dir "build/opcua-rtt/minimal/r$rep-hz$rate" || exit 1
  done
  python3 static/tools/opcua_read_rtt_bench.py "$endpoint" --security None \
    --mode closed-loop --clients 1 --warmup 10 --duration 60 --repetition "$rep" \
    --configuration-label Minimal --hardware-run \
    --output-dir "build/opcua-rtt/minimal/closed-r$rep" || exit 1
done
```

For the concurrent experiment repeat the open-loop command with `--rate-hz 200`
and `--clients 1`, `2`, then `4`, using matching flashed test profiles and unique
output directories. These offer aggregate 200, 400 and 800 Read/s respectively.
All clients share one monotonic window and phases `i / (rate × clients)`.

For Industrial use the secure firmware, provision/trust certificates as in the
existing tools, set `OPCUA_USERNAME` / `OPCUA_PASSWORD` in the environment, then:

```powershell
py -3.12 static/tools/opcua_read_rtt_bench.py $endpoint --security Basic256Sha256 --client-cert path/to/client.der --client-key path/to/client-key.pem --server-cert path/to/server.der --mode open-loop --rate-hz 200 --clients 4 --max-in-flight 16 --warmup 10 --duration 60 --configuration-label Industrial --firmware-revision $fwRevision --firmware-profile $fwProfile --hardware-run --output-dir build/opcua-rtt/industrial/r1
```

Security is SignAndEncrypt. Never use production credentials with Security
None. None is explicitly selected for existing test-only firmware.
Do not interpret Minimal vs Industrial as the cost of security alone:
channel count, sessions, history and events differ. For a security-only pair
hold all those axes, Read rate, time windows and host/network fixed and change
only the existing test-security axis.

## Measurement and output

One invocation produces one repetition, with one connection/session per client
before timing. Closed-loop sends the next request after the previous completes;
its offered rate is unspecified and only achieved throughput is reported.
Open-loop uses fixed monotonic arrival slots with at most 16 in-flight Reads
per client. Stale/capacity-blocked slots are misses, not queued catch-up work.
Normal host wakeup jitter within one period is permitted and visible in the
host timing; this is not a real-time packet generator.

Each run writes `summary.json`, `operations.csv` and `errors.csv`. Preserve the
whole directory. The output directory must be new or empty; existing evidence
is never overwritten. Summary counters distinguish scheduled, attempted, successful,
failed, timed-out, missed and outstanding work. Successful raw latency samples
are retained with request/response monotonic timestamps. Read RTT is
`(response - request) × 1000` ms. The measured interval surrounds the asyncua
Read API, including its host overhead.

The report declares drain/window inclusion policy. Use the recorded in-window
successful population for `successful / duration` throughput and RTT statistics;
late responses remain identified separately. Mean is the arithmetic mean,
stddev is population standard deviation; p50 is the median (average of two
middle values for even N), p95/p99 use nearest rank `ceil(p*N)-1`.
Errors/timeouts do not enter successful latency distributions.

`failed` excludes `timedOut`; `lateResponses` counts Good responses after the
window but before the operation timeout. `errorRate` is
`(failed + timedOut) / attempted`, while `completionRatio` is
`completed / scheduled`. `maximumInFlight` is the observed global peak;
`perClientCounters` preserves each client's peak separately.
Missing metrics
are unavailable, never measured zero. Raw storage, in-flight requests, timing
parameters and error retention are bounded; exhaustion fails the run explicitly.

Diagnostics are captured before/after timing, never as additional measurement
traffic. They are diagnostic snapshots, not continuous RAM peak measurements
unless the actual node reports a peak. No new firmware SRAM, PSRAM or stack
allocation is introduced by this host tool.

Render actual JSON summaries (individual repetitions remain separate points):

```powershell
$reports = @(Get-ChildItem build/opcua-rtt -Recurse -Filter summary.json | ForEach-Object FullName)
py -3.12 static/tools/render_opcua_rtt_results.py @reports --output-dir build/opcua-rtt/plots
```

```bash
python3 static/tools/render_opcua_rtt_results.py build/opcua-rtt/minimal/*/summary.json --output-dir build/opcua-rtt/plots
```

Outputs include mean, p50/p95/p99, throughput and error/miss fractions as PNG/SVG.
An additional resource plot is written only when readable numeric heap/PSRAM
snapshots exist; unavailable measurements are omitted.
Failed/not-run summaries do not produce performance points. Host/mock and board
series, security modes and configurations remain separately labelled. No
synthetic performance values are committed as experimental results.

STM32H757/ESP32 comparisons require matched transport, client implementation,
OS, security mode, open62541 version, value type, load mode and measured
quantity. Published numbers with different conditions are context, not a direct
ranking. NetworkTask, W5500 polling, server iteration and callbacks remain
possible bottlenecks until instrumented evidence identifies one.

## Verify the host tools

```powershell
py -3.12 static/tools/test_opcua_read_rtt_bench.py
py -3.12 static/tools/test_render_opcua_rtt_results.py
```

Run the local asyncua integration tests in the client suite as well as mocks.
Implementation validation passed: client suite (14 tests), renderer suite
(3 tests), existing `test_load_test_opcua.py` and `test_benchmark_timing.py`.
Both load modes were also run against a local server with four sessions;
terminal-accounting identities and the 4 × 200 Hz, 0.3-second 240-slot schedule
were checked. Independent review findings were corrected and rechecked.
Secure device authentication and UaExpert were not exercised by these local tests.
They do not establish hardware performance, runtime heap/stack use or UaExpert
interoperability. The research tests are separate from the release host-test
list so the release gate and frozen measurement baseline remain unchanged.

Reference Debug build was configured and built with the exact commands in
AGENTS.md during implementation. The build passed; the linker emitted the
newlib `_stat is not implemented` warning. No first-party C source was changed.
The current generated artifact sizes are ELF 19,482,056 bytes, BIN 3,607,744
bytes and UF2 7,216,128 bytes. The static-size tool reports external Flash load
3,607,740 bytes and SRAM static reservations 528,912 bytes (including reserved
regions, not runtime usage). Generated evidence is
`build/reports/opcua-rtt-reference-static-size.json`. These are current build
sizes, not a measured change or a PSRAM/task-stack measurement. Continuously
sampled run-local SRAM/PSRAM peaks and stack watermarks were not measured.
The later diagnostic-board RTT study and its resource snapshots are recorded
in `REPORT-2026-10-31.md`; UaExpert and industrial hardware qualification remain
unverified. Hardware status is also recorded in `hardware-status.json`.
