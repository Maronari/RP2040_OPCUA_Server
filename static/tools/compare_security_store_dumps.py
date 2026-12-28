#!/usr/bin/env python3
"""Compare two Flash dumps around a security-store event (P7 erase-and-reseed).

Procedure: docs/security-operations-policy.md, section 7.  Take a dump
before the event and one after it, over USB (BOOTSEL) or SWD:

    picotool save -a before.bin                       # whole 16 MiB Flash, or
    picotool save -r 0x10f58000 0x11000000 before.bin # the store regions only

    python3 compare_security_store_dumps.py before.bin after.bin --expect-reseed

Checks:
  * the configuration region (0xf80000, 128 KiB, or 120 KiB with
    --v062-diag-tail to exclude the separate boot journal), the security state
    (0xfe0000) and the OTA state (0xff0000) are byte-identical;
  * every audit journal record present in both dumps is unchanged; records
    missing from the second dump are only the oldest, contiguous, and no more
    than the whole sectors the new records needed; new records continue the
    sequence; the second journal has no invalid page and no sequence gap;
  * with --expect-reseed: the new records include a boot record and the
    store reseed ("bootstrap store created"), and with --expect-trust-seed
    the trust list update from build assets.

The identity and trust slots (0xfa0000-0xfcffff) are not compared: the
event is expected to rewrite them.  Output is one JSON report; exit status
0 when every check passes, 1 when one fails, 2 for an unusable dump.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dump_audit_journal  # noqa: E402

FLASH_BYTES = 16 * 1024 * 1024
STORE_BASE = 0xF58000  # maintenance journal: first region of the store readback
SECTOR_PAGES = 4096 // dump_audit_journal.PAGE_SIZE
AUDIT = 0xFD0000
REGIONS = (('configuration', 0xF80000, 0x20000), ('security state', 0xFE0000, 0x10000),
           ('OTA state', 0xFF0000, 0x10000))


class DumpError(ValueError):
    pass


def flash_view(data):
    """Maps Flash offsets to dump bytes for a whole-Flash or store-region dump."""
    if len(data) == FLASH_BYTES:
        return lambda offset, size: data[offset:offset + size]
    if len(data) == FLASH_BYTES - STORE_BASE:
        return lambda offset, size: data[offset - STORE_BASE:offset - STORE_BASE + size]
    raise DumpError(f'dump is {len(data)} bytes: expected {FLASH_BYTES} (whole Flash) '
                    f'or {FLASH_BYTES - STORE_BASE} (0x{STORE_BASE:x}..0x{FLASH_BYTES:x})')


def differing_pages(before, after):
    page = dump_audit_journal.PAGE_SIZE
    return [index for index in range(0, len(before), page) if before[index:index + page] != after[index:index + page]]


def record_key(record):
    fields = dict(vars(record))
    fields.pop('page')
    return fields


def compare(before_data, after_data, expect_reseed=False, expect_trust_seed=False, v062_diag_tail=False):
    """List of {'check', 'ok', 'detail'}."""
    before, after = flash_view(before_data), flash_view(after_data)
    checks = []

    def check(name, ok, detail=''):
        checks.append({'check': name, 'ok': bool(ok), 'detail': detail})

    for name, offset, size in REGIONS:
        if v062_diag_tail and name == 'configuration':
            size -= 8192
        pages = differing_pages(before(offset, size), after(offset, size))
        check(f'{name} 0x{offset:06x} unchanged', not pages,
              f'{len(pages)} of {size // dump_audit_journal.PAGE_SIZE} pages differ'
              + (f', first at 0x{offset + pages[0]:06x}' if pages else ''))

    old = dump_audit_journal.decode_region(before(AUDIT, dump_audit_journal.REGION_SIZE))
    new = dump_audit_journal.decode_region(after(AUDIT, dump_audit_journal.REGION_SIZE))
    old_records = {record.sequence: record for record in old['records']}
    new_records = {record.sequence: record for record in new['records']}
    if not old_records:
        check('audit journal before the event has records', False, 'no valid record in the first dump')
        return checks
    common = sorted(set(old_records) & set(new_records))
    changed = [sequence for sequence in common if record_key(old_records[sequence]) != record_key(new_records[sequence])]
    check('audit records in both dumps are unchanged', not changed, f'{len(common)} common; changed {changed[:10]}')

    added = sorted(set(new_records) - set(old_records))
    newest = max(old_records)
    check('new audit records continue the sequence',
          bool(added) and added == list(range(newest + 1, newest + 1 + len(added))),
          f'{len(added)} new after #{newest}' + (f': #{added[0]}..#{added[-1]}' if added else ''))

    missing = sorted(set(old_records) - set(new_records))
    oldest = min(old_records)
    needed_pages = max(0, len(added) - old['erased_pages'])
    allowed = -(-needed_pages // SECTOR_PAGES) * SECTOR_PAGES
    check('only the oldest audit records were evicted, by whole sectors',
          missing == list(range(oldest, oldest + len(missing))) and len(missing) <= allowed,
          f"{len(missing)} evicted (allowed {allowed}: {len(added)} new, {old['erased_pages']} free pages before)"
          + (f': #{missing[0]}..#{missing[-1]}' if missing else ''))
    check('audit journal after the event is intact', not new['invalid_pages'] and not new['gaps'],
          f"invalid pages {new['invalid_pages'][:8]}, gaps {new['gaps'][:8]}")

    events = [(new_records[sequence].event, new_records[sequence].details) for sequence in added]
    if expect_reseed:
        check('new records include a boot', any(event == 'boot' for event, _ in events),
              ', '.join(event for event, _ in events[:12]))
        check('new records include the store reseed',
              any(event == 'security-store' and 'bootstrap store created' in details for event, details in events))
    if expect_trust_seed:
        check('new records include the trust list seed', any(event == 'trust-list-update' for event, _ in events))
    return checks


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('before', help='Dump taken before the event')
    parser.add_argument('after', help='Dump taken after the event')
    parser.add_argument('--expect-reseed', action='store_true', help='Require boot and store-reseed records')
    parser.add_argument('--expect-trust-seed', action='store_true',
                        help='Require a trust-list-update record (image with a build trust list)')
    parser.add_argument('--v062-diag-tail', action='store_true',
                        help='Exclude the v0.6.2 boot journal at 0xf9e000..0xf9ffff')
    parser.add_argument('--report', help='Also write the JSON report to this path')
    args = parser.parse_args(argv)
    try:
        checks = compare(Path(args.before).read_bytes(), Path(args.after).read_bytes(),
                         args.expect_reseed, args.expect_trust_seed, args.v062_diag_tail)
    except (DumpError, ValueError, OSError) as exc:
        print(f'compare_security_store_dumps: {exc}', file=sys.stderr)
        return 2
    for item in checks:
        print(f"[{'PASS' if item['ok'] else 'FAIL'}] {item['check']}: {item['detail']}")
    passed = all(item['ok'] for item in checks)
    text = json.dumps({'command': 'compare-security-store-dumps', 'passed': passed, 'checks': checks},
                      indent=2, sort_keys=True)
    if args.report:
        Path(args.report).write_text(text + '\n', encoding='utf-8')
    print(text)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
