#!/usr/bin/env python3
"""Host test of verify_access_matrix.py against a fake device built from the real matrix.

A device that follows docs/security-permissions.md must pass, with and
without anonymous sessions; each injected defect must fail the run; bench
users must always be deleted; the admin password never reaches the report.
"""
from __future__ import annotations

import argparse
import asyncio
import contextlib
import io
import json
import os
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import rotate_identity  # noqa: E402
import verify_access_matrix as tool  # noqa: E402
import verify_security_policy as policy  # noqa: E402

PASSWORD = 'Matrix-Admin-4321'
MATRIX = tool.parse_matrix(tool.MATRIX_DOC.read_text(encoding='utf-8'))
CHANNEL_NS = 5  # not 4 as on the reference board: the tool must look it up
DOCUMENT = tool.MATRIX_DOC.read_text(encoding='utf-8')
WRITABLE = {node: tool.write_role(node)
            for node in tool.expected_writable(DOCUMENT, tool.DEFAULT_CHANNELS, (), CHANNEL_NS)}
VALUE_NODE = f'ns={CHANNEL_NS};s=Device.Channels.c_646F2D31.Value'  # channel ID "do-1"
EXTRA_NODE = 'ns=1;s=Device.Configuration.SecretKnob'
LOST_NODE = 'ns=1;s=Device.Configuration.HighAlarm'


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
            raise policy.StatusError('BadIdentityTokenRejected')
        if 'anonymous_channel_refused' in FakeDevice.defects:
            raise policy.StatusError('BadSecurityPolicyRejected')
        if 'anonymous_timeout' in FakeDevice.defects:
            raise policy.StatusError('TimeoutError')
        return cls('Anonymous')

    @classmethod
    async def open_unsecured(cls, args):
        if 'open_channel' in FakeDevice.defects:
            return cls('Anonymous')
        raise policy.StatusError('TimeoutError' if 'open_channel_timeout' in FakeDevice.defects
                                 else 'BadSecurityPolicyRejected')

    async def channel_namespace(self):
        return CHANNEL_NS

    async def endpoint_modes(self):
        return ['None_', 'SignAndEncrypt'] if 'open_endpoint' in FakeDevice.defects else ['SignAndEncrypt']

    def allowed(self, minimum):
        if self.role == 'Anonymous' and 'anonymous_is_operator' in FakeDevice.defects:
            return tool.RANK['Operator'] >= tool.RANK[minimum]
        return tool.RANK[self.role] >= tool.RANK[minimum]

    async def browse(self):
        methods = set(MATRIX)
        if 'unlisted_method' in FakeDevice.defects:
            methods.add('ns=1;s=Device.Maintenance.Backdoor')
        if 'missing_method' in FakeDevice.defects:
            methods.discard('ns=1;s=Device.Maintenance.Reboot')
        return sorted(methods), sorted(WRITABLE) + ['ns=1;s=Device.Identification.Model', EXTRA_NODE, VALUE_NODE]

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
                if node == LOST_NODE and 'variable_lost_write' in FakeDevice.defects or \
                        node == EXTRA_NODE and 'variable_gained_write' in FakeDevice.defects or \
                        node == VALUE_NODE and 'channel_writable' in FakeDevice.defects:
                    values[node] ^= 2
            else:
                need = WRITABLE.get(node, 'Admin' if 'variable_gained_write' in FakeDevice.defects else None)
                if node == VALUE_NODE:
                    need = 'Operator' if 'channel_writable' in FakeDevice.defects else None
                bit = need is not None and self.allowed(need)
                if 'viewer_writes' in FakeDevice.defects and self.role == 'Viewer' and need:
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


