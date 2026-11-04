#!/usr/bin/env python3
"""Packet-boundary and target-selection tests for serve_test_dhcp."""
from __future__ import annotations

import json
import socket
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import serve_test_dhcp as dhcp


def request(mac: bytes = dhcp.TARGET_MAC, message_type: int = 1, extra: bytes = b"") -> bytes:
    packet = bytearray(240)
    packet[0:4] = bytes((1, 1, 6, 0)); packet[4:8] = b"\x12\x34\x56\x78"
    packet[28:34] = mac; packet[236:240] = dhcp.MAGIC
    return bytes(packet + bytes((53, 1, message_type)) + extra + b"\xff")


class DhcpPacketTests(unittest.TestCase):
    def test_target_discover_yields_fixed_offer(self) -> None:
        parsed = dhcp.parse_request(request())
        self.assertEqual(parsed, dhcp.Request(b"\x12\x34\x56\x78", b"\0\0\0\0", dhcp.TARGET_MAC, 1))
        packet = dhcp.reply(parsed, 2)
        self.assertEqual(packet[16:20], socket.inet_aton(dhcp.OFFERED_IP))
        self.assertEqual(packet[20:24], socket.inet_aton(dhcp.SERVER_IP))
        self.assertEqual(packet[28:34], dhcp.TARGET_MAC)
        options = dhcp.parse_options(packet)
        self.assertEqual(options[53], b"\x02")
        self.assertEqual(options[51], (3600).to_bytes(4, "big"))

    def test_malformed_or_truncated_options_are_ignored(self) -> None:
        self.assertIsNone(dhcp.parse_request(b"\0" * 239))
        truncated = request(extra=b"\x36\x04\xa9")[:-1]
        self.assertIsNone(dhcp.parse_request(truncated))
        no_end = request()[:-1]
        self.assertIsNone(dhcp.parse_request(no_end))

    def test_non_target_mac_is_parsed_but_cannot_match_target(self) -> None:
        other = dhcp.parse_request(request(bytes.fromhex("001122334455"), 3))
        self.assertIsNotNone(other)
        self.assertNotEqual(other.chaddr, dhcp.TARGET_MAC)
        self.assertEqual(other.message_type, 3)

    def test_stop_file_exits_cleanly_without_receiving_packets(self) -> None:
        class FakeSocket:
            def setsockopt(self, *_args): pass
            def bind(self, *_args): pass
            def settimeout(self, *_args): pass
            def __enter__(self): return self
            def __exit__(self, *_args): return False
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); stop = root / "stop"; log = root / "events.jsonl"; stop.write_text("stop")
            args = dhcp.parse_args(["--stop-file", str(stop), "--event-log", str(log)])
            with mock.patch.object(dhcp.socket, "socket", return_value=FakeSocket()):
                self.assertEqual(dhcp.serve(args), 0)
            events = [json.loads(line) for line in log.read_text().splitlines()]
            self.assertEqual([item["event"] for item in events], ["listening", "stopped"])


if __name__ == "__main__":
    unittest.main()
