#!/usr/bin/env python3
"""Render measured opcua-read-rtt JSON summaries to PNG and SVG."""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import sys

MAX_INPUT_BYTES = 32 * 1024 * 1024
MAX_RUNS = 1000


def load_runs(paths: list[Path]) -> list[dict]:
    runs = []
    if not 1 <= len(paths) <= 1000:
        raise ValueError("supply 1..1000 JSON files")
    for path in paths:
        with path.open("rb") as stream:
            raw = stream.read(MAX_INPUT_BYTES + 1)
        if len(raw) > MAX_INPUT_BYTES:
            raise ValueError("input exceeds 32 MiB")
        document = json.loads(raw)
        if not isinstance(document, dict):
            raise ValueError("expected JSON object")
        candidates = document.get("runs", [document])
        if not isinstance(candidates, list):
            raise ValueError("runs must be an array")
        for run in candidates:
            if not isinstance(run, dict) or run.get("benchmark") != "opcua-read-rtt":
                raise ValueError("unexpected benchmark schema")
            if run.get("schemaVersion") != 1:
                raise ValueError("unsupported schema version")
            if run.get("state") != "measured":
                continue
            # A host/mock measurement must never be silently pooled with board data.
            for key in ("targetReadRateHz", "achievedReadRateHz"):
                value = run.get(key)
                if key == "targetReadRateHz" and value is None and run.get("loadMode") == "closed-loop":
                    continue
                if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0:
                    raise ValueError(f"invalid {key}")
            rtt = run.get("rttMs")
            if not isinstance(rtt, dict):
                raise ValueError("missing RTT statistics")
            for key in ("mean", "p50", "p95", "p99"):
                value = rtt.get(key)
                if value is not None and (isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0):
                    raise ValueError(f"invalid RTT {key}")
            for key in ("attempted", "scheduled", "failed", "timedOut", "missedDeadlines"):
                if type(run.get(key)) is not int or run[key] < 0:
                    raise ValueError(f"invalid {key}")
            runs.append(run)
            if len(runs) > MAX_RUNS:
                raise ValueError("more than 1000 measured runs")
    if not runs:
        raise ValueError("no measured runs; not-run/failed data cannot form performance plots")
    return runs


def group_key(run: dict) -> tuple:
    return tuple(str(run.get(key, "unavailable")) for key in
                 ("configurationLabel", "profile", "loadMode", "clients", "security", "valueType", "platform", "hardwareState"))


def render(runs: list[dict], output: Path) -> list[Path]:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    output.mkdir(parents=True, exist_ok=True)
    groups: dict[tuple, list[dict]] = {}
    for run in runs:
        groups.setdefault(group_key(run), []).append(run)
    definitions = (
        ("mean-rtt", "Mean RTT (ms)", [("mean", lambda r: r["rttMs"]["mean"])]),
        ("percentiles", "RTT (ms)", [(p, lambda r, p=p: r["rttMs"][p]) for p in ("p50", "p95", "p99")]),
        ("throughput", "Successful Reads / s", [("achieved", lambda r: r["achievedReadRateHz"])]),
        ("errors", "Fraction", [("errors incl. timeouts", lambda r: (r["failed"] + r["timedOut"]) / r["attempted"] if r["attempted"] else None),
                                  ("missed", lambda r: r["missedDeadlines"] / r["scheduled"] if r["scheduled"] else None)]),
    )
    files = []
    for name, ylabel, metrics in definitions:
        fig, ax = plt.subplots(figsize=(10, 6), layout="constrained")
        for key, values in groups.items():
            label = " / ".join(key)
            # Repetitions remain individual points: no undocumented pooled percentiles.
            for metric, extract in metrics:
                points = sorted((r["achievedReadRateHz"] / r.get("clients", 1) if r.get("targetReadRateHz") is None
                                 else r["targetReadRateHz"], extract(r)) for r in values if extract(r) is not None)
                if points:
                    ax.scatter([p[0] for p in points], [p[1] for p in points], label=f"{label} / {metric}", s=25)
        ax.set(xlabel="Read/s per client (open-loop: offered; closed-loop: achieved)", ylabel=ylabel,
               title="OPC UA Read RTT research — individual repetitions")
        ax.grid(True, alpha=.3)
        ax.legend(fontsize=6)
        for suffix in ("png", "svg"):
            path = output / f"{name}.{suffix}"
            fig.savefig(path, dpi=160)
            files.append(path)
        plt.close(fig)
    # Legacy diagnostics are raw numeric values only when the corresponding
    # node was readable. Unavailable strings/nulls never become zero bytes.
    resource_points = []
    for run in runs:
        after = run.get("diagnostics", {}).get("after", {})
        if not isinstance(after, dict):
            continue
        for metric in ("free_heap", "min_free_heap", "psram_used", "psram_free", "psram_largest"):
            value = after.get(metric)
            if type(value) in (int, float) and math.isfinite(value) and value >= 0:
                resource_points.append((run, metric, value))
    if resource_points:
        fig, ax = plt.subplots(figsize=(10, 6), layout="constrained")
        series = {}
        for run, metric, value in resource_points:
            key = " / ".join(group_key(run)) + " / " + metric
            x = run["achievedReadRateHz"] / run.get("clients", 1) if run.get("targetReadRateHz") is None else run["targetReadRateHz"]
            series.setdefault(key, []).append((x, value))
        for key, points in series.items():
            ax.scatter([p[0] for p in points], [p[1] for p in points], label=key, s=25)
        ax.set(xlabel="Read/s per client (open-loop: offered; closed-loop: achieved)", ylabel="Bytes",
               title="Post-window resource snapshots (min_free_heap is lifetime minimum)")
        ax.grid(True, alpha=.3)
        ax.legend(fontsize=6)
        for suffix in ("png", "svg"):
            path = output / f"resources.{suffix}"
            fig.savefig(path, dpi=160)
            files.append(path)
        plt.close(fig)
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        files = render(load_runs(args.inputs), args.output_dir)
    except (ValueError, OSError, ImportError, TypeError, KeyError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    print(f"Wrote {len(files)} plots to {args.output_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
