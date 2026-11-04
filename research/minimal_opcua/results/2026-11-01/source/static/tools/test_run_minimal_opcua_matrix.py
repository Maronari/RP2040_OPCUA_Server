#!/usr/bin/env python3
"""Unit tests for the minimal RTT matrix orchestrator."""
from __future__ import annotations

import asyncio
import json
import hashlib
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import run_minimal_opcua_matrix as matrix


def measured(cell: matrix.Cell, node_id: str = "ns=1;s=Benchmark.Value") -> dict:
    return {"benchmark": "opcua-read-rtt", "state": "measured", "hardwareState": "measured",
            "nodeId": node_id, "valueType": "UInt32", "security": "None", "loadMode": cell.mode,
            "targetReadRateHz": cell.rate_hz, "clients": cell.clients, "scheduled": 2,
            "attempted": 2, "completed": 2, "failed": 0, "timedOut": 0,
            "missedDeadlines": 0, "outstandingAtWindowEnd": 0, "maximumInFlight": 1,
            "lateResponses": 0, "durationSeconds": 2.0, "warmupSeconds": 1.0,
            "perClientCounters": [{"maximumInFlight": 1} for _ in range(cell.clients)],
            "repetition": cell.repetition, "maxInFlightPerClient": 16, "achievedReadRateHz": 1.0,
            "rttMs": {"count": 2, "mean": 1.0, "p50": 1.0,
            "p95": 1.0, "p99": 1.0, "max": 1.0, "stddev": 0.0}}


class MatrixTests(unittest.TestCase):
    def test_default_plan_is_full_95_runs(self) -> None:
        plan = matrix.build_plan(matrix.RATES, matrix.CLIENTS, matrix.REPETITIONS)
        self.assertEqual(len(plan), 95)
        self.assertEqual(plan[:5], [matrix.Cell("closed-loop", None, 1, index) for index in range(1, 6)])
        self.assertEqual(sum(cell.mode == "open-loop" for cell in plan), 90)

    def test_summary_requires_accounting_identity_and_uint32(self) -> None:
        cell = matrix.Cell("open-loop", 200, 4, 1)
        matrix.validate_summary(measured(cell), cell, "ns=1;s=Benchmark.Value")
        bad = measured(cell); bad["timedOut"] = 1
        with self.assertRaisesRegex(ValueError, "terminal counters"):
            matrix.validate_summary(bad, cell, "ns=1;s=Benchmark.Value")
        bad = measured(cell); bad["valueType"] = "Float"
        with self.assertRaisesRegex(ValueError, "UInt32"):
            matrix.validate_summary(bad, cell, "ns=1;s=Benchmark.Value")
        four_clients = matrix.Cell("open-loop", 200, 4, 1)
        global_peak = measured(four_clients); global_peak["maximumInFlight"] = 64
        matrix.validate_summary(global_peak, four_clients, "ns=1;s=Benchmark.Value")
        global_peak["maximumInFlight"] = 65
        with self.assertRaisesRegex(ValueError, "aggregate"):
            matrix.validate_summary(global_peak, four_clients, "ns=1;s=Benchmark.Value")

    def test_smoke_is_marked_reduced_and_no_directory_is_resumed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); output = root / "out"
            artifact = root / 'test.bin'
            artifact.write_bytes(b'host-test-fixture')
            args = matrix.parse_args(["opc.tcp://127.0.0.1:4840", "--output-dir", str(output),
                                      "--firmware-sha", "a" * 40,
                                      "--firmware-bin", str(artifact),
                                      "--firmware-bin-sha", hashlib.sha256(artifact.read_bytes()).hexdigest(),
                                      "--firmware-revision", "test", "--smoke"])
            self.assertEqual((args.rates, args.clients, args.repetitions, args.duration), ((10,), (1,), 1, 2.0))

            async def fake_preflight(*_args):
                return {"nodeId": args.node_id, "valueType": "UInt32",
                        "benchmarkObjectNodeId": "ns=1;s=Benchmark", "benchmarkObjectBrowseName": "Benchmark"}

            def fake_run(command, **_kwargs):
                run_dir = Path(command[command.index("--output-dir") + 1]); run_dir.mkdir(parents=True)
                mode = command[command.index("--mode") + 1]
                clients = int(command[command.index("--clients") + 1])
                rate = (None if mode == "closed-loop" else int(command[command.index("--rate-hz") + 1]))
                (run_dir / "summary.json").write_text(json.dumps(measured(matrix.Cell(mode, rate, clients, 1))))
                return type("Result", (), {"returncode": 0})()

            with mock.patch.object(matrix, "preflight", fake_preflight), mock.patch.object(matrix.subprocess, "run", fake_run):
                self.assertEqual(matrix.run_matrix(args), 0)
            progress = json.loads((output / matrix.PROGRESS_NAME).read_text())
            self.assertEqual((progress["state"], progress["protocol"], progress["plannedRuns"], progress["completedRuns"]),
                             ("complete", "reduced", 2, 2))
            with self.assertRaisesRegex(ValueError, "empty"):
                matrix.run_matrix(args)
            args.output_dir = root / 'bad-hash-output'
            args.firmware_bin_sha = '0' * 64
            with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                matrix.run_matrix(args)

    def test_nonempty_directory_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary); (output / "prior").write_text("x")
            args = matrix.parse_args(["opc.tcp://127.0.0.1:4840", "--output-dir", str(output),
                                      "--firmware-sha", "abcdef0", "--firmware-bin", "unused.bin",
                                      "--firmware-bin-sha", "b" * 64, "--firmware-revision", "x"])
            with self.assertRaisesRegex(ValueError, "empty"):
                matrix.run_matrix(args)


class PreflightIntegration(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self) -> None:
        try:
            from asyncua import Server, ua
        except ImportError as exc:  # pragma: no cover - tool dependency is installed in CI image
            self.skipTest(str(exc))
        self.server = Server(); await self.server.init()
        self.server.set_endpoint("opc.tcp://127.0.0.1:48557/minimal-matrix")
        namespace = await self.server.register_namespace("urn:test:minimal")
        benchmark = await self.server.nodes.objects.add_object(ua.NodeId("Benchmark", namespace), "Benchmark")
        self.node_id = ua.NodeId("Benchmark.Value", namespace).to_string()
        await benchmark.add_variable(ua.NodeId("Benchmark.Value", namespace), "Benchmark.Value",
                                     ua.Variant(1, ua.VariantType.UInt32))
        await self.server.start()

    async def asyncTearDown(self) -> None:
        await self.server.stop()

    async def test_preflight_proves_parent_and_uint32(self) -> None:
        result = await matrix.preflight("opc.tcp://127.0.0.1:48557/minimal-matrix", self.node_id, 2)
        self.assertEqual(result["valueType"], "UInt32")
        self.assertEqual(result["benchmarkObjectBrowseName"], "Benchmark")


if __name__ == "__main__":
    unittest.main()
