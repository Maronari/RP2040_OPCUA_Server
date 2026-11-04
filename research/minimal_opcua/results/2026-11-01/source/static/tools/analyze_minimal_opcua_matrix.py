#!/usr/bin/env python3
"""Strict post-completion analysis for the full minimal OPC UA RTT matrix."""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
import statistics
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import run_minimal_opcua_matrix as matrix

MAX_PROGRESS_BYTES = 4 * 1024 * 1024
MAX_RAW_BYTES = 256 * 1024 * 1024
MAX_RAW_ROWS = 1_000_000
TOLERANCE = 1e-6


def read_json(path: Path, limit: int) -> dict[str, Any]:
    with path.open("rb") as stream:
        raw = stream.read(limit + 1)
    if len(raw) > limit:
        raise ValueError(f"{path.name} exceeds input bound")
    value = json.loads(raw)
    if not isinstance(value, dict):
        raise ValueError(f"{path.name} is not an object")
    return value


def near(actual: Any, expected: float, name: str) -> None:
    if not isinstance(actual, (int, float)) or isinstance(actual, bool) or not math.isfinite(actual):
        raise ValueError(f"invalid {name}")
    if not math.isclose(float(actual), expected, rel_tol=1e-9, abs_tol=TOLERANCE):
        raise ValueError(f"{name} does not match raw samples")


def nearest_rank(samples: list[float], fraction: float) -> float:
    ordered = sorted(samples)
    return ordered[math.ceil(fraction * len(ordered)) - 1]


def planned_cells() -> set[tuple[str, int | None, int, int]]:
    return {(cell.mode, cell.rate_hz, cell.clients, cell.repetition)
            for cell in matrix.build_plan(matrix.RATES, matrix.CLIENTS, matrix.REPETITIONS)}


def validate_progress(progress: dict[str, Any]) -> list[dict[str, Any]]:
    if progress.get("state") != "complete" or progress.get("protocol") != "full":
        raise ValueError("matrix is not a completed full protocol")
    if progress.get("plannedRuns") != 95 or progress.get("completedRuns") != 95 or progress.get("remainingRuns") != 0:
        raise ValueError("matrix counters do not describe 95 completed runs")
    parameters = progress.get("parameters")
    expected = {"ratesHz": list(matrix.RATES), "clients": list(matrix.CLIENTS), "repetitions": 5,
                "warmupSeconds": 10.0, "durationSeconds": 60.0, "timeoutSeconds": 15.0,
                "maxInFlightPerClient": 16}
    if not isinstance(parameters, dict) or any(parameters.get(key) != value for key, value in expected.items()):
        raise ValueError("matrix parameters do not match the declared full protocol")
    runs = progress.get("runs")
    if not isinstance(runs, list) or len(runs) != 95:
        raise ValueError("matrix progress does not retain 95 runs")
    observed: set[tuple[str, int | None, int, int]] = set()
    for item in runs:
        if not isinstance(item, dict) or item.get("state") != "measured" or item.get("returnCode") != 0:
            raise ValueError("progress contains a non-measured run")
        cell = item.get("cell")
        if not isinstance(cell, dict):
            raise ValueError("progress cell is invalid")
        key = (cell.get("mode"), cell.get("rate_hz"), cell.get("clients"), cell.get("repetition"))
        if key in observed or key not in planned_cells():
            raise ValueError("matrix cells are duplicated or outside the full plan")
        observed.add(key)
    if observed != planned_cells():
        raise ValueError("matrix is missing one or more required cells")
    return runs


def load_raw(path: Path, summary: dict[str, Any]) -> list[float]:
    if not path.is_file() or path.stat().st_size > MAX_RAW_BYTES:
        raise ValueError("operations CSV missing or exceeds raw size bound")
    samples: list[float] = []
    terminal = {"completed": 0, "failed": 0, "timedOut": 0, "lateResponses": 0}
    window = summary.get("measurementWindowMonotonicSeconds")
    if not isinstance(window, dict) or not all(isinstance(window.get(key), (int, float)) for key in ("start", "end")):
        raise ValueError("measurement window missing")
    start, end = float(window["start"]), float(window["end"])
    if not math.isfinite(start) or not math.isfinite(end) or end <= start:
        raise ValueError("measurement window invalid")
    with path.open("r", newline="", encoding="utf-8") as stream:
        reader = csv.DictReader(stream)
        expected = {"client", "requestMonotonicSeconds", "responseMonotonicSeconds", "rttMs", "outcome", "error"}
        if set(reader.fieldnames or ()) != expected:
            raise ValueError("operations CSV header differs from contract")
        for row_number, row in enumerate(reader, 1):
            if row_number > MAX_RAW_ROWS:
                raise ValueError("operations CSV row bound exceeded")
            try:
                request = float(row["requestMonotonicSeconds"]); response = float(row["responseMonotonicSeconds"])
                rtt = float(row["rttMs"])
            except (TypeError, ValueError) as exc:
                raise ValueError("operations CSV has invalid time values") from exc
            if not all(math.isfinite(value) for value in (request, response, rtt)) or response < request or rtt < 0:
                raise ValueError("operations CSV has invalid RTT ordering")
            near(rtt, (response - request) * 1000.0, "raw RTT")
            if not start <= request < end:
                raise ValueError("request lies outside the measurement window")
            outcome = row["outcome"]
            if outcome == "completed":
                if response > end:
                    raise ValueError("completed sample ends after measurement window")
                terminal["completed"] += 1; samples.append(rtt)
            elif outcome in ("bad-status", "exception"):
                terminal["failed"] += 1
            elif outcome == "timeout":
                terminal["timedOut"] += 1
            elif outcome in ("late", "after-window"):
                terminal["lateResponses"] += 1
            else:
                raise ValueError("unknown terminal operation outcome")
    for key, count in terminal.items():
        if summary.get(key) != count:
            raise ValueError(f"{key} summary count differs from raw operations")
    if summary.get("attempted") != sum(terminal.values()):
        raise ValueError("attempted summary count differs from raw operations")
    return samples


