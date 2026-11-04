#!/usr/bin/env python3
"""Bounded, host-side OPC UA Read-Service RTT benchmark.

The tool does not configure a device or create benchmark nodes.  It opens one
session per requested client, resolves a pre-existing scalar Variable, and
issues OPC UA Read service calls through asyncua.  Results describe host-side
round-trip time and are never firmware measurements until ``--hardware-run``
is supplied by the operator who performed the board run.
"""
from __future__ import annotations

import argparse
import asyncio
import csv
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from importlib.metadata import PackageNotFoundError, version
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import stage_config as opcua_common
from load_test_opcua import (CHANNEL_NAMESPACE_URI, DIAGNOSTIC_NODE_IDS,
                             channel_value_node_id, read_arrival_phase_offset,
                             read_arrival_slot_count)
from verify_v052_opcua_resources import RESOURCE_NODE_IDS

SCHEMA_VERSION = 1
MAX_CLIENTS = 4
MAX_IN_FLIGHT = 16
MAX_RAW_SAMPLES = 250_000
MAX_ERRORS = 512
MAX_DURATION_SECONDS = 3600.0
MAX_WARMUP_SECONDS = 600.0
MAX_RATE_HZ = 10_000.0
MAX_TIMEOUT_SECONDS = 120.0
PERCENTILE_METHOD = "nearest-rank (ceil(p*n)-1, zero based)"
RESULT_STATES = {"measured", "failed", "unavailable", "unsupported", "exhausted", "not-run"}


def now_utc() -> str:
    return datetime.now(timezone.utc).isoformat()


def safe_error(exc: BaseException | str) -> str:
    """Do not place endpoint secrets or server-controlled text in artifacts."""
    if isinstance(exc, str):
        return exc[:120]
    status = getattr(exc, "code", None)
    name = getattr(status, "name", None)
    return f"{type(exc).__name__}:{name}" if name else type(exc).__name__


def percentile(samples: list[float], fraction: float) -> float | None:
    if not samples:
        return None
    ordered = sorted(samples)
    return ordered[max(0, min(len(ordered) - 1, math.ceil(fraction * len(ordered)) - 1))]


def latency_summary(samples: list[float]) -> dict[str, float | int | None]:
    if not samples:
        return {"count": 0, "mean": None, "p50": None, "p95": None, "p99": None,
                "max": None, "stddev": None}
    return {"count": len(samples), "mean": statistics.fmean(samples),
            "p50": statistics.median(samples), "p95": percentile(samples, .95),
            "p99": percentile(samples, .99), "max": max(samples),
            "stddev": statistics.pstdev(samples) if len(samples) > 1 else 0.0}


def git_metadata() -> dict[str, Any]:
    try:
        sha = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True,
                                      stderr=subprocess.DEVNULL, timeout=2).strip()
        dirty = bool(subprocess.check_output(["git", "status", "--porcelain"], text=True,
                                             stderr=subprocess.DEVNULL, timeout=2).strip())
        return {"commit": sha, "dirty": dirty}
    except (OSError, subprocess.SubprocessError):
        return {"commit": "unavailable", "dirty": None}


def asyncua_version() -> str:
    try:
        return version("asyncua")
    except PackageNotFoundError:
        return "unavailable"


@dataclass
class Counters:
    scheduled: int = 0
    attempted: int = 0
    completed: int = 0
    failed: int = 0
    timed_out: int = 0
    missed_deadlines: int = 0
    outstanding_at_window_end: int = 0
    maximum_in_flight: int = 0
    late_responses: int = 0


@dataclass
class InFlight:
    active: int = 0
    peak: int = 0


@dataclass
class Run:
    client_index: int
    counters: Counters = field(default_factory=Counters)
    records: list[dict[str, Any]] = field(default_factory=list)
    errors: list[dict[str, Any]] = field(default_factory=list)
    sample_overflow: bool = False
    error_overflow: bool = False
    transport_fenced: bool = False
    shared_in_flight: InFlight | None = None

    def error(self, phase: str, exc: BaseException | str) -> None:
        if len(self.errors) < MAX_ERRORS:
            self.errors.append({"client": self.client_index, "phase": phase, "error": safe_error(exc)})
        else:
            self.error_overflow = True

    def record(self, request_s: float, response_s: float, outcome: str,
               error: str | None = None) -> None:
        if len(self.records) >= MAX_RAW_SAMPLES:
            self.sample_overflow = True
            return
        self.records.append({"client": self.client_index, "requestMonotonicSeconds": request_s,
                             "responseMonotonicSeconds": response_s,
                             "rttMs": (response_s - request_s) * 1000.0,
                             "outcome": outcome, "error": error or ""})


