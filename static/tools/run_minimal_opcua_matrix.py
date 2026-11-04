#!/usr/bin/env python3
"""Run the declared minimal UInt32 OPC UA Read RTT hardware matrix.

This is an orchestration tool, not a simulator.  It invokes
``opcua_read_rtt_bench.py`` once for every cell and preserves the raw files
created by that client.  A nonempty output directory is rejected, so a failed
matrix cannot accidentally be resumed or presented as a fresh full campaign.
"""
from __future__ import annotations

import argparse
import asyncio
import csv
import json
import hashlib
import math
import os
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, asdict
from datetime import datetime, timezone
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import stage_config as opcua_common

RATES = (10, 50, 100, 200, 500, 1000)
CLIENTS = (1, 2, 4)
REPETITIONS = 5
MAX_IN_FLIGHT = 16
TOOL = Path(__file__).with_name("opcua_read_rtt_bench.py")
PROGRESS_NAME = "progress.json"
MAX_SUMMARY_BYTES = 2 * 1024 * 1024
MAX_INVENTORY_BYTES = 256 * 1024
MAX_INVENTORY_ROWS = 1000
INVENTORY_HEADER = ("mode", "offeredHzPerClient", "clients", "repetition", "state", "directory")
INVENTORY_STATES = frozenset(("measured", "failed", "not-run"))
MAX_REBOOT_OUTPUT_BYTES = 4096
READY_AFTER_REBOOT_SECONDS = 120.0


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


def csv_positive_ints(text: str) -> tuple[int, ...]:
    try:
        values = tuple(int(value) for value in text.split(","))
    except ValueError as exc:
        raise argparse.ArgumentTypeError("must be comma-separated integers") from exc
    if not values or any(value <= 0 for value in values) or len(set(values)) != len(values):
        raise argparse.ArgumentTypeError("values must be unique positive integers")
    return values


def is_hex(value: str, minimum: int, maximum: int) -> bool:
    return minimum <= len(value) <= maximum and all(char in "0123456789abcdefABCDEF" for char in value)


@dataclass(frozen=True)
class Cell:
    mode: str
    rate_hz: int | None
    clients: int
    repetition: int

    @property
    def name(self) -> str:
        rate = "saturation" if self.rate_hz is None else f"hz{self.rate_hz}"
        return f"{self.mode}-{rate}-c{self.clients}-r{self.repetition}"


def build_plan(rates: tuple[int, ...], clients: tuple[int, ...], repetitions: int) -> list[Cell]:
    if repetitions < 1:
        raise ValueError("repetitions must be positive")
    plan = [Cell("closed-loop", None, 1, rep) for rep in range(1, repetitions + 1)]
    plan.extend(Cell("open-loop", rate, count, rep)
                for rate in rates for count in clients for rep in range(1, repetitions + 1))
    return plan


def continuation_plan(rates: tuple[int, ...], clients: tuple[int, ...], repetitions: int) -> list[Cell]:
    """Open-loop continuation order: finish every selected 1-client rate first."""
    return [Cell("open-loop", rate, count, rep)
            for count in clients for rate in rates for rep in range(1, repetitions + 1)]


def _inventory_cell(row: dict[str, str]) -> Cell:
    mode = row["mode"]
    try:
        clients = int(row["clients"])
        repetition = int(row["repetition"])
        rate = None if mode == "closed-loop" else int(row["offeredHzPerClient"])
    except (TypeError, ValueError) as exc:
        raise ValueError("inventory has non-integer cell values") from exc
    if mode not in ("closed-loop", "open-loop"):
        raise ValueError("inventory has unknown mode")
    if clients not in CLIENTS or not 1 <= repetition <= REPETITIONS:
        raise ValueError("inventory has invalid client count or repetition")
    if mode == "closed-loop":
        if row["offeredHzPerClient"] or clients != 1:
            raise ValueError("inventory has invalid closed-loop values")
    elif rate not in RATES:
        raise ValueError("inventory has unrecognized offered rate")
    return Cell(mode, rate, clients, repetition)