def validate_run(summary: dict[str, Any], cell: dict[str, Any], identity: dict[str, Any], parameters: dict[str, Any], run_dir: Path) -> dict[str, Any]:
    if summary.get("schemaVersion") != 1:
        raise ValueError("unsupported per-run summary schema")
    expected = SimpleNamespace(warmup=parameters["warmupSeconds"], duration=parameters["durationSeconds"],
                               timeout=parameters["timeoutSeconds"])
    matrix.validate_summary(summary, matrix.Cell(cell["mode"], cell["rate_hz"], cell["clients"], cell["repetition"]),
                            identity["nodeId"], expected)
    samples = load_raw(run_dir / "operations.csv", summary)
    rtt = summary["rttMs"]
    if len(samples) != summary["completed"] or len(samples) != rtt["count"]:
        raise ValueError("successful raw population differs from summary")
    if samples:
        expected_stats = {"mean": statistics.fmean(samples), "p50": statistics.median(samples),
                          "p95": nearest_rank(samples, .95), "p99": nearest_rank(samples, .99),
                          "max": max(samples), "stddev": statistics.pstdev(samples) if len(samples) > 1 else 0.0}
        for key, value in expected_stats.items(): near(rtt.get(key), value, f"rttMs.{key}")
    return summary


def median(values: list[float]) -> float:
    if len(values) != 5:
        raise ValueError("every full-protocol case needs five independent repetitions")
    return statistics.median(values)


def case_key(run: dict[str, Any]) -> tuple[str, int | None, int]:
    return run["loadMode"], run["targetReadRateHz"], run["clients"]


def aggregate(runs: list[dict[str, Any]]) -> list[dict[str, Any]]:
    groups: dict[tuple[str, int | None, int], list[dict[str, Any]]] = {}
    for run in runs: groups.setdefault(case_key(run), []).append(run)
    if len(groups) != 19:
        raise ValueError("full matrix must produce 19 aggregate cases")
    output = []
    for key, items in sorted(groups.items(), key=lambda pair: (pair[0][0], pair[0][1] or -1, pair[0][2])):
        if len(items) != 5: raise ValueError("aggregate case does not have five runs")
        completed = [item["completed"] for item in items]
        attempted = [item["attempted"] for item in items]
        row: dict[str, Any] = {"loadMode": key[0], "targetReadRateHz": key[1], "clients": key[2],
                               "repetitions": 5, "achievedMinHz": min(item["achievedReadRateHz"] for item in items),
                               "achievedMaxHz": max(item["achievedReadRateHz"] for item in items)}
        for name in ("mean", "p50", "p95", "p99", "max", "stddev"):
            row[f"median{name[0].upper()}{name[1:]}Ms"] = median([item["rttMs"][name] for item in items])
        row["medianErrorRate"] = median([(item["failed"] + item["timedOut"] + item["lateResponses"]) / attempt if attempt else 0.0
                                          for item, attempt in zip(items, attempted)])
        row["medianMissedRate"] = median([item["missedDeadlines"] / item["scheduled"] if item["scheduled"] else 0.0 for item in items])
        row["medianLateResponseRate"] = median([item["lateResponses"] / attempt if attempt else 0.0
                                                 for item, attempt in zip(items, attempted)])
        row["completedMedian"] = median([float(value) for value in completed])
        output.append(row)
    return output


def write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows: raise ValueError("cannot write empty CSV")
    with path.open("x", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0])); writer.writeheader(); writer.writerows(rows)


