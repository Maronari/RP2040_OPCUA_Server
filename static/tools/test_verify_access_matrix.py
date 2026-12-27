#!/usr/bin/env python3
"""Host test of verify_access_matrix.py against a fake device built from the real matrix.

A device that follows docs/security-permissions.md must pass, with and
without anonymous sessions; each injected defect must fail the run; bench
users must always be deleted; the admin password never reaches the report.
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

import verify_access_matrix as tool  # noqa: E402
import verify_security_policy as policy  # noqa: E402

PASSWORD = 'Matrix-Admin-4321'
MATRIX = tool.parse_matrix(tool.MATRIX_DOC.read_text(encoding='utf-8'))
WRITABLE = {'ns=1;s=Device.Identification.AssetId': 'Operator',
            'ns=1;s=Device.Configuration.HighAlarm': 'Operator',
            'ns=1;s=Device.Channels.Temperature1.UpdatePeriodMs': 'Operator',
            'ns=1;s=Device.Configuration.SecretKnob': 'Admin'}


class FakeDevice:
    defects: set = set()
    users: dict = {}


class FakeSession:
    def __init__(self, role):
        self.role = role

    @classmethod
    async def open(cls, args, username, password, client_cert=None, client_key=None):
        if username == args.admin_user:
            if password != PASSWORD:
                raise policy.StatusError('BadUserAccessDenied')
            return cls('Admin')
        if username not in FakeDevice.users or FakeDevice.users[username][0] != password:
            raise policy.StatusError('BadUserAccessDenied')
        return cls(FakeDevice.users[username][1])

    @classmethod
    async def open_anonymous(cls, args):
        if 'anonymous_refused' in FakeDevice.defects:
            raise policy.StatusError('BadSecurityPolicyRejected')
        if 'anonymous_timeout' in FakeDevice.defects:
            raise policy.StatusError('TimeoutError')
        return cls('Anonymous')

    def allowed(self, minimum):
        return tool.RANK[self.role] >= tool.RANK[minimum]

    async def browse(self):
        methods = set(MATRIX)
        if 'unlisted_method' in FakeDevice.defects:
            methods.add('ns=1;s=Device.Maintenance.Backdoor')
        if 'missing_method' in FakeDevice.defects:
            methods.discard('ns=1;s=Device.Maintenance.Reboot')
        return sorted(methods), sorted(WRITABLE) + ['ns=1;s=Device.Identification.Model']

    async def read_attribute(self, node_ids, attribute):
        values = {}
        for node in node_ids:
            if attribute == 'UserExecutable':
                ok = self.allowed(MATRIX.get(node, 'Admin'))
                if 'viewer_executes_service' in FakeDevice.defects and self.role == 'Viewer' and \
                        MATRIX.get(node) == 'Service':
                    ok = True
                values[node] = ok
            elif attribute == 'AccessLevel':
                values[node] = 3 if node in WRITABLE else 1
            else:
                need = WRITABLE.get(node)
                bit = need is not None and self.allowed(need)
                if 'operator_writes_admin_node' in FakeDevice.defects and self.role == 'Operator' and need:
                    bit = True
                values[node] = 3 if bit else 1
        if 'viewer_reads_fail' in FakeDevice.defects and self.role == 'Viewer' and attribute != 'AccessLevel':
            # A failed read must not pass as a refusal (BadUserAccessDenied on the attribute).
            values = {node: None for node in values}
        return values

    async def call(self, object_id, method_id, *inputs):
        if method_id == policy.METHOD_ADD_USER:
            name, password, role = inputs
            FakeDevice.users[name] = (password, role)
            return True
        if method_id == policy.METHOD_DELETE_USER:
            return FakeDevice.users.pop(inputs[0], None) is not None
        minimum = MATRIX.get(method_id, 'Admin')
        if 'calls_ungated' in FakeDevice.defects or self.allowed(minimum):
            return '{}'
        raise policy.StatusError('BadUserAccessDenied')

    async def rewrite_value(self, node_id):
        if self.allowed(WRITABLE[node_id]):
            return None
        raise policy.StatusError('BadUserAccessDenied')

    async def close(self):
        return None


def run(argv, defects=()):
    FakeDevice.defects = set(defects)
    FakeDevice.users = {}
    tool.SESSION = FakeSession
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = tool.main(argv)
    return code, out.getvalue()


def main():
    failures = []
    os.environ['OPCUA_ADMIN_PASSWORD'] = PASSWORD
    with tempfile.TemporaryDirectory() as tmp:
        report = Path(tmp) / 'r.json'
        base = ['opc.tcp://fake:4840', '--server-cert', 's.der', '--client-cert', 'c.der', '--client-key', 'c.pem',
                '--test-state', '--report', str(report)]
        for defects in ((), ('anonymous_refused',)):
            code, out = run(base, defects)
            data = json.loads(report.read_text(encoding='utf-8'))
            bad = [c['check'] for c in data['checks'] if not c['ok']]
            if code or bad:
                failures.append(f'compliant device {defects}: exit {code}, failed {bad}')
            if FakeDevice.users:
                failures.append(f'compliant device {defects}: bench users left {sorted(FakeDevice.users)}')
            print(f'compliant {defects}: exit {code}, {len(data["checks"])} checks')
        for defect in ('viewer_executes_service', 'operator_writes_admin_node', 'unlisted_method', 'missing_method',
                       'calls_ungated', 'anonymous_timeout', 'viewer_reads_fail'):
            code, out = run(base, {defect})
            text = report.read_text(encoding='utf-8')
            bad = [c['check'] for c in json.loads(text)['checks'] if not c['ok']]
            if code == 0 or not bad:
                failures.append(f'{defect}: not detected')
            if FakeDevice.users:
                failures.append(f'{defect}: bench users left behind')
            if PASSWORD in text or PASSWORD in out:
                failures.append(f'{defect}: password reached the output')
            print(f'{defect}: exit {code}, failed {bad[:2]}')
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                tool.parse_args(base[:-3] + base[-2:])
            failures.append('parse_args accepted a run without --test-state')
        except SystemExit as exc:
            if exc.code == 0:
                failures.append('parse_args exited 0 without --test-state')

    if len(MATRIX) < 60 or MATRIX.get('ns=1;s=Device.Maintenance.ChangePassword') != 'Admin' or \
            MATRIX.get('ns=1;s=Device.Maintenance.SaveConfig') != 'Operator':
        failures.append(f'matrix parse: {len(MATRIX)} entries')
    for text, why in (('no table', 'missing section'),
                      ('## Custom method matrix\n| Admin | `A`, `A` |\n', 'duplicate entry')):
        try:
            tool.parse_matrix(text)
            failures.append(f'parse_matrix accepted a {why}')
        except policy.ToolError:
            pass
    if tool.write_role('ns=1;s=Device.Channels.X.Value') != 'Operator' or \
            tool.write_role('ns=1;s=Device.Configuration.ValueX') != 'Admin':
        failures.append('write_role must match the last NodeId segment exactly')

    for failure in failures:
        print('FAIL:', failure)
    print('test_verify_access_matrix:', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