def add_counters(target: Counters, source: Counters) -> None:
    for name in Counters.__dataclass_fields__:
        setattr(target, name, getattr(target, name) + getattr(source, name))


def counter_report(counters: Counters) -> dict[str, int]:
    """Freeze external report spelling independently of Python implementation."""
    return {"scheduled": counters.scheduled, "attempted": counters.attempted,
            "completed": counters.completed, "failed": counters.failed,
            "timedOut": counters.timed_out, "missedDeadlines": counters.missed_deadlines,
            "outstandingAtWindowEnd": counters.outstanding_at_window_end,
            "maximumInFlight": counters.maximum_in_flight,
            "lateResponses": counters.late_responses}


def open_loop_slot_count(start: float, end: float, phase_s: float, rate_hz: float) -> int:
    """Count closed-open arrivals with an endpoint correction for large clocks."""
    count = read_arrival_slot_count(start, end, phase_s, rate_hz)
    period = 1.0 / rate_hz
    # The inherited helper is intentionally conservative but its quotient can
    # gain one ULP after subtracting large perf-counter values.  Correct only
    # against the actual declared arrival timestamps.
    while count and start + phase_s + (count - 1) * period >= end:
        count -= 1
    while start + phase_s + count * period < end:
        count += 1
    return count


async def bounded(operation: Any, timeout_s: float) -> tuple[str, Any | None]:
    """Await one RPC only until its declared deadline; consume late task result."""
    task = asyncio.ensure_future(operation)
    deadline = time.perf_counter() + timeout_s
    try:
        done, _ = await asyncio.wait((task,), timeout=timeout_s)
    except asyncio.CancelledError:
        task.cancel()
        task.add_done_callback(lambda done_task: done_task.exception()
                               if not done_task.cancelled() else None)
        raise
    if not done:
        task.cancel()
        task.add_done_callback(lambda done_task: done_task.exception()
                               if not done_task.cancelled() else None)
        return "timeout", None
    try:
        result = task.result()
    except asyncio.CancelledError:
        raise
    except Exception:
        raise
    # A task can complete while the event loop is stalled past the deadline.
    # It is visible in the CSV but never a successful latency sample.
    return ("completed" if time.perf_counter() <= deadline else "late"), result


async def read_value(client: Any, node_id: str, timeout_s: float, window_end: float,
                     run: Run) -> bool:
    """Perform a real OPC UA Read service via asyncua's read_data_value."""
    request = time.perf_counter()
    if request >= window_end:
        # A task created just before the boundary can otherwise begin after it.
        run.counters.missed_deadlines += 1
        return True
    run.counters.attempted += 1
    if run.shared_in_flight is not None:
        run.shared_in_flight.active += 1
        run.shared_in_flight.peak = max(run.shared_in_flight.peak, run.shared_in_flight.active)
    try:
        state, data_value = await bounded(
            client.get_node(node_id).read_data_value(raise_on_bad_status=False), timeout_s)
        response = time.perf_counter()
        if state == "timeout":
            run.counters.timed_out += 1
            run.error("read-timeout", "operation exceeded timeout")
            run.record(request, response, "timeout", "operation exceeded timeout")
            run.transport_fenced = True
            return False
        if state == "late":
            run.counters.timed_out += 1
            run.error("read-late", "operation completed after timeout")
            run.record(request, response, "late", "operation completed after timeout")
            run.transport_fenced = True
            return False
        status = getattr(data_value, "StatusCode", None)
        good = bool(status is None or getattr(status, "is_good", lambda: False)())
        if not good:
            run.counters.failed += 1
            run.error("read-status", getattr(status, "name", str(status)))
            run.record(request, response, "bad-status", getattr(status, "name", str(status)))
            return True
        if response >= window_end:
            run.counters.late_responses += 1
            run.record(request, response, "after-window", "response after measurement window")
            return True
        run.counters.completed += 1
        run.record(request, response, "completed")
        return True
    except asyncio.CancelledError:
        raise
    except Exception as exc:
        run.counters.failed += 1
        run.error("read-exception", exc)
        run.record(request, time.perf_counter(), "exception", safe_error(exc))
        if isinstance(exc, (ConnectionError, OSError)):
            run.transport_fenced = True
            return False
        return True
    finally:
        if run.shared_in_flight is not None:
            run.shared_in_flight.active -= 1