def load_inventory(path: Path) -> tuple[dict[Cell, dict[str, str]], str]:
    with path.open("rb") as stream:
        raw = stream.read(MAX_INVENTORY_BYTES + 1)
    if len(raw) > MAX_INVENTORY_BYTES:
        raise ValueError("inventory exceeds 256 KiB bound")
    try:
        text = raw.decode("utf-8-sig")
    except UnicodeDecodeError as exc:
        raise ValueError("inventory is not UTF-8") from exc
    reader = csv.DictReader(text.splitlines())
    if tuple(reader.fieldnames or ()) != INVENTORY_HEADER:
        raise ValueError("inventory header differs from matrix-inventory.csv")
    entries: dict[Cell, dict[str, str]] = {}
    for row_count, row in enumerate(reader, start=1):
        if row_count > MAX_INVENTORY_ROWS:
            raise ValueError("inventory exceeds 1000 row bound")
        if None in row or any(not isinstance(value, str) for value in row.values()):
            raise ValueError("inventory has malformed row")
        cell = _inventory_cell(row)
        if cell in entries:
            raise ValueError("inventory has duplicate cell")
        state = row["state"]
        directory = row["directory"]
        if state not in INVENTORY_STATES:
            raise ValueError("inventory has unrecognized state")
        if state == "not-run":
            if directory:
                raise ValueError("not-run inventory cell must not name a directory")
        elif directory != cell.name:
            raise ValueError("inventory directory does not match cell")
        entries[cell] = row
    return entries, hashlib.sha256(raw).hexdigest()


def atomic_json(path: Path, document: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", delete=False,
                                     dir=path.parent, suffix=".tmp") as stream:
        json.dump(document, stream, indent=2, allow_nan=False)
        stream.write("\n")
        temporary = Path(stream.name)
    os.replace(temporary, path)


def read_summary(path: Path) -> dict[str, Any]:
    with path.open("rb") as stream:
        raw = stream.read(MAX_SUMMARY_BYTES + 1)
    if len(raw) > MAX_SUMMARY_BYTES:
        raise ValueError("per-run summary exceeds bound")
    document = json.loads(raw)
    if not isinstance(document, dict):
        raise ValueError("per-run summary is not an object")
    return document


def validate_summary(document: dict[str, Any], cell: Cell, node_id: str,
                     parameters: argparse.Namespace | None = None) -> None:
    if document.get("benchmark") != "opcua-read-rtt" or document.get("state") != "measured":
        raise ValueError("RTT client did not report measured state")
    if document.get("hardwareState") != "measured":
        raise ValueError("RTT client did not identify this as a hardware run")
    if document.get("nodeId") != node_id or document.get("valueType") != "UInt32":
        raise ValueError("run did not measure the preflight UInt32 node")
    expected_rate = None if cell.mode == "closed-loop" else cell.rate_hz
    if (document.get("loadMode"), document.get("targetReadRateHz"), document.get("clients")) != (
            cell.mode, expected_rate, cell.clients):
        raise ValueError("run mode, target rate, or client count differs from matrix cell")
    if document.get("security") != "None":
        raise ValueError("minimal matrix must use Security None")
    if parameters is not None:
        expected = {"warmupSeconds": parameters.warmup, "durationSeconds": parameters.duration,
                    "repetition": cell.repetition, "maxInFlightPerClient": MAX_IN_FLIGHT}
        if any(document.get(key) != value for key, value in expected.items()):
            raise ValueError("run timing, repetition, or in-flight configuration differs from matrix cell")
    counters = ("scheduled", "attempted", "completed", "failed", "timedOut",
                "missedDeadlines", "outstandingAtWindowEnd", "maximumInFlight", "lateResponses")
    values: dict[str, int] = {}
    for key in counters:
        value = document.get(key)
        if type(value) is not int or value < 0:
            raise ValueError(f"invalid {key} counter")
        values[key] = value
    maximum = 1 if cell.mode == "closed-loop" else MAX_IN_FLIGHT * cell.clients
    if values["maximumInFlight"] > maximum:
        raise ValueError("run exceeded the declared aggregate in-flight bound")
    per_client = document.get("perClientCounters")
    limit = 1 if cell.mode == "closed-loop" else MAX_IN_FLIGHT
    if not isinstance(per_client, list) or len(per_client) != cell.clients:
        raise ValueError("missing per-client resource accounting")
    if any(type(item.get("maximumInFlight")) is not int or
           not 0 <= item["maximumInFlight"] <= limit for item in per_client):
        raise ValueError("run exceeded the per-client in-flight bound")
    if values["attempted"] != (values["completed"] + values["failed"] +
                               values["timedOut"] + values["lateResponses"]):
        raise ValueError("terminal counters do not account for every attempted request")
    if values["scheduled"] != values["attempted"] + values["missedDeadlines"]:
        raise ValueError("scheduled counter does not equal attempted plus missed deadlines")
    rtt = document.get("rttMs")
    if not isinstance(rtt, dict) or rtt.get("count") != values["completed"]:
        raise ValueError("RTT distribution population differs from completed count")
    for key in ("mean", "p50", "p95", "p99", "max", "stddev"):
        value = rtt.get(key)
        if values["completed"] and (not isinstance(value, (int, float)) or not math.isfinite(value)):
            raise ValueError(f"invalid RTT {key}")
        if not values["completed"] and value is not None:
            raise ValueError(f"empty RTT distribution has {key}")
        if isinstance(value, (int, float)) and value < 0:
            raise ValueError(f"negative RTT {key}")
    achieved = document.get("achievedReadRateHz")
    duration = document.get("durationSeconds")
    expected_achieved = values["completed"] / float(duration or 1)
    if (not isinstance(achieved, (int, float)) or not math.isfinite(achieved) or
            not math.isclose(achieved, expected_achieved, rel_tol=1e-9, abs_tol=1e-9)):
        raise ValueError("achieved rate is inconsistent with completed count and duration")


