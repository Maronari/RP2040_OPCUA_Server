#!/usr/bin/env python3
"""Renderer input validation; fixtures are host test data, never board evidence."""
import json
from pathlib import Path
import tempfile
import unittest

import render_opcua_rtt_results as renderer


class RenderTests(unittest.TestCase):
    def test_partial_unknown_and_not_run_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "report.json"
            for text in ('{"runs":', '{}', json.dumps({"schemaVersion": 1, "benchmark": "opcua-read-rtt", "state": "not-run"})):
                path.write_text(text, encoding="utf-8")
                with self.assertRaises(ValueError):
                    renderer.load_runs([path])

    def test_measured_fixture_and_output(self):
        run = {"schemaVersion": 1, "benchmark": "opcua-read-rtt", "state": "measured",
               "hardwareState": "not-run", "configurationLabel": "host-test-fixture",
               "targetReadRateHz": 10, "achievedReadRateHz": 9,
               "attempted": 10, "scheduled": 10, "failed": 1, "timedOut": 0,
               "missedDeadlines": 0, "rttMs": {"mean": 1, "p50": 1, "p95": 2, "p99": 2}}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "report.json"
            path.write_text(json.dumps({"runs": [run]}), encoding="utf-8")
            loaded = renderer.load_runs([path])
            self.assertEqual(loaded, [run])
            files = renderer.render(loaded, Path(tmp) / "plots")
            self.assertEqual(len(files), 8)
            self.assertTrue(all(p.stat().st_size > 100 for p in files))
            run.update(loadMode="closed-loop", targetReadRateHz=None)
            path.write_text(json.dumps(run), encoding="utf-8")
            self.assertEqual(renderer.load_runs([path]), [run])
            run["diagnostics"] = {"after": {"free_heap": 1234, "psram_used": "unavailable"}}
            files = renderer.render([run], Path(tmp) / "resources")
            self.assertEqual(len(files), 10)
            run["achievedReadRateHz"] = float("nan")
            path.write_text(json.dumps(run), encoding="utf-8")
            with self.assertRaises(ValueError):
                renderer.load_runs([path])

    def test_hardware_and_security_are_separate_groups(self):
        self.assertNotEqual(renderer.group_key({"hardwareState": "not-run"}),
                            renderer.group_key({"hardwareState": "measured"}))
        self.assertNotEqual(renderer.group_key({"security": "None"}),
                            renderer.group_key({"security": "Basic256Sha256/SignAndEncrypt"}))


if __name__ == "__main__":
    unittest.main()