async def run_closed_loop(client: Any, node_id: str, start: float, end: float,
                          timeout_s: float, run: Run) -> None:
    while time.perf_counter() < end and not run.transport_fenced and not run.sample_overflow:
        run.counters.scheduled += 1
        run.counters.maximum_in_flight = 1
        await read_value(client, node_id, timeout_s, end, run)
    run.counters.outstanding_at_window_end = sum(
        item["requestMonotonicSeconds"] < end <= item["responseMonotonicSeconds"]
        for item in run.records)


async def run_open_loop(client: Any, node_id: str, start: float, end: float,
                        rate_hz: float, phase_s: float, timeout_s: float,
                        max_in_flight: int, run: Run) -> None:
    period = 1.0 / rate_hz
    slot_count = open_loop_slot_count(start, end, phase_s, rate_hz)
    slot_index = 0
    pending: set[asyncio.Task[bool]] = set()

    def harvest() -> None:
        done = {task for task in pending if task.done()}
        pending.difference_update(done)
        for task in done:
            try:
                task.result()
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                run.counters.failed += 1
                run.error("read-task", exc)

    while slot_index < slot_count:
        arrival = start + phase_s + slot_index * period
        now = time.perf_counter()
        if now >= end:
            remaining = slot_count - slot_index
            run.counters.scheduled += remaining
            run.counters.missed_deadlines += remaining
            break
        if now < arrival:
            await asyncio.sleep(arrival - now)
            continue
        # Expired intervals become explicit misses; they are never caught up.
        stale = max(0, math.floor((now - arrival) / period))
        if stale:
            count = min(stale, slot_count - slot_index)
            run.counters.scheduled += count
            run.counters.missed_deadlines += count
            slot_index += count
            if slot_index >= slot_count:
                break
        harvest()
        run.counters.scheduled += 1
        if run.transport_fenced or run.sample_overflow or len(pending) >= max_in_flight:
            run.counters.missed_deadlines += 1
        else:
            task = asyncio.create_task(read_value(client, node_id, timeout_s, end, run))
            pending.add(task)
            run.counters.maximum_in_flight = max(run.counters.maximum_in_flight, len(pending))
        slot_index += 1
    # Preserve the declared closed-open window even when all arrivals dispatched
    # early; no new work begins during this wait.
    if time.perf_counter() < end:
        await asyncio.sleep(end - time.perf_counter())
    harvest()
    if pending:
        done, still_pending = await asyncio.wait(pending, timeout=timeout_s)
        for task in done:
            try:
                task.result()
            except asyncio.CancelledError: raise
            except Exception as exc:
                run.counters.failed += 1
                run.error("read-drain", exc)
        for task in still_pending:
            task.cancel()
            run.counters.timed_out += 1
            run.error("read-drain", "operation did not drain before timeout")
    run.counters.outstanding_at_window_end = sum(
        item["requestMonotonicSeconds"] < end <= item["responseMonotonicSeconds"]
        for item in run.records)


async def diagnostics(client: Any, timeout_s: float) -> tuple[dict[str, Any], bool]:
    result: dict[str, Any] = {}
    fenced = False
    for label, node_id in DIAGNOSTIC_NODE_IDS.items():
        if fenced:
            result[label] = "unavailable: transport fenced"
            continue
        try:
            outcome, value = await bounded(client.get_node(node_id).read_value(), timeout_s)
            result[label] = value if outcome == "completed" else f"unavailable: {outcome}"
            fenced |= outcome in {"timeout", "late"}
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            result[label] = f"unavailable: {type(exc).__name__}"
    resources: dict[str, Any] = {}
    for node_id in RESOURCE_NODE_IDS:
        if fenced:
            resources[node_id] = "unavailable: transport fenced"
            continue
        try:
            outcome, data_value = await bounded(
                client.get_node(node_id).read_data_value(raise_on_bad_status=False), timeout_s)
            status = getattr(data_value, "StatusCode", None)
            good = status is None or getattr(status, "is_good", lambda: False)()
            resources[node_id] = (getattr(getattr(data_value, "Value", None), "Value", None)
                                  if outcome == "completed" and good else f"unavailable: {outcome}")
            fenced |= outcome in {"timeout", "late"}
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            resources[node_id] = f"unavailable: {type(exc).__name__}"
    result["opcuaResources"] = resources
    return result, fenced


