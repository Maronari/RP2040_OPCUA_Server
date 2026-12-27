#!/usr/bin/env python3
"""Host test of measure_security_load.py against a fake device.

A healthy fake passes every phase; an allocation failure, a stack below the
threshold, a failed rotation or import, an accepted unknown user and a
device without diagnostics each fail the run.  Argument refusals and the
absence of the admin password from the report are checked too.
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import measure_security_load as tool  # noqa: E402

PASSWORD = 'Load-Pass-5678'
TASKS = {'AuditTask': 696, 'OpcUaTask': 30080, 'InitTask': 0, 'IDLE': 920}


class FakeLoadDevice:
    defects: set = set()
    log: list = []

    def __init__(self, args, password):
        self.args = args
        self.failures = 0
        self.used = 99_000

    async def reboot(self, wait_s):
        self.failures = 0
        self.log.append('reboot')

    async def login(self, username=None, password=None):
        if username == tool.UNKNOWN_USER and 'unknown_user_accepted' not in self.defects:
            raise RuntimeError('BadUserAccessDenied')
        self.used += 100

    async def sampler_session(self):
        if 'no_diagnostics' in self.defects:
            raise RuntimeError('BadNodeIdUnknown')

        async def read():
            if 'heap_failure' in self.defects and self.used > 100_000:
                self.failures = 1
            sample = {name: 0 for name in tool.METRICS}
            sample.update({'Heap.UsedBytes': self.used, 'Heap.FailedAllocations': self.failures,
                           'Heap.PeakUsedBytes': self.used, 'PSRAM.UsedBytes': 5_400_000})
            for task, free in TASKS.items():
                sample[f'Tasks.{task}.Present'] = task != 'InitTask'
                low = 'low_stack' in self.defects and task == 'AuditTask'
                sample[f'Tasks.{task}.StackHighWatermarkBytes'] = 100 if low else free
            return sample
        return object(), read

    @staticmethod
    async def close(client):
        return None

    async def rotate(self, apply):
        self.log.append('rotate-apply' if apply else 'rotate-validate')
        return 'rotate_fails' not in self.defects

    async def target(self):
        return 'urn:rp2-opcua:FAKE0001'

    async def config(self, packages, sequence, apply):
        self.log.append(f'config {sequence} {"apply" if apply else "validate"}')
        return 'import_fails' not in self.defects


def run(argv, defects=()):
    FakeLoadDevice.defects = set(defects)
    FakeLoadDevice.log = []
    tool.DEVICE = FakeLoadDevice
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        code = tool.main(argv)
    return code, output.getvalue()


def main():
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    tool.REFUSED_LOGIN_SPACING_S = 0.0
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        key = Path(tmp) / 'signer.pem'
        key.write_bytes(ec.generate_private_key(ec.SECP256R1()).private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        report = Path(tmp) / 'report.json'
        base = ['opc.tcp://fake:4840', '--server-cert', 's.der', '--client-cert', 'c.der', '--client-key', 'c.pem',
                '--identity-cert', 'i.der', '--identity-key', 'i.key', '--signer-key', str(key), '--sequence', '100',
                '--sample-interval', '0.01', '--idle-seconds', '0.05', '--settle-seconds', '0.05',
                '--reboot-wait', '0', '--test-state', '--report', str(report), '--samples', str(Path(tmp) / 's')]
        os.environ['OPCUA_ADMIN_PASSWORD'] = PASSWORD

        code, out = run(base)
        payload = json.loads(report.read_text(encoding='utf-8'))
        bad = [c['check'] for c in payload['checks'] if not c['ok']]
        if code != 0 or bad:
            failures.append(f'healthy device: exit {code}, failed {bad}')
        if sorted(payload['phases']) != sorted(tool.PHASES):
            failures.append(f"healthy device: phases {sorted(payload['phases'])}")
        if FakeLoadDevice.log.count('reboot') != len(tool.PHASES):
            failures.append('every phase must start with a reboot')
        sequences = [entry for entry in FakeLoadDevice.log if entry.startswith('config')]
        if [int(entry.split()[1]) for entry in sequences] != list(range(100, 100 + len(sequences))):
            failures.append(f'package sequences not consecutive: {sequences}')
        if not (Path(tmp) / 's' / 'audit.json').exists():
            failures.append('--samples wrote no per-phase file')
        if any('InitTask' in c['detail'] for c in payload['checks'] if 'stack' in c['check']):
            failures.append('a task that is not present was judged')
        print(f'healthy device: exit {code}, {len(payload["checks"])} checks')

        for defect in ('heap_failure', 'low_stack', 'rotate_fails', 'import_fails', 'unknown_user_accepted',
                       'no_diagnostics'):
            code, out = run(base + ['--phases', 'idle,audit,import,rotate-validate'], {defect})
            text = report.read_text(encoding='utf-8')
            bad = [c['check'] for c in json.loads(text)['checks'] if not c['ok']]
            if code == 0 or not bad:
                failures.append(f'{defect}: not detected')
            if PASSWORD in text or PASSWORD in out:
                failures.append(f'{defect}: password reached the output')
            print(f'{defect}: exit {code}, failed {bad[:2]}')

        refusals = (
            ([a for a in base if a != '--test-state'], 'without --test-state'),
            (base + ['--phases', 'idle,bogus'], 'an unknown phase'),
            (base + ['--phases', 'rotate-apply,rotate-apply'], 'two rotate-apply phases'),
            ([a for a in base if a not in ('--identity-cert', 'i.der')], 'rotation without an identity'),
            ([a for a in base if a not in ('--sequence', '100')], 'import without a sequence'),
        )
        for argv, why in refusals:
            try:
                with contextlib.redirect_stderr(io.StringIO()):
                    tool.parse_args(argv)
                failures.append(f'parse_args accepted a run {why}')
            except SystemExit as exc:
                if exc.code == 0:
                    failures.append(f'parse_args exited 0 {why}')
        code, _ = run(base[:base.index('--identity-cert')] + base[base.index('--signer-key'):]
                      + ['--phases', 'idle'])
        if code != 0:
            failures.append('idle alone must not need an identity')

    for failure in failures:
        print('FAIL:', failure)
    print('test_measure_security_load:', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