def real_session_checks():
    """The parts of the real session class a fake session would hide: channel, namespaces, browsing."""
    failures = []
    calls = []

    class Client:
        async def set_security(self, policy_class, **options):
            calls.append((policy_class, options['mode']))

        async def get_namespace_array(self):
            return ['ua', 'device', 'di', 'amb', 'other', tool.CHANNEL_NAMESPACE_URI]

        async def get_endpoints(self):
            return [SimpleNamespace(SecurityMode=3), SimpleNamespace(SecurityMode=1)]

        def get_node(self, node_id):
            async def children():
                return tree.get(node_id, [])
            return SimpleNamespace(get_children_descriptions=children)

    def ref(node_id, node_class):
        return SimpleNamespace(NodeId=SimpleNamespace(NamespaceIndex=int(node_id[3:].split(';')[0]),
                                                      to_string=lambda: node_id), NodeClass=node_class)

    channel = VALUE_NODE.rsplit('.', 1)[0]
    tree = {tool.ROOT_NODE: [ref('ns=1;s=Device.Channels', 'Object'), ref('ns=0;i=2253', 'Object')],
            'ns=1;s=Device.Channels': [ref(channel, 'Object'), ref('ns=1;s=Device.Channels.M', 'Method')],
            channel: [ref(VALUE_NODE, 'Variable')], 'ns=0;i=2253': [ref('ns=0;i=2254', 'Variable')]}
    saved = (getattr(rotate_identity, 'ua', None), getattr(rotate_identity, 'security_policies', None))
    modes = {1: 'None_', 3: 'SignAndEncrypt'}

    class Mode:
        SignAndEncrypt = 3

        def __new__(cls, value):
            return SimpleNamespace(name=modes[value])

    rotate_identity.ua = SimpleNamespace(
        MessageSecurityMode=Mode, NodeClass=SimpleNamespace(Method='Method', Variable='Variable', Object='Object'))
    rotate_identity.security_policies = SimpleNamespace(SecurityPolicyBasic256Sha256='B256')
    try:
        session = tool.AsyncuaMatrixSession(Client())
        if asyncio.run(session.channel_namespace()) != CHANNEL_NS:
            failures.append('the channel namespace must be found by its URI')
        if asyncio.run(session.endpoint_modes()) != ['None_', 'SignAndEncrypt']:
            failures.append('endpoint_modes must report an open endpoint')
        if asyncio.run(session.browse()) != (['ns=1;s=Device.Channels.M'], [VALUE_NODE]):
            failures.append('browse must reach the channel namespace and skip namespace 0')

        seen = []

        async def connect(options):
            seen.append(options)
            await rotate_identity.configure_client_security(Client(), options)
            return Client()

        original, rotate_identity.connect_client = rotate_identity.connect_client, connect
        original_options, policy.session_options = policy.session_options, \
            lambda args, username, password: argparse.Namespace(**{**vars(args), 'username': username,
                                                                   'password': password})
        args = argparse.Namespace(client_cert='c.der', client_key='c.pem', server_cert='s.der',
                                  no_auto_client_cert=True, security_policy='Basic256Sha256',
                                  security_mode='SignAndEncrypt')
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                asyncio.run(tool.AsyncuaMatrixSession.open_anonymous(args))
                if calls != [('B256', 3)] or seen[-1].username is not None:
                    failures.append(f'the anonymous session must use the secure channel: {calls}')
                calls.clear()
                asyncio.run(tool.AsyncuaMatrixSession.open_unsecured(args))
                if calls:
                    failures.append('the open-channel probe must not configure security')
        finally:
            rotate_identity.connect_client, policy.session_options = original, original_options
    finally:
        rotate_identity.ua, rotate_identity.security_policies = saved
    header = (HERE.parents[1] / 'opcua_model/src/opcua_model_internal.h').read_text(encoding='utf-8')
    if f'#define MODEL_CHANNEL_NAMESPACE_URI "{tool.CHANNEL_NAMESPACE_URI}"' not in header:
        failures.append('CHANNEL_NAMESPACE_URI differs from the firmware')
    return failures


def main():
    failures = real_session_checks()
    os.environ['OPCUA_ADMIN_PASSWORD'] = PASSWORD
    with tempfile.TemporaryDirectory() as tmp:
        report = Path(tmp) / 'r.json'
        base = ['opc.tcp://fake:4840', '--server-cert', 's.der', '--client-cert', 'c.der', '--client-key', 'c.pem',
                '--test-state', '--report', str(report)]
        writable = base + ['--writable-channel', 'do-1']
        for argv, defects in ((base, ()), (base, ('anonymous_refused',)), (writable, ('channel_writable',))):
            code, out = run(argv, defects)
            data = json.loads(report.read_text(encoding='utf-8'))
            bad = [c['check'] for c in data['checks'] if not c['ok']]
            if code or bad:
                failures.append(f'compliant device {defects}: exit {code}, failed {bad}')
            if FakeDevice.users:
                failures.append(f'compliant device {defects}: bench users left {sorted(FakeDevice.users)}')
            print(f'compliant {defects}: exit {code}, {len(data["checks"])} checks')
        for defect in ('viewer_executes_service', 'viewer_writes', 'variable_lost_write', 'variable_gained_write', 'unlisted_method', 'missing_method',
                       'calls_ungated', 'anonymous_timeout', 'viewer_reads_fail', 'anonymous_channel_refused',
                       'anonymous_is_operator', 'open_channel', 'open_channel_timeout', 'open_endpoint', 'channel_writable'):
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
        if run(writable)[0] == 0:
            failures.append('a channel expected writable but read-only on the device was not detected')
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
    if len(WRITABLE) != 12 or set(WRITABLE.values()) != {'Operator'}:
        failures.append(f'writable inventory: {len(WRITABLE)} entries')
    expected = tool.expected_writable(DOCUMENT, ('A', 'B', 'C'), ('do-1',), CHANNEL_NS)
    if len(expected) != 15 or VALUE_NODE not in expected:
        failures.append('expected_writable must add two nodes per channel and the generic Value of writable channels')
    if tool.write_role('ns=1;s=Device.Channels.X.Value') != 'Operator' or \
            tool.write_role('ns=1;s=Device.Configuration.ValueX') != 'Admin':
        failures.append('write_role must match the last NodeId segment exactly')

    for failure in failures:
        print('FAIL:', failure)
    print('test_verify_access_matrix:', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