async def preflight(endpoint: str, node_id: str, timeout: float) -> dict[str, str]:
    """Prove identity before the matrix creates any measurement artifacts."""
    opcua_common.load_asyncua()
    client = opcua_common.Client(url=endpoint, timeout=timeout, watchdog_intervall=timeout)
    try:
        await asyncio.wait_for(client.connect(), timeout)
        node = client.get_node(node_id)
        data_value = await asyncio.wait_for(node.read_data_value(raise_on_bad_status=False), timeout)
        status = getattr(data_value, "StatusCode", None)
        if status is not None and not getattr(status, "is_good", lambda: False)():
            raise ValueError("benchmark node is unreadable")
        variant = getattr(data_value, "Value", None)
        value_type = getattr(getattr(variant, "VariantType", None), "name", None)
        value = getattr(variant, "Value", None)
        if value_type != "UInt32" or type(value) is not int or not 0 <= value < 2 ** 32:
            raise ValueError("benchmark node must be a scalar UInt32")
        parent = await asyncio.wait_for(node.get_parent(), timeout)
        browse_name = await asyncio.wait_for(parent.read_browse_name(), timeout)
        if getattr(browse_name, "Name", None) != "Benchmark":
            raise ValueError("benchmark variable is not owned by the Benchmark object")
        return {"nodeId": node_id, "valueType": value_type,
                "benchmarkObjectNodeId": parent.nodeid.to_string(),
                "benchmarkObjectBrowseName": browse_name.Name}
    finally:
        try:
            await asyncio.wait_for(client.disconnect(), timeout)
        except Exception:
            pass


def child_command(args: argparse.Namespace, cell: Cell, run_dir: Path) -> list[str]:
    command = [sys.executable, str(TOOL), args.endpoint, "--node-id", args.node_id,
               "--security", "None", "--mode", cell.mode, "--clients", str(cell.clients),
               "--max-in-flight", str(MAX_IN_FLIGHT), "--warmup", str(args.warmup),
               "--duration", str(args.duration), "--timeout", str(args.timeout),
               "--repetition", str(cell.repetition), "--output-dir", str(run_dir),
               "--platform", args.platform, "--configuration-label", "minimal",
               "--profile", args.firmware_profile, "--firmware-revision", args.firmware_revision,
               "--firmware-sha", args.firmware_sha, "--build-type", args.build_type,
               "--compiler", args.compiler, "--board-revision", args.board_revision,
               "--network-description", args.network_description, "--hardware-run"]
    if cell.rate_hz is not None:
        command.extend(("--rate-hz", str(cell.rate_hz)))
    return command


def child_environment() -> dict[str, str]:
    environment = dict(os.environ)
    environment.pop("OPCUA_USERNAME", None)
    environment.pop("OPCUA_PASSWORD", None)
    return environment


def save_progress(output: Path, progress: dict[str, Any]) -> None:
    completed = sum(item["state"] == "measured" for item in progress["runs"])
    progress["completedRuns"] = completed
    progress["remainingRuns"] = progress["plannedRuns"] - len(progress["runs"])
    progress["updatedUtc"] = utc_now()
    atomic_json(output / PROGRESS_NAME, progress)