async def observed_firmware_revision(client: Any, timeout_s: float) -> str:
    try:
        outcome, value = await bounded(client.get_node("ns=0;i=2264").read_value(), timeout_s)
        if outcome != "completed": raise TimeoutError(f"BuildInfo read was {outcome}")
        return value if isinstance(value, str) else "unavailable"
    except asyncio.CancelledError:
        raise
    except TimeoutError:
        raise
    except Exception:
        return "unavailable"


def type_name(data_value: Any) -> str:
    variant = getattr(data_value, "Value", None)
    variant_type = getattr(variant, "VariantType", None)
    return getattr(variant_type, "name", str(variant_type))


async def prepare_client(args: argparse.Namespace) -> Any:
    # asyncua's watchdog performs ServerStatus Reads. Keep its first wake-up
    # beyond every bounded phase so it cannot add unmeasured traffic to RTT.
    quiet_interval = args.warmup + args.duration + args.timeout * (
        2 * (len(DIAGNOSTIC_NODE_IDS) + len(RESOURCE_NODE_IDS)) + 8)
    client = opcua_common.Client(url=args.server_url, timeout=args.timeout,
                                 watchdog_intervall=quiet_interval)
    if args.security == "Basic256Sha256":
        if not args.username:
            raise ValueError("secure endpoint requires --username")
        await opcua_common.configure_client_security(client, args)
        client.set_user(args.username)
        client.set_password(args.password or "")
    elif args.security != "None":
        raise ValueError("unsupported security selection")
    try:
        outcome, _ = await bounded(client.connect(), args.timeout)
        if outcome != "completed": raise TimeoutError(f"Connect was {outcome}")
        return client
    except BaseException:
        try: await bounded(client.disconnect(), args.timeout)
        except Exception: pass
        raise


async def resolve_node(client: Any, args: argparse.Namespace) -> tuple[str, str]:
    if args.node_id:
        node_id = args.node_id
    else:
        outcome, namespace = await bounded(client.get_namespace_index(CHANNEL_NAMESPACE_URI), args.timeout)
        if outcome != "completed": raise TimeoutError("namespace resolution timed out")
        node_id = channel_value_node_id(args.synthetic_channel, namespace)
    outcome, data_value = await bounded(
        client.get_node(node_id).read_data_value(raise_on_bad_status=False), args.timeout)
    if outcome != "completed": raise TimeoutError(f"node resolution was {outcome}")
    status = getattr(data_value, "StatusCode", None)
    if status is not None and not getattr(status, "is_good", lambda: False)():
        raise ValueError(f"node is unreadable: {getattr(status, 'name', status)}")
    value = getattr(getattr(data_value, "Value", None), "Value", None)
    if isinstance(value, (list, tuple, dict)) or value is None:
        raise ValueError("benchmark node must have a scalar non-null value")
    return node_id, type_name(data_value)


def report_base(args: argparse.Namespace) -> dict[str, Any]:
    return {"schemaVersion": SCHEMA_VERSION, "benchmark": "opcua-read-rtt", "state": "not-run",
            "createdUtc": now_utc(), "endpoint": args.server_url, "platform": args.platform,
            "hardwareState": "measured" if args.hardware_run else "not-run",
            "security": args.security, "clients": args.clients, "loadMode": args.mode,
            "configurationLabel": args.configuration_label, "profile": args.profile,
            "targetReadRateHz": args.rate_hz if args.mode == "open-loop" else None,
            "durationSeconds": args.duration, "warmupSeconds": args.warmup,
            "repetition": args.repetition, "maxInFlightPerClient": args.max_in_flight,
            "percentileMethod": PERCENTILE_METHOD + "; p50 is arithmetic median",
            "windowPolicy": "Only Good responses observed before window end enter RTT and throughput; later Good responses are lateResponses, not errors.",
            "drainPolicy": "No dispatch after window end; drain for at most one operation timeout. Operation-timeout responses are timedOut, including observed late completions.",
            "client": {"asyncua": asyncua_version(), "python": platform.python_version(),
                       "hostPlatform": platform.platform(),
                       "monotonicClockResolutionSeconds": time.get_clock_info("perf_counter").resolution,
                       **git_metadata()},
            "firmware": {"revision": args.firmware_revision, "profile": args.firmware_profile,
                         "buildType": args.build_type, "compiler": args.compiler,
                         "sourceCommit": args.firmware_sha, "observedRevision": "unavailable"},
            "board": {"revision": args.board_revision, "network": args.network_description},
            "diagnostics": {"before": "unavailable", "after": "unavailable"},
            "nodeId": None, "valueType": None, "errors": []}