def fixture_metadata(matrix_dir: Path) -> dict[str, Any]:
    root = matrix_dir.parent
    dhcp = root / "dhcp.events.jsonl"
    result: dict[str, Any] = {"dhcpEvents": {"state": "unavailable"}, "startupConsole": {"state": "unavailable"}}
    if dhcp.is_file() and 0 < dhcp.stat().st_size <= MAX_PROGRESS_BYTES:
        try:
            events = [json.loads(line) for line in dhcp.read_text(encoding="utf-8").splitlines() if line]
            if events and all(isinstance(item, dict) and isinstance(item.get("event"), str) for item in events):
                result["dhcpEvents"] = {"state": "available", "count": len(events), "lastEvent": events[-1]["event"]}
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            pass
    console = root / "continuousconsole.log"
    if console.is_file() and 0 < console.stat().st_size <= MAX_RAW_BYTES:
        try:
            raw = console.read_bytes(); text = raw.decode("utf-8")
            lines = [line for line in text.splitlines() if line.strip()]
            if lines:
                result["startupConsole"] = {"state": "available", "bytes": len(raw), "lineCount": len(lines),
                                             "sha256": hashlib.sha256(raw).hexdigest()}
        except (OSError, UnicodeDecodeError):
            pass
    return result


def write_markdown(path: Path, progress: dict[str, Any], cases: list[dict[str, Any]], fixtures: dict[str, Any]) -> None:
    lines = ["# Minimal OPC UA Read RTT matrix", "", "This report is derived from the completed full 95-run hardware matrix.", "",
             f"- Firmware source SHA: `{progress['firmware']['sha']}`", f"- Firmware BIN SHA-256: `{progress['firmware']['binSha256']}`",
             f"- Client source SHA-256: `{progress.get('clientSourceSha256', 'unavailable')}`", f"- Matrix source SHA-256: `{progress.get('matrixSourceSha256', 'unavailable')}`", "",
             "Each case reports medians across five independent run summaries; no latency percentiles are pooled.", "",
             "| Mode | Offered Read/s | Clients | Achieved range Read/s | Median mean RTT ms | Median p99 RTT ms | Median error rate | Median missed rate | Median late rate |",
             "|---|---:|---:|---|---:|---:|---:|---:|---:|"]
    for row in cases:
        offered = "saturation" if row["targetReadRateHz"] is None else str(row["targetReadRateHz"])
        lines.append(f"| {row['loadMode']} | {offered} | {row['clients']} | {row['achievedMinHz']:.3f}–{row['achievedMaxHz']:.3f} | {row['medianMeanMs']:.3f} | {row['medianP99Ms']:.3f} | {row['medianErrorRate']:.6f} | {row['medianMissedRate']:.6f} | {row['medianLateResponseRate']:.6f} |")
    comparison = Path(__file__).resolve().parents[2] / "research" / "minimal_opcua" / "COMPARISON.md"
    relative = os.path.relpath(comparison, path.parent).replace("\\", "/")
    lines += ["", f"DHCP fixture metadata: `{fixtures['dhcpEvents']['state']}`; startup console metadata: `{fixtures['startupConsole']['state']}`.",
              "", f"For methodology and comparison constraints, see [COMPARISON.md]({relative})."]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def analyze(matrix_dir: Path, output: Path) -> int:
    if output.exists() and any(output.iterdir()): raise ValueError("analysis output directory must be empty")
    progress = read_json(matrix_dir / "progress.json", MAX_PROGRESS_BYTES)
    items = validate_progress(progress)
    identity, parameters = progress.get("identity"), progress.get("parameters")
    if not isinstance(identity, dict) or not isinstance(identity.get("nodeId"), str) or not isinstance(parameters, dict):
        raise ValueError("matrix identity or parameters missing")
    output.mkdir(parents=True, exist_ok=True)
    runs: list[dict[str, Any]] = []
    per_run: list[dict[str, Any]] = []
    for item in items:
        cell = item["cell"]; run_dir = matrix_dir / item["directory"]
        summary = read_json(run_dir / "summary.json", matrix.MAX_SUMMARY_BYTES)
        runs.append(validate_run(summary, cell, identity, parameters, run_dir))
        per_run.append({"directory": item["directory"], "loadMode": summary["loadMode"], "targetReadRateHz": summary["targetReadRateHz"], "clients": summary["clients"], "repetition": summary["repetition"], "achievedReadRateHz": summary["achievedReadRateHz"], "completed": summary["completed"], "failed": summary["failed"], "timedOut": summary["timedOut"], "missedDeadlines": summary["missedDeadlines"], "lateResponses": summary["lateResponses"], "meanRttMs": summary["rttMs"]["mean"], "p99RttMs": summary["rttMs"]["p99"]})
    cases = aggregate(runs); fixtures = fixture_metadata(matrix_dir)
    (output / "collection.json").write_text(json.dumps({"schemaVersion": 1, "runs": runs, "sourceMatrix": str(matrix_dir), "fixtureMetadata": fixtures}, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    write_csv(output / "per-run.csv", per_run); write_csv(output / "cases.csv", cases); write_markdown(output / "REPORT.md", progress, cases, fixtures)
    result = subprocess.run([sys.executable, str(HERE / "render_opcua_rtt_results.py"), str(output / "collection.json"), "--output-dir", str(output / "plots")], check=False)
    if result.returncode != 0: raise ValueError("renderer failed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("matrix_dir", type=Path); parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args(argv)
    try: return analyze(args.matrix_dir, args.output_dir)
    except (OSError, ValueError, KeyError, TypeError, json.JSONDecodeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr); return 1


if __name__ == "__main__":
    raise SystemExit(main())
