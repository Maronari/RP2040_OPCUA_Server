#!/usr/bin/env python3
"""Decode a v0.6.1 security audit journal region dump.

The journal occupies trust slot 1 (Flash offset 0xFD0000, 64 KiB) on the
reference board (docs/releases/v0.6.1-audit-journal-design.md). Take the dump
over USB or SWD, for example:

    picotool save -r 0x10fd0000 0x10fe0000 audit.bin
    python3 static/tools/dump_audit_journal.py audit.bin

Records are printed in sequence order. Sequence gaps, dropped-event counts and
invalid (torn or foreign) pages are reported. Exit status: 0 on success, 2 for
a region of the wrong size, 3 with --strict when any page is invalid or a
sequence gap exists. The page rules mirror drivers/src/audit_journal_backend.c.
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib
from dataclasses import asdict, dataclass

PAGE_SIZE = 256
PAGE_COUNT = 256
REGION_SIZE = PAGE_SIZE * PAGE_COUNT
MAGIC = 0x31445541  # "AUD1"
SEQUENCE_LIMIT = 0xFFFFFFFE
FLAG_SUCCESS = 0x01
FLAG_TIME_VALID = 0x02
FLAG_ACTOR_REDACTED = 0x04
FLAGS_KNOWN = 0x07
TEXT_FIELDS = (("event", 28, 32), ("actor", 60, 32), ("subject", 92, 64), ("details", 156, 96))


@dataclass
class Record:
    page: int
    sequence: int
    boot_sequence: int
    uptime_ms: int
    epoch_s: int | None
    success: bool
    actor_redacted: bool
    dropped_before: int
    event: str
    actor: str
    subject: str
    details: str


def _text(field: bytes) -> str | None:
    end = field.find(b"\0")
    if end < 0 or any(field[end:]):
        return None
    return field[:end].decode("utf-8", "replace")


def decode_page(page: bytes, index: int = 0) -> tuple[str, Record | None]:
    """Return ("erased"|"valid"|"invalid", record)."""
    if len(page) != PAGE_SIZE:
        raise ValueError("page must be 256 bytes")
    if page == b"\xff" * PAGE_SIZE:
        return "erased", None
    magic, sequence, boot_sequence, uptime_ms, epoch_s = struct.unpack_from("<5I", page, 0)
    flags = page[20]
    (dropped_before,) = struct.unpack_from("<I", page, 24)
    (crc,) = struct.unpack_from("<I", page, 252)
    if magic != MAGIC or crc != (zlib.crc32(page[:252]) & 0xFFFFFFFF):
        return "invalid", None
    texts = {name: _text(page[offset:offset + size]) for name, offset, size in TEXT_FIELDS}
    if (sequence == 0 or sequence > SEQUENCE_LIMIT or boot_sequence == 0 or boot_sequence > sequence
            or flags & ~FLAGS_KNOWN or any(page[21:24])
            or (not flags & FLAG_TIME_VALID and epoch_s != 0)
            or any(value is None for value in texts.values()) or not texts["event"]):
        return "invalid", None
    return "valid", Record(
        page=index, sequence=sequence, boot_sequence=boot_sequence, uptime_ms=uptime_ms,
        epoch_s=epoch_s if flags & FLAG_TIME_VALID else None, success=bool(flags & FLAG_SUCCESS),
        actor_redacted=bool(flags & FLAG_ACTOR_REDACTED), dropped_before=dropped_before, **texts)


def decode_region(region: bytes) -> dict:
    if len(region) != REGION_SIZE:
        raise ValueError(f"region must be {REGION_SIZE} bytes, got {len(region)}")
    records: list[Record] = []
    invalid_pages: list[int] = []
    erased = 0
    for index in range(PAGE_COUNT):
        state, record = decode_page(region[index * PAGE_SIZE:(index + 1) * PAGE_SIZE], index)
        if state == "valid":
            records.append(record)
        elif state == "invalid":
            invalid_pages.append(index)
        else:
            erased += 1
    records.sort(key=lambda item: item.sequence)
    gaps = [(previous.sequence, current.sequence) for previous, current in zip(records, records[1:])
            if current.sequence != previous.sequence + 1]
    return {
        "records": records,
        "invalid_pages": invalid_pages,
        "erased_pages": erased,
        "gaps": gaps,
        "dropped_total": sum(record.dropped_before for record in records),
        "boots": sorted({record.boot_sequence for record in records}),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dump", help="64 KiB binary dump of the audit journal region")
    parser.add_argument("--json", action="store_true", help="print JSON instead of text")
    parser.add_argument("--strict", action="store_true", help="exit 3 on invalid pages or sequence gaps")
    args = parser.parse_args(argv)

    with open(args.dump, "rb") as handle:
        region = handle.read()
    try:
        result = decode_region(region)
    except ValueError as exc:
        print(f"dump_audit_journal: {exc}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps({**result, "records": [asdict(record) for record in result["records"]]}, indent=2))
    else:
        for record in result["records"]:
            when = f"epoch={record.epoch_s}" if record.epoch_s is not None else "epoch=unknown"
            dropped = f" dropped_before={record.dropped_before}" if record.dropped_before else ""
            redacted = " (redacted)" if record.actor_redacted else ""
            print(f"#{record.sequence} boot={record.boot_sequence} uptime_ms={record.uptime_ms} {when} "
                  f"event={record.event} actor={record.actor}{redacted} subject={record.subject} "
                  f"result={'success' if record.success else 'failure'}{dropped}"
                  + (f" details={record.details}" if record.details else ""))
        print(f"records={len(result['records'])} invalid_pages={len(result['invalid_pages'])} "
              f"erased_pages={result['erased_pages']} gaps={len(result['gaps'])} "
              f"dropped_total={result['dropped_total']} boots={len(result['boots'])}")
        for previous, current in result["gaps"]:
            print(f"gap: sequence {previous} -> {current}")
    if args.strict and (result["invalid_pages"] or result["gaps"]):
        return 3
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