def write_report(output_dir: Path, report: dict[str, Any], samples: list[dict[str, Any]]) -> None:
    output_dir.mkdir(parents=True, exist_ok=True)
    with (output_dir / "summary.json").open("x", encoding="utf-8") as stream:
        stream.write(json.dumps(report, indent=2, allow_nan=False) + "\n")
    with (output_dir / "operations.csv").open("x", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=["client", "requestMonotonicSeconds", "responseMonotonicSeconds", "rttMs", "outcome", "error"])
        writer.writeheader(); writer.writerows(samples)
    with (output_dir / "errors.csv").open("x", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=["client", "phase", "error"])
        writer.writeheader(); writer.writerows(report.get("errors", []))


async def execute(args: argparse.Namespace) -> int:
    report = report_base(args); output = Path(args.output_dir)
    if output.exists() and any(output.iterdir()):
        print("ERROR: output directory must be empty; prior evidence preserved", file=sys.stderr)
        return 1
    clients: list[Any] = []; runs: list[Run] = []
    try:
        for _ in range(args.clients):
            clients.append(await prepare_client(args))
        node_id, value_type = await resolve_node(clients[0], args)
        report["nodeId"], report["valueType"] = node_id, value_type
        report["firmware"]["observedRevision"] = await observed_firmware_revision(clients[0], args.timeout)
        # Ensure every session can resolve the exact same public node before warming up.
        for client in clients[1:]:
            resolved, other_type = await resolve_node(client, argparse.Namespace(**{**vars(args), "node_id": node_id}))
            if resolved != node_id or other_type != value_type: raise RuntimeError("node identity/type differs by session")
        before, diagnostic_fenced = await diagnostics(clients[0], args.timeout)
        report["diagnostics"]["before"] = before
        if diagnostic_fenced: raise TimeoutError("pre-measurement diagnostics fenced the client")
        warmup_end = time.perf_counter() + args.warmup
        while time.perf_counter() < warmup_end:
            for client in clients:
                outcome, data_value = await bounded(
                    client.get_node(node_id).read_data_value(raise_on_bad_status=False), args.timeout)
                good = bool(outcome == "completed" and
                            getattr(getattr(data_value, "StatusCode", None), "is_good", lambda: True)())
                if not good: raise TimeoutError(f"warmup Read was {outcome}")
        start = time.perf_counter(); end = start + args.duration
        shared_in_flight = InFlight()
        runs = [Run(index, shared_in_flight=shared_in_flight) for index in range(args.clients)]
        if args.mode == "closed-loop":
            await asyncio.gather(*(run_closed_loop(client, node_id, start, end, args.timeout, run)
                                   for client, run in zip(clients, runs)))
        else:
            await asyncio.gather(*(run_open_loop(client, node_id, start, end, args.rate_hz,
                read_arrival_phase_offset(index, args.clients, args.rate_hz), args.timeout,
                args.max_in_flight, run) for index, (client, run) in enumerate(zip(clients, runs))))
        report["measurementWindowMonotonicSeconds"] = {"start": start, "end": end}
        if any(run.transport_fenced for run in runs):
            report["diagnostics"]["after"] = "unavailable: a client was fenced"
        else:
            after, _diagnostic_fenced = await diagnostics(clients[0], args.timeout)
            report["diagnostics"]["after"] = after
        total = Counters()
        for run in runs: add_counters(total, run.counters)
        records = [item for run in runs for item in run.records]
        samples = [item for item in records if item["outcome"] == "completed"]
        report.update(counter_report(total)); report["rttMs"] = latency_summary([sample["rttMs"] for sample in samples])
        report["maximumInFlight"] = shared_in_flight.peak
        report["perClientCounters"] = [counter_report(run.counters) for run in runs]
        report["achievedReadRateHz"] = total.completed / args.duration
        report["errorRate"] = ((total.failed + total.timed_out) / total.attempted
                               if total.attempted else None)
        report["completionRatio"] = total.completed / total.scheduled if total.scheduled else None
        report["errors"] = [error for run in runs for error in run.errors]
        report["operationsCsv"] = "operations.csv"; report["errorsCsv"] = "errors.csv"
        if any(run.sample_overflow or run.error_overflow for run in runs):
            report["state"] = "exhausted"; report["failureReason"] = "raw record or error capacity exceeded"
        else:
            report["state"] = "measured"
    except asyncio.CancelledError:
        raise
    except Exception as exc:
        report["state"] = "failed"; report["errors"].append({"phase": "setup-or-run", "error": safe_error(exc)})
        records = [item for run in runs for item in run.records]
    finally:
        for client in reversed(clients):
            try:
                outcome, _ = await bounded(client.disconnect(), args.timeout)
                if outcome != "completed": report["errors"].append({"phase": "disconnect", "error": outcome})
            except asyncio.CancelledError: raise
            except Exception as exc: report["errors"].append({"phase": "disconnect", "error": safe_error(exc)})
        write_report(output, report, records if 'records' in locals() else [])
    return 0 if report["state"] == "measured" else 1


