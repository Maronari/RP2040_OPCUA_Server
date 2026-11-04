#!/usr/bin/env python3
"""Bounded, target-only DHCP fixture for the minimal OPC UA hardware campaign.

It serves exactly one W5500 MAC on the isolated direct-link network.  This is
host test infrastructure; it does not alter the device network stack.
"""
from __future__ import annotations

import argparse
import json
import os
import socket
import struct
import sys
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import BinaryIO

MAGIC = b"\x63\x82\x53\x63"
TARGET_MAC = bytes.fromhex("0008dc123456")
SERVER_IP = "169.254.34.198"
OFFERED_IP = "169.254.34.100"
NETMASK = "255.255.0.0"
LEASE_SECONDS = 3600
DEFAULT_IF_INDEX = 15
DEFAULT_TIMEOUT_SECONDS = 9000.0
MAX_TIMEOUT_SECONDS = 9000.0
IP_UNICAST_IF = 31  # Windows socket option used by the previous direct fixture.


@dataclass(frozen=True)
class Request:
    xid: bytes
    secs_flags: bytes
    chaddr: bytes
    message_type: int


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


def mac_text(mac: bytes) -> str:
    return ":".join(f"{part:02x}" for part in mac)


def parse_options(data: bytes) -> dict[int, bytes] | None:
    """Decode TLVs without accepting a truncated length or reading past input."""
    if len(data) < 240 or data[236:240] != MAGIC:
        return None
    result: dict[int, bytes] = {}
    offset = 240
    while offset < len(data):
        code = data[offset]; offset += 1
        if code == 0:
            continue
        if code == 255:
            return result
        if offset >= len(data):
            return None
        size = data[offset]; offset += 1
        if size > len(data) - offset:
            return None
        # First occurrence is retained.  A duplicate cannot change request
        # identity after the parser has accepted it.
        result.setdefault(code, data[offset:offset + size])
        offset += size
    return None


def parse_request(data: bytes) -> Request | None:
    if len(data) < 240 or data[0] != 1 or data[1] != 1 or data[2] != 6:
        return None
    options = parse_options(data)
    if options is None or len(options.get(53, b"")) != 1:
        return None
    message_type = options[53][0]
    if message_type not in (1, 3):
        return None
    return Request(xid=data[4:8], secs_flags=data[8:12], chaddr=data[28:34],
                   message_type=message_type)


def reply(request: Request, message_type: int) -> bytes:
    """Build an OFFER or ACK with a fixed one-hour lease and direct-link route."""
    response = bytearray(240)
    response[0:4] = bytes((2, 1, 6, 0))
    response[4:8] = request.xid
    response[8:12] = request.secs_flags
    response[16:20] = socket.inet_aton(OFFERED_IP)
    response[20:24] = socket.inet_aton(SERVER_IP)
    response[28:34] = request.chaddr
    response[236:240] = MAGIC
    options = bytearray((53, 1, message_type, 54, 4))
    options += socket.inet_aton(SERVER_IP)
    options += bytes((51, 4)) + struct.pack("!I", LEASE_SECONDS)
    options += bytes((1, 4)) + socket.inet_aton(NETMASK)
    options += bytes((3, 4)) + socket.inet_aton(SERVER_IP)
    options += bytes((6, 4)) + socket.inet_aton(SERVER_IP)
    options.append(255)
    return bytes(response + options)


def event(stream: BinaryIO | None, kind: str, **fields: object) -> None:
    document = {"utc": utc_now(), "event": kind, **fields}
    text = json.dumps(document, separators=(",", ":"), ensure_ascii=True)
    print(text, flush=True)
    if stream is not None:
        stream.write((text + "\n").encode("utf-8")); stream.flush()


def bind_interface(sock: socket.socket, if_index: int) -> None:
    # The direct adapter may be disconnected at process start.  Set this only
    # after receiving a real packet so Windows has a live route to the NIC.
    sock.setsockopt(socket.IPPROTO_IP, IP_UNICAST_IF, struct.pack("I", socket.htonl(if_index)))


def serve(args: argparse.Namespace) -> int:
    deadline = time.monotonic() + args.timeout
    event_stream: BinaryIO | None = None
    created_pidfile = False
    if args.event_log:
        event_stream = args.event_log.open("xb")
    try:
        if args.pidfile:
            with args.pidfile.open("x", encoding="ascii") as stream:
                stream.write(f"{os.getpid()}\n")
            created_pidfile = True
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        with sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            sock.bind(("", 67)); sock.settimeout(1.0)
            event(event_stream, "listening", server=SERVER_IP, offered=OFFERED_IP,
                  targetMac=mac_text(TARGET_MAC), ifIndex=args.if_index,
                  leaseSeconds=LEASE_SECONDS, timeoutSeconds=args.timeout)
            interface_bound = False
            while time.monotonic() < deadline:
                if args.stop_file and args.stop_file.exists():
                    event(event_stream, "stopped", reason="stop-file")
                    return 0
                try:
                    packet, source = sock.recvfrom(2048)
                except socket.timeout:
                    continue
                request = parse_request(packet)
                if request is None:
                    event(event_stream, "ignored", reason="malformed")
                    continue
                source_text = f"{source[0]}:{source[1]}"
                if request.chaddr != TARGET_MAC:
                    event(event_stream, "ignored", reason="non-target", mac=mac_text(request.chaddr), source=source_text)
                    continue
                if not interface_bound:
                    bind_interface(sock, args.if_index); interface_bound = True
                    event(event_stream, "interface-bound", ifIndex=args.if_index)
                if request.message_type == 1:
                    message, name = 2, "offer"
                else:
                    message, name = 5, "ack"
                payload = reply(request, message)
                # Both broadcasts are retained from the proven direct fixture:
                # the subnet form covers W5500 broadcast routing differences.
                sock.sendto(payload, ("255.255.255.255", 68))
                sock.sendto(payload, ("169.254.255.255", 68))
                event(event_stream, name, mac=mac_text(request.chaddr), source=source_text)
            event(event_stream, "timeout")
            return 1
    finally:
        if event_stream is not None:
            event_stream.close()
        if created_pidfile:
            try:
                args.pidfile.unlink()
            except FileNotFoundError:
                pass


def bounded_timeout(text: str) -> float:
    value = float(text)
    if not 0 < value <= MAX_TIMEOUT_SECONDS:
        raise argparse.ArgumentTypeError(f"must be within 0..{MAX_TIMEOUT_SECONDS:g} seconds")
    return value


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--if-index", type=int, default=DEFAULT_IF_INDEX)
    parser.add_argument("--timeout", type=bounded_timeout, default=DEFAULT_TIMEOUT_SECONDS)
    parser.add_argument("--event-log", type=Path)
    parser.add_argument("--pidfile", type=Path)
    parser.add_argument("--stop-file", type=Path,
                        help="Optional parent-owned sentinel; observed within the one-second receive interval")
    args = parser.parse_args(argv)
    if args.if_index < 1:
        parser.error("--if-index must be a positive Windows interface index")
    return args


def main(argv: list[str] | None = None) -> int:
    try:
        return serve(parse_args(argv))
    except KeyboardInterrupt:
        return 130
    except Exception as exc:
        print(json.dumps({"utc": utc_now(), "event": "fatal", "error": type(exc).__name__}),
              file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
