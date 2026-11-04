#!/usr/bin/env python3
"""Focused deterministic and local-server tests for opcua_read_rtt_bench."""
from __future__ import annotations

import asyncio
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import opcua_read_rtt_bench as bench


class UnitTests(unittest.IsolatedAsyncioTestCase):
    async def test_connection_loss_stops_closed_loop_dispatch(self):
        class Node:
            async def read_data_value(self, **_kwargs):
                raise ConnectionError('test transport closed')
        class Client:
            def get_node(self, _node_id): return Node()
        run = bench.Run(0)
        start = bench.time.perf_counter()
        await bench.run_closed_loop(Client(), 'ns=1;s=x', start, start + .05, .01, run)
        self.assertTrue(run.transport_fenced)
        self.assertEqual(run.counters.attempted, 1)
        self.assertEqual(run.counters.failed, 1)
        self.assertEqual(len(run.errors), 1)

    async def test_watchdog_is_quiet_for_bounded_run(self):
        with mock.patch.dict(os.environ, {'OPCUA_USERNAME': '', 'OPCUA_PASSWORD': ''}):
            args = bench.parse_args(['opc.tcp://host:4840', '--security', 'None', '--output-dir', 'build/unused'])
        client = mock.Mock()
        client.connect = mock.AsyncMock()
        with mock.patch.object(bench.opcua_common, 'Client', return_value=client) as factory:
            self.assertIs(await bench.prepare_client(args), client)
        interval = factory.call_args.kwargs['watchdog_intervall']
        self.assertGreater(interval, args.duration + args.warmup + args.timeout * 64)

    def test_percentiles_and_counters(self) -> None:
        self.assertEqual(bench.percentile([1.0, 2.0, 3.0, 4.0], .95), 4.0)
        summary = bench.latency_summary([1.0, 2.0, 3.0, 4.0])
        self.assertEqual(summary["p50"], 2.5)
        self.assertEqual(summary["p95"], 4.0)
        self.assertEqual(summary["stddev"], (1.25 ** .5))
        report = bench.counter_report(bench.Counters(timed_out=2, missed_deadlines=3))
        self.assertEqual(report, {"scheduled": 0, "attempted": 0, "completed": 0,
                                  "failed": 0, "timedOut": 2, "missedDeadlines": 3,
                                  "outstandingAtWindowEnd": 0, "maximumInFlight": 0,
                                  "lateResponses": 0})
        self.assertEqual(sum(bench.open_loop_slot_count(600000.0, 600000.3,
                                                         index / 800.0, 200.0)
                             for index in range(4)), 240)

    def test_parse_rejects_unbounded_clients(self) -> None:
        with self.assertRaises(SystemExit):
            bench.parse_args(["opc.tcp://host:4840", "--security", "None", "--clients", "5",
                              "--output-dir", "build/test"])

    async def test_timeout_fences_client_and_excludes_sample(self) -> None:
        class Node:
            async def read_data_value(self, **_kwargs):
                await asyncio.sleep(.02)
        class Client:
            def get_node(self, _node_id): return Node()
        run = bench.Run(0)
        still_safe = await bench.read_value(Client(), "ns=2;s=x", .001,
                                            asyncio.get_running_loop().time() + 1.0, run)
        self.assertFalse(still_safe)
        self.assertTrue(run.transport_fenced)
        self.assertEqual(run.counters.timed_out, 1)
        self.assertEqual(run.records[0]["outcome"], "timeout")
        self.assertEqual(run.counters.completed, 0)

    async def test_cancelling_wrapper_cancels_child_operation(self) -> None:
        cancelled = asyncio.Event()
        async def blocker():
            try:
                await asyncio.Event().wait()
            finally:
                cancelled.set()
        task = asyncio.create_task(bench.bounded(blocker(), 1.0))
        await asyncio.sleep(0)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        await asyncio.wait_for(cancelled.wait(), .1)

    async def test_open_loop_never_exceeds_limit_or_bursts(self) -> None:
        class Node:
            async def read_data_value(self, **_kwargs):
                await asyncio.sleep(.01)
                return type("Value", (), {"StatusCode": None})()
        class Client:
            def get_node(self, _node_id): return Node()
        run = bench.Run(0); start = __import__("time").perf_counter() + .002
        await bench.run_open_loop(Client(), "ns=2;s=x", start, start + .025, 1000.0,
                                  0.0, 1.0, 1, run)
        self.assertLessEqual(run.counters.maximum_in_flight, 1)
        self.assertGreater(run.counters.missed_deadlines, 0)

    async def test_partial_connection_failure_closes_already_open_client(self) -> None:
        class Client:
            closed = False
            async def disconnect(self): self.closed = True
        first = Client()
        with tempfile.TemporaryDirectory() as temporary, mock.patch.dict(os.environ, {"OPCUA_USERNAME": "", "OPCUA_PASSWORD": ""}):
            args = bench.parse_args(["opc.tcp://127.0.0.1:48555/fail", "--node-id", "ns=2;s=x",
                                     "--security", "None", "--clients", "2", "--duration", ".1",
                                     "--output-dir", temporary])
            with mock.patch.object(bench, "prepare_client", side_effect=[first, RuntimeError("connect")]):
                self.assertEqual(await bench.execute(args), 1)
            self.assertTrue(first.closed)
            self.assertEqual(json.loads((Path(temporary) / "summary.json").read_text())["state"], "failed")

    async def test_non_scalar_node_and_secure_missing_identity_are_rejected(self) -> None:
        class Node:
            async def read_data_value(self, **_kwargs):
                return type("DataValue", (), {"StatusCode": None,
                    "Value": type("Variant", (), {"Value": [1], "VariantType": "Int32"})()})()
        class Client:
            def get_node(self, _node_id): return Node()
        args = bench.parse_args(["opc.tcp://127.0.0.1:4840", "--node-id", "ns=2;s=array",
                                 "--security", "None", "--output-dir", "build/test"])
        with self.assertRaisesRegex(ValueError, "scalar"):
            await bench.resolve_node(Client(), args)
        bench.opcua_common.load_asyncua()
        with mock.patch.dict(os.environ, {"OPCUA_USERNAME": "", "OPCUA_PASSWORD": ""}):
            secure = bench.parse_args(["opc.tcp://127.0.0.1:4840", "--node-id", "ns=2;s=x",
                                       "--security", "Basic256Sha256", "--output-dir", "build/test"])
            with self.assertRaisesRegex(ValueError, "username"):
                await bench.prepare_client(secure)

    def test_capacity_overflow_is_explicit(self) -> None:
        run = bench.Run(0)
        with mock.patch.object(bench, "MAX_RAW_SAMPLES", 1), mock.patch.object(bench, "MAX_ERRORS", 1):
            run.record(0, 1, "completed"); run.record(1, 2, "completed")
            run.error("one", "x"); run.error("two", "x")
        self.assertTrue(run.sample_overflow)
        self.assertTrue(run.error_overflow)

    async def test_late_window_and_timeout_populations_are_distinct(self) -> None:
        class Node:
            async def read_data_value(self, **_kwargs):
                return type("Value", (), {"StatusCode": None})()
        class Client:
            def get_node(self, _node_id): return Node()
        tracker = bench.InFlight()
        run = bench.Run(0, shared_in_flight=tracker)
        # Request is inside the window, completion is outside it, within timeout.
        with mock.patch.object(bench.time, "perf_counter", side_effect=[1.0, 1.0, 1.2, 1.2]):
            await bench.read_value(Client(), "ns=2;s=x", 1.0, 1.1, run)
        self.assertEqual((run.counters.completed, run.counters.late_responses, run.counters.timed_out), (0, 1, 0))
        self.assertEqual((tracker.active, tracker.peak), (0, 1))
        run = bench.Run(0)
        with mock.patch.object(bench.time, "perf_counter", side_effect=[1.0, 1.0, 1.2, 1.2]):
            await bench.read_value(Client(), "ns=2;s=x", .1, 2.0, run)
        self.assertEqual((run.counters.late_responses, run.counters.timed_out), (0, 1))
        self.assertTrue(run.transport_fenced)

    def test_all_requested_rates_have_exact_slot_counts(self) -> None:
        for rate in (10, 50, 100, 200, 500, 1000):
            for clients in (1, 2, 4):
                counts = [bench.open_loop_slot_count(600000.0, 600060.0,
                    bench.read_arrival_phase_offset(index, clients, rate), rate)
                    for index in range(clients)]
                self.assertEqual(counts, [rate * 60] * clients)

    async def test_observed_revision_uses_software_version_node(self) -> None:
        class Node:
            async def read_value(self): return "0.6.0-test"
        client = mock.Mock()
        client.get_node.return_value = Node()
        self.assertEqual(await bench.observed_firmware_revision(client, .1), "0.6.0-test")
        client.get_node.assert_called_once_with("ns=0;i=2264")

    async def test_diagnostic_timeout_fences_remaining_reads(self) -> None:
        release = asyncio.Event()
        settled = asyncio.Event()
        class Node:
            async def read_value(self):
                try:
                    await release.wait()
                except asyncio.CancelledError:
                    await release.wait()
                finally:
                    settled.set()
        client = mock.Mock()
        client.get_node.return_value = Node()
        values, fenced = await bench.diagnostics(client, .001)
        self.assertTrue(fenced)
        self.assertEqual(client.get_node.call_count, 1)
        self.assertTrue(all(value == "unavailable: transport fenced"
                            for value in values["opcuaResources"].values()))
        release.set()
        await asyncio.wait_for(settled.wait(), .1)

    async def test_existing_output_is_preserved_before_connect(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp) / "summary.json"
            evidence.write_text("prior evidence", encoding="utf-8")
            args = bench.parse_args(["opc.tcp://127.0.0.1:4840", "--security", "None", "--output-dir", tmp])
            with mock.patch.object(bench, "prepare_client") as connect:
                self.assertEqual(await bench.execute(args), 1)
                connect.assert_not_called()
            self.assertEqual(evidence.read_text(encoding="utf-8"), "prior evidence")


