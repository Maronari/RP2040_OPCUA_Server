#!/usr/bin/env python3
"""Host test of compare_security_store_dumps.py with synthetic store dumps."""
from __future__ import annotations

import contextlib
import io
import struct
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import compare_security_store_dumps as tool  # noqa: E402
import dump_audit_journal as journal  # noqa: E402

PAGES = journal.PAGE_COUNT


def page(sequence, boot, event='login', details='Admin'):
    data = bytearray(journal.PAGE_SIZE)
    struct.pack_into('<5I', data, 0, journal.MAGIC, sequence, boot, 1000 + sequence, 0)
    data[20] = journal.FLAG_SUCCESS
    texts = {'event': event, 'actor': 'system', 'subject': 'test', 'details': details}
    for name, offset, size in journal.TEXT_FIELDS:
        encoded = texts[name].encode()
        data[offset:offset + len(encoded)] = encoded
    struct.pack_into('<I', data, 252, zlib.crc32(bytes(data[:252])) & 0xFFFFFFFF)
    return bytes(data)


def store_dump(journal_pages, config_byte=0x11):
    """A 0xf58000..0x1000000 readback with the given audit pages (None = erased)."""
    data = bytearray(b'\xff' * (tool.FLASH_BYTES - tool.STORE_BASE))
    base = 0xF80000 - tool.STORE_BASE
    data[base:base + 0x20000] = bytes([config_byte]) * 0x20000
    audit = tool.AUDIT - tool.STORE_BASE
    for index, content in enumerate(journal_pages):
        if content is not None:
            data[audit + index * journal.PAGE_SIZE:audit + (index + 1) * journal.PAGE_SIZE] = content
    return bytes(data)


def ring(records):
    """Pages for (sequence, boot, event, details) written in ring order with sector eviction."""
    pages = [None] * PAGES
    for sequence, boot, event, details in records:
        index = (sequence - 1) % PAGES
        if index % tool.SECTOR_PAGES == 0 and pages[index] is not None:
            for erased in range(index, index + tool.SECTOR_PAGES):
                pages[erased] = None
        pages[index] = page(sequence, boot, event, details)
    return pages


def scenario():
    old = [(s, 1, 'login', 'Admin') for s in range(1, 251)]
    new = old + [(251, 2, 'boot', 'valid=250'), (252, 2, 'security-store', 'bootstrap store created'),
                 (253, 2, 'trust-list-update', 'trust list updated')] + \
        [(s, 2, 'login', 'Admin') for s in range(254, 267)]
    return old, new


def run(before, after, *flags):
    with tempfile.TemporaryDirectory() as tmp:
        first, second = Path(tmp) / 'a.bin', Path(tmp) / 'b.bin'
        first.write_bytes(before)
        second.write_bytes(after)
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = tool.main([str(first), str(second), *flags])
    return code, out.getvalue()


def main():
    failures = []
    old, new = scenario()
    before = store_dump(ring(old))
    after = store_dump(ring(new))

    code, out = run(before, after, '--expect-reseed', '--expect-trust-seed')
    if code != 0:
        failures.append('compliant reseed: exit %d\n%s' % (code, out))
    whole = bytearray(b'\xff' * tool.FLASH_BYTES)
    whole[tool.STORE_BASE:] = before
    code, _ = run(bytes(whole), after, '--expect-reseed')
    if code != 0:
        failures.append('whole-Flash dump against a store readback: exit %d' % code)

    def expect_fail(name, b, a, *flags, code_expected=1):
        code, out = run(b, a, *flags)
        if code != code_expected:
            failures.append(f'{name}: exit {code}, expected {code_expected}')
        print(f'{name}: exit {code}')

    changed = bytearray(after)
    changed[0xf9e000 - tool.STORE_BASE] ^= 1
    expect_fail('legacy config tail changed', before, changed)
    if run(before, changed, '--v062-diag-tail')[0] != 0:
        failures.append('diagnostic tail mismatch')
    changed[0xf9dfff - tool.STORE_BASE] ^= 1
    expect_fail('last config byte changed', before, changed, '--v062-diag-tail')
    expect_fail('configuration changed', before, store_dump(ring(new), config_byte=0x22))
    pages = ring(new)
    pages[100] = page(101, 1, 'login', 'Changed')
    expect_fail('common record changed', before, store_dump(pages))
    pages = ring(new)
    pages[150] = None
    expect_fail('record in the middle missing', before, store_dump(pages))
    pages = ring(new)
    pages[3] = None
    expect_fail('gap among new records', before, store_dump(pages))
    pages = ring(new)
    pages[200] = b'\x00' * journal.PAGE_SIZE
    expect_fail('invalid page after', before, store_dump(pages))
    pages = ring(new)
    for index in range(16, 32):
        pages[index] = None
    expect_fail('two sectors evicted for one', before, store_dump(pages))
    no_reseed = [r if r[2] != 'security-store' else (r[0], r[1], 'login', 'Admin') for r in new]
    expect_fail('reseed expected but absent', before, store_dump(ring(no_reseed)), '--expect-reseed')
    code, _ = run(before, after)
    if code != 0:
        failures.append('integrity-only mode without reseed flags: exit %d' % code)
    no_trust = [r if r[2] != 'trust-list-update' else (r[0], r[1], 'login', 'Admin') for r in new]
    expect_fail('trust seed expected but absent', before, store_dump(ring(no_trust)), '--expect-trust-seed')
    expect_fail('no new records', before, before)
    expect_fail('short dump', before, after[:-1], code_expected=2)

    for failure in failures:
        print('FAIL:', failure)
    print('test_compare_security_store_dumps:', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
