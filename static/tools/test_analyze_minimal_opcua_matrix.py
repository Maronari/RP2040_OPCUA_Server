#!/usr/bin/env python3
"""Small-fixture tests for strict post-completion matrix analysis."""
from __future__ import annotations

import csv
import sys
import tempfile
import unittest
from pathlib import Path

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path: sys.path.insert(0, str(TOOL_DIR))

import analyze_minimal_opcua_matrix as analyze
import run_minimal_opcua_matrix as matrix


def summary(cell: matrix.Cell) -> dict:
    return {"schemaVersion": 1, "benchmark": "opcua-read-rtt", "state": "measured", "hardwareState": "measured",
            "nodeId": "ns=1;s=Benchmark.Value", "valueType": "UInt32", "security": "None",
            "loadMode": cell.mode, "targetReadRateHz": cell.rate_hz, "clients": cell.clients,
            "warmupSeconds": 10.0, "durationSeconds": 60.0, "repetition": cell.repetition,
            "maxInFlightPerClient": 16, "scheduled": 1, "attempted": 1, "completed": 1,
            "failed": 0, "timedOut": 0, "missedDeadlines": 0, "lateResponses": 0,
            "outstandingAtWindowEnd": 0, "maximumInFlight": 1,
            "perClientCounters": [{"maximumInFlight": 1} for _ in range(cell.clients)],
            "achievedReadRateHz": 1 / 60, "measurementWindowMonotonicSeconds": {"start": 10.0, "end": 70.0},
            "rttMs": {"count": 1, "mean": 2.0, "p50": 2.0, "p95": 2.0, "p99": 2.0, "max": 2.0, "stddev": 0.0}}


def parameters() -> dict:
    return {"ratesHz": list(matrix.RATES), "clients": list(matrix.CLIENTS), "repetitions": 5,
            "warmupSeconds": 10.0, "durationSeconds": 60.0, "timeoutSeconds": 15.0,
            "maxInFlightPerClient": 16}


class AnalysisTests(unittest.TestCase):
    def test_incomplete_progress_is_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "completed full"):
            analyze.validate_progress({"state": "running", "protocol": "full"})

    def test_full_95_plan_requires_every_unique_cell(self) -> None:
        cells = matrix.build_plan(matrix.RATES, matrix.CLIENTS, 5)
        runs = [{"cell": {"mode": c.mode, "rate_hz": c.rate_hz, "clients": c.clients, "repetition": c.repetition},
                 "state": "measured", "returnCode": 0} for c in cells]
        progress = {"state": "complete", "protocol": "full", "plannedRuns": 95, "completedRuns": 95,
                    "remainingRuns": 0, "parameters": parameters(), "runs": runs}
        self.assertEqual(len(analyze.validate_progress(progress)), 95)
        progress["runs"][-1]["cell"] = dict(progress["runs"][0]["cell"])
        with self.assertRaisesRegex(ValueError, "duplicated"):
            analyze.validate_progress(progress)

    def test_raw_csv_and_summary_statistics_must_agree(self) -> None:
        cell = matrix.Cell("open-loop", 10, 1, 1)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); raw = root / "operations.csv"
            with raw.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=["client", "requestMonotonicSeconds", "responseMonotonicSeconds", "rttMs", "outcome", "error"])
                writer.writeheader(); writer.writerow({"client": 0, "requestMonotonicSeconds": 11, "responseMonotonicSeconds": 11.002, "rttMs": 2, "outcome": "completed", "error": ""})
            doc = summary(cell)
            result = analyze.validate_run(doc, {"mode": cell.mode, "rate_hz": cell.rate_hz, "clients": 1, "repetition": 1},
                                          {"nodeId": doc["nodeId"]}, parameters(), root)
            self.assertEqual(result["completed"], 1)
            doc["rttMs"]["mean"] = 3.0
            with self.assertRaisesRegex(ValueError, "raw samples"):
                analyze.validate_run(doc, {"mode": cell.mode, "rate_hz": cell.rate_hz, "clients": 1, "repetition": 1},
                                     {"nodeId": doc["nodeId"]}, parameters(), root)

    def test_case_aggregation_does_not_pool_percentiles(self) -> None:
        runs = []
        for cell in matrix.build_plan(matrix.RATES, matrix.CLIENTS, 5):
            item = summary(cell); item["rttMs"]["p99"] = float(cell.repetition); runs.append(item)
        cases = analyze.aggregate(runs)
        self.assertEqual(len(cases), 19)
        self.assertTrue(all(row["medianP99Ms"] == 3.0 for row in cases))


if __name__ == "__main__": unittest.main()