class LocalServerIntegration(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self) -> None:
        try:
            from asyncua import Server, ua
        except ImportError as exc:  # pragma: no cover - repository installs asyncua for tools
            self.skipTest(str(exc))
        self._server = Server()
        await self._server.init()
        self._server.set_endpoint("opc.tcp://127.0.0.1:48555/opcua-rtt-test")
        namespace = await self._server.register_namespace("urn:test:opcua-rtt")
        self._node_id = ua.NodeId("scalar", namespace).to_string()
        await self._server.nodes.objects.add_variable(ua.NodeId("scalar", namespace), "scalar", 42.0)
        await self._server.start()

    async def asyncTearDown(self) -> None:
        await self._server.stop()

    async def test_actual_read_service_writes_summary_and_csv(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            args = bench.parse_args([
                "opc.tcp://127.0.0.1:48555/opcua-rtt-test", "--node-id", self._node_id,
                "--security", "None", "--mode", "open-loop", "--rate-hz", "50",
                "--clients", "1", "--max-in-flight", "1", "--warmup", "0",
                "--duration", ".05", "--timeout", "1", "--output-dir", str(output),
                "--configuration-label", "test", "--profile", "local",
            ])
            bench.opcua_common.load_asyncua()
            self.assertEqual(await bench.execute(args), 0)
            report = json.loads((output / "summary.json").read_text(encoding="utf-8"))
            self.assertEqual(report["state"], "measured")
            self.assertEqual(report["nodeId"], self._node_id)
            self.assertEqual(report["valueType"], "Double")
            self.assertGreater(report["completed"], 0)
            self.assertEqual(report["hardwareState"], "not-run")
            self.assertIn("rttMs", report)
            self.assertTrue((output / "operations.csv").read_text(encoding="utf-8").startswith("client,"))
            self.assertTrue((output / "errors.csv").is_file())


if __name__ == "__main__":
    unittest.main()