def recover_server(args: argparse.Namespace, reason: str) -> dict[str, Any]:
    event: dict[str, Any] = {"startedUtc": utc_now(), "reason": reason,
                             "command": [str(args.reboot_tool), "reboot", "-f"],
                             "endpointReady": False}
    try:
        result = subprocess.run(event["command"], capture_output=True, timeout=30, check=False)
        event.update(returnCode=result.returncode,
                     output=(result.stdout + result.stderr)[:MAX_REBOOT_OUTPUT_BYTES].decode(errors="replace"))
    except (OSError, subprocess.TimeoutExpired) as exc:
        event["rebootError"] = type(exc).__name__
    end = time.monotonic() + READY_AFTER_REBOOT_SECONDS
    while time.monotonic() < end:
        try:
            identity = asyncio.run(asyncio.wait_for(
                preflight(args.endpoint, args.node_id, min(args.timeout, 5)),
                min(12, max(.1, end - time.monotonic()))))
            event.update(endpointReady=True, identity=identity)
            break
        except Exception as exc:
            event["lastPreflightError"] = type(exc).__name__
            time.sleep(min(2, max(0, end - time.monotonic())))
    event["finishedUtc"] = utc_now()
    return event


def run_continuation(args: argparse.Namespace, digest: str) -> int:
    entries, inventory_hash = load_inventory(args.inventory)
    requested = continuation_plan(args.rates, args.clients, args.repetitions)
    if any(cell not in entries for cell in requested):
        raise ValueError("inventory is missing a requested cell")
    skipped = [cell for cell in requested if entries[cell]["state"] == "measured"]
    plan = [cell for cell in requested if entries[cell]["state"] != "measured"]
    progress: dict[str, Any] = {
        "schemaVersion": 1, "benchmark": "minimal-opcua-read-rtt-matrix",
        "protocol": "inventory-continuation", "state": "running", "startedUtc": utc_now(),
        "endpoint": args.endpoint, "inventorySource": str(args.inventory.resolve()),
        "inventorySha256": inventory_hash, "skippedMeasured": [asdict(c) for c in skipped],
        "clientSourceSha256": hashlib.sha256(TOOL.read_bytes()).hexdigest(),
        "matrixSourceSha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        "firmware": {"sha": args.firmware_sha, "binSha256": digest,
                     "revision": args.firmware_revision, "profile": args.firmware_profile},
        "parameters": {"ratesHz": list(args.rates), "clients": list(args.clients),
                       "repetitions": args.repetitions, "warmupSeconds": args.warmup,
                       "durationSeconds": args.duration, "timeoutSeconds": args.timeout,
                       "maxInFlightPerClient": MAX_IN_FLIGHT},
        "plannedRuns": len(plan), "runs": [], "recoveries": [], "incidents": 0}
    def persist() -> None:
        save_progress(args.output_dir, progress)
        done = {Cell(**item["cell"]): item for item in progress["runs"]}
        path = args.output_dir / "matrix-inventory.csv"
        with path.with_suffix(".tmp").open("w", newline="", encoding="utf-8-sig") as stream:
            writer = csv.DictWriter(stream, fieldnames=INVENTORY_HEADER); writer.writeheader()
            for cell in plan:
                item = done.get(cell)
                writer.writerow({"mode": cell.mode, "offeredHzPerClient": cell.rate_hz,
                                 "clients": cell.clients, "repetition": cell.repetition,
                                 "state": item["state"] if item else "not-run",
                                 "directory": cell.name if item else ""})
        os.replace(path.with_suffix(".tmp"), path)
    persist()
    try:
        progress["identity"] = asyncio.run(preflight(args.endpoint, args.node_id, args.timeout))
    except Exception as exc:
        event = recover_server(args, "initial-preflight-" + type(exc).__name__)
        progress["recoveries"].append(event); persist()
        if not event["endpointReady"]:
            progress["state"] = "blocked-recovery"; persist(); return 1
        progress["identity"] = event["identity"]
    for cell in plan:
        print(f"START {len(progress['runs'])+1}/{len(plan)} {cell.name}", flush=True)
        run_dir = args.output_dir / cell.name; run_dir.mkdir()
        item: dict[str, Any] = {"cell": asdict(cell), "directory": cell.name,
                                "state": "failed", "startedUtc": utc_now()}
        summary: dict[str, Any] = {}
        try:
            with (args.output_dir / (cell.name + ".client.log")).open("wb") as log:
                result = subprocess.run(child_command(args, cell, run_dir),
                    cwd=TOOL.parent.parent.parent, env=child_environment(), check=False,
                    stdout=log, stderr=subprocess.STDOUT,
                    timeout=args.warmup + args.duration + args.timeout * (12 + cell.clients * 4) + 60)
            item["returnCode"] = result.returncode
            summary = read_summary(run_dir / "summary.json")
            validate_summary(summary, cell, args.node_id, args)
            if result.returncode != 0:
                raise ValueError("client returned nonzero")
            item.update(state="measured", summary="summary.json", **{
                key: summary[key] for key in ("completed", "failed", "timedOut", "missedDeadlines", "achievedReadRateHz")})
        except Exception as exc:
            item.update(validationError=type(exc).__name__, failurePhase="client-or-setup",
                        serverCrashConfirmed=False)
        item["finishedUtc"] = utc_now()
        incident = item["state"] != "measured" or summary.get("failed", 0) > 0 or summary.get("timedOut", 0) > 0
        item["incident"] = incident
        progress["runs"].append(item)
        if incident: progress["incidents"] += 1
        persist()  # Failed test is durable before attempting recovery.
        if incident and args.continue_after_failure:
            recovery = recover_server(args, cell.name + ": " +
                (item.get("validationError", "read-errors-or-timeouts")))
            item["recovery"] = recovery; progress["recoveries"].append(recovery); persist()
        elif incident:
            progress["state"] = "failed"; persist(); return 1
        print(f"DONE {len(progress['runs'])}/{len(plan)} {cell.name}: {item['state']}; "
              f"Read/s={summary.get('achievedReadRateHz', 'unavailable')}; incident={incident}", flush=True)
    progress["state"] = "complete-with-incidents" if progress["incidents"] else "complete"
    persist()
    return 1 if progress["incidents"] else 0