def positive_float(text: str) -> float:
    value = float(text)
    if not math.isfinite(value) or value <= 0: raise argparse.ArgumentTypeError("must be finite and positive")
    return value


def nonnegative_float(text: str) -> float:
    value = float(text)
    if not math.isfinite(value) or value < 0:
        raise argparse.ArgumentTypeError("must be finite and non-negative")
    return value


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server_url"); parser.add_argument("--node-id")
    parser.add_argument("--synthetic-channel", default="benchmark.synthetic.1")
    parser.add_argument("--mode", choices=("closed-loop", "open-loop"), default="closed-loop")
    parser.add_argument("--rate-hz", type=positive_float, default=200.0)
    parser.add_argument("--clients", type=int, default=1); parser.add_argument("--max-in-flight", type=int, default=MAX_IN_FLIGHT)
    parser.add_argument("--warmup", type=nonnegative_float, default=10.0); parser.add_argument("--duration", type=positive_float, default=60.0)
    parser.add_argument("--timeout", type=positive_float, default=15.0); parser.add_argument("--repetition", type=int, default=1)
    parser.add_argument("--security", choices=("None", "Basic256Sha256"), required=True)
    parser.add_argument("--username", default=os.getenv("OPCUA_USERNAME")); parser.add_argument("--password", default=os.getenv("OPCUA_PASSWORD"))
    parser.add_argument("--client-cert"); parser.add_argument("--client-key"); parser.add_argument("--server-cert")
    parser.add_argument("--security-policy", default="Basic256Sha256", choices=("Basic256Sha256",)); parser.add_argument("--security-mode", default="SignAndEncrypt", choices=("SignAndEncrypt",)); parser.add_argument("--no-auto-client-cert", action="store_true")
    parser.add_argument("--output-dir", type=Path, required=True); parser.add_argument("--platform", default="RP2350B")
    parser.add_argument("--configuration-label", default="unspecified")
    parser.add_argument("--profile", default="unspecified")
    parser.add_argument("--firmware-revision", default="unknown"); parser.add_argument("--firmware-profile", default="unknown"); parser.add_argument("--build-type", default="unknown"); parser.add_argument("--compiler", default="unknown"); parser.add_argument("--hardware-run", action="store_true")
    parser.add_argument("--firmware-sha", default="unknown"); parser.add_argument("--board-revision", default="unknown")
    parser.add_argument("--network-description", default="unknown")
    args = parser.parse_args(argv)
    split = urlsplit(args.server_url)
    if split.username or split.password or len(args.server_url) > 512:
        parser.error("endpoint must not contain userinfo and is limited to 512 characters")
    if args.node_id is not None and len(args.node_id.encode("utf-8")) > 512:
        parser.error("--node-id is limited to 512 UTF-8 bytes")
    if len(args.synthetic_channel.encode("utf-8")) > 128:
        parser.error("--synthetic-channel is limited to 128 UTF-8 bytes")
    if not 1 <= args.clients <= MAX_CLIENTS: parser.error(f"--clients must be 1..{MAX_CLIENTS}")
    if not 1 <= args.max_in_flight <= MAX_IN_FLIGHT: parser.error(f"--max-in-flight must be 1..{MAX_IN_FLIGHT}")
    if args.repetition < 1: parser.error("--repetition must be positive")
    if args.duration > MAX_DURATION_SECONDS or args.warmup > MAX_WARMUP_SECONDS: parser.error("duration/warmup exceeds host safety bound")
    if args.timeout > MAX_TIMEOUT_SECONDS or args.rate_hz > MAX_RATE_HZ: parser.error("timeout/rate exceeds host safety bound")
    if args.security == "None" and args.username: parser.error("--security None must not send credentials")
    return args


def main(argv: list[str] | None = None) -> int:
    opcua_common.load_asyncua()
    args = parse_args(argv)
    return asyncio.run(execute(args))


if __name__ == "__main__":
    raise SystemExit(main())
