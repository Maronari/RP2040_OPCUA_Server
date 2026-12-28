#!/usr/bin/env python3
"""Read the v0.6.2 boot journal from a raw region, store or full Flash dump."""
import argparse
import json
from pathlib import Path
import struct
import zlib

OWNERS = ("network", "acquisition", "time", "alarm", "history", "storage", "opcua")
REASONS = ("unknown", "watchdog", "deadline", "fatal", "software-request")


def decode(data):
    records, invalid = [], []
    for index in range(32):
        page = data[index * 256:(index + 1) * 256]
        if page == bytes([255]) * 256:
            continue
        magic, boot, reason, mask, fault, available, crc = struct.unpack_from("<4sI4BI", page)
        if (magic != b"BDG1" or not boot or page[-1] or crc != zlib.crc32(page[:12])
                or any(a ^ b != 255 for a, b in zip(page[:16], page[16:32]))
                or reason >= len(REASONS) or mask > 127 or available > 1):
            invalid.append(index)
            continue
        records.append(dict(page=index, boot=boot, reason=REASONS[reason],
                            expired=[name for i, name in enumerate(OWNERS) if mask & (1 << i)],
                            fault=fault if available else None))
    records.sort(key=lambda r: r["boot"])
    ambiguous = len(records) > 1 and records[-1]["boot"] == records[-2]["boot"]
    return dict(records=records, invalid_pages=invalid, ambiguous=ambiguous)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    path = parser.parse_args().dump
    try:
        with path.open("rb") as stream:
            offset = {8192: 0, 0x1000000: 0xf9e000, 0xa8000: 0x46000}.get(stream.seek(0, 2))
            if offset is None:
                parser.error("expected a journal, store from 0xf58000 or full 16 MiB image")
            stream.seek(offset)
            data = stream.read(8192)
            if len(data) != 8192:
                parser.error("short read")
    except OSError as exc:
        parser.error(str(exc))
    report = decode(data)
    print(json.dumps(report, indent=2))
    return int(bool(report["invalid_pages"] or report["ambiguous"]))


if __name__ == "__main__":
    raise SystemExit(main())