def run_matrix(args: argparse.Namespace) -> int:
    output = args.output_dir
    if output.exists() and any(output.iterdir()):
        raise ValueError("output directory must be empty; no resume or overwrite is performed")
    output.mkdir(parents=True, exist_ok=True)
    artifact = args.firmware_bin.resolve()
    if not artifact.is_file() or not 0 < artifact.stat().st_size <= 16 * 1024 * 1024:
        raise ValueError("firmware BIN must be an existing file of at most 16 MiB")
    digest = hashlib.sha256()
    with artifact.open('rb') as stream:
        for block in iter(lambda: stream.read(65536), b''):
            digest.update(block)
    if digest.hexdigest() != args.firmware_bin_sha.lower():
        raise ValueError("firmware BIN SHA-256 mismatch")
    if args.inventory:
        return run_continuation(args, digest.hexdigest())
    plan = build_plan(args.rates, args.clients, args.repetitions)
    protocol = "full" if (args.rates == RATES and args.clients == CLIENTS and
                           args.repetitions == REPETITIONS and args.warmup == 10 and
                           args.duration == 60 and args.timeout == 15) else "reduced"
    identity = asyncio.run(preflight(args.endpoint, args.node_id, args.timeout))
    progress: dict[str, Any] = {"schemaVersion": 1, "benchmark": "minimal-opcua-read-rtt-matrix",
                                "clientSourceSha256": hashlib.sha256(TOOL.read_bytes()).hexdigest(),
                                "matrixSourceSha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                                "state": "running", "protocol": protocol, "startedUtc": utc_now(),
                                "endpoint": args.endpoint, "identity": identity,
                                "firmware": {"sha": args.firmware_sha, "binSha256": digest.hexdigest(),
                                             "binArtifact": str(artifact),
                                             "revision": args.firmware_revision, "profile": args.firmware_profile},
                                "parameters": {"ratesHz": list(args.rates), "clients": list(args.clients),
                                               "repetitions": args.repetitions, "warmupSeconds": args.warmup,
                                               "durationSeconds": args.duration, "timeoutSeconds": args.timeout,
                                               "maxInFlightPerClient": MAX_IN_FLIGHT},
                                "plannedRuns": len(plan), "completedRuns": 0, "remainingRuns": len(plan), "runs": []}
    save_progress(output, progress)
    for cell in plan:
        print(f"START {len(progress['runs']) + 1}/{len(plan)} {cell.name}", flush=True)
        run_dir = output / cell.name
        child_timeout = args.warmup + args.duration + args.timeout * (64 + cell.clients * 8) + 60
        try:
            result = subprocess.run(child_command(args, cell, run_dir), cwd=TOOL.parent.parent.parent,
                                    env=child_environment(), check=False, timeout=child_timeout)
        except subprocess.TimeoutExpired:
            progress["runs"].append({"cell": asdict(cell), "directory": cell.name,
                                     "state": "failed", "validationError": "TimeoutExpired"})
            progress["state"] = "failed"; save_progress(output, progress)
            return 1
        item: dict[str, Any] = {"cell": asdict(cell), "directory": cell.name,
                                "returnCode": result.returncode, "state": "failed"}
        try:
            summary = read_summary(run_dir / "summary.json")
            validate_summary(summary, cell, identity["nodeId"], args)
            if result.returncode != 0:
                raise ValueError("RTT client returned nonzero despite measured summary")
            item.update({"state": "measured", "summary": "summary.json",
                         "completed": summary["completed"], "failed": summary["failed"],
                         "timedOut": summary["timedOut"], "missedDeadlines": summary["missedDeadlines"]})
        except Exception as exc:
            item["validationError"] = type(exc).__name__
            progress["runs"].append(item); progress["state"] = "failed"; save_progress(output, progress)
            return 1
        progress["runs"].append(item); save_progress(output, progress)
        print(f"DONE {len(progress['runs'])}/{len(plan)} {cell.name}: "
              f"{summary['achievedReadRateHz']:.3f} Read/s; missed={summary['missedDeadlines']}", flush=True)
    progress["state"] = "complete"; save_progress(output, progress)
    return 0


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("endpoint")
    parser.add_argument("--node-id", default="ns=1;s=Benchmark.Value")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--firmware-sha", required=True); parser.add_argument("--firmware-bin-sha", required=True)
    parser.add_argument("--firmware-bin", type=Path, required=True)
    parser.add_argument("--firmware-revision", required=True); parser.add_argument("--firmware-profile", default="minimal_opcua")
    parser.add_argument("--platform", default="RP2350B"); parser.add_argument("--build-type", default="Debug")
    parser.add_argument("--compiler", default="unknown"); parser.add_argument("--board-revision", default="unknown")
    parser.add_argument("--network-description", default="unknown")
    parser.add_argument("--rates", type=csv_positive_ints, default=RATES); parser.add_argument("--clients", type=csv_positive_ints, default=CLIENTS)
    parser.add_argument("--repetitions", type=int, default=REPETITIONS); parser.add_argument("--warmup", type=float, default=10.0)
    parser.add_argument("--duration", type=float, default=60.0); parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--smoke", action="store_true", help="Run one 10 Hz/one-client/one-repetition reduced proof")
    parser.add_argument("--inventory", type=Path, help="Read prior inventory; save continuation into a fresh output directory")
    parser.add_argument("--continue-after-failure", action="store_true")
    parser.add_argument("--reboot-tool", type=Path, help="Existing USB picotool; used only for reboot -f, never flashing")
    args = parser.parse_args(argv)
    split = urlsplit(args.endpoint)
    if split.username or split.password or len(args.endpoint) > 512: parser.error("endpoint must not contain credentials")
    if not args.node_id or len(args.node_id.encode()) > 512: parser.error("invalid node id")
    if not is_hex(args.firmware_sha, 7, 64): parser.error("--firmware-sha must be a 7..64 digit hexadecimal commit")
    if not is_hex(args.firmware_bin_sha, 64, 64): parser.error("--firmware-bin-sha must be a SHA-256 hexadecimal digest")
    if any(count not in CLIENTS for count in args.clients): parser.error("clients may only be 1,2,4")
    if any(rate not in RATES for rate in args.rates): parser.error("rates must be drawn from the declared six rates")
    if args.repetitions < 1 or args.repetitions > REPETITIONS: parser.error("repetitions must be 1..5")
    if (not math.isfinite(args.warmup) or args.warmup < 0 or
            any(not math.isfinite(value) or value <= 0 for value in (args.duration, args.timeout))):
        parser.error("warmup must be nonnegative and duration/timeout positive finite")
    if args.smoke:
        args.rates, args.clients, args.repetitions = (10,), (1,), 1
        args.warmup, args.duration = 1.0, 2.0
    if args.continue_after_failure and (not args.inventory or not args.reboot_tool or not args.reboot_tool.is_file()):
        parser.error("--continue-after-failure requires --inventory and an existing --reboot-tool")
    if args.inventory and args.smoke: parser.error("inventory continuation cannot use --smoke")
    return args


def main(argv: list[str] | None = None) -> int:
    try:
        return run_matrix(parse_args(argv))
    except KeyboardInterrupt:
        return 130
    except Exception as exc:
        print(f"ERROR: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
