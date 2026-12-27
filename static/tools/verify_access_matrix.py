#!/usr/bin/env python3
"""Check a live device against the v0.6.1 access matrix (docs/security-permissions.md).

The method matrix is read from the document's "Custom method matrix" table.
The tool browses the device's own namespaces (all but namespace 0) and, for an
anonymous session and for one session per role (Viewer, Operator, Service
as temporary v061-bench-* users, Admin), reads:

  * UserExecutable of every custom method: it must be true exactly for the
    roles at or above the method's minimum role;
  * UserAccessLevel of every writable custom variable: the write bit must be
    set exactly for Operator and above on the Operator-writable kinds of the
    "Writable variable matrix", and only for Admin on every other one.

It also checks that every method on the device has a matrix entry and every
matrix entry exists on the device, and that the writable variables are exactly
the documented "Writable variable inventory" for the device's channels
(--channel, --writable-channel): a variable that lost its write bit fails as
well as one that gained it. The writable Value of a channel lives in the
channel namespace, found by its URI, under a NodeId made from the channel ID.

The anonymous session uses the same Basic256Sha256/SignAndEncrypt channel and
client certificate as the others; only its user token differs. Separately, the
device must offer no endpoint without encryption and refuse an open channel.
Run it outside the commissioning window, which opens such an endpoint.

Coverage: the attributes are read for every method and writable variable; an
operation is attempted only for a few of them. The report states both counts.
The operation probes test the gate itself with calls and
writes that change nothing even if a device wrongly accepted them: a
read-only Service method from Viewer, Operator and anonymous sessions,
ExitCommissioningMode from Service (a closed window stays closed), and
AssetId rewritten with its current value from Viewer and anonymous sessions.

Not covered: namespace-0 methods (test_v061_authorization.py) and the
mutation block while an OTA image is unconfirmed (test_ota_boot_window.py;
the state needs an OTA activation).

The Admin password comes from OPCUA_ADMIN_PASSWORD or a prompt; bench user
passwords are random.  None reaches output or the report.  The run creates
and deletes bench users, so it refuses to run without --test-state.  Exit
status: 0 when every check passes, 1 otherwise.
"""
from __future__ import annotations

import argparse
import asyncio
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rotate_identity  # noqa: E402
import verify_security_policy as policy  # noqa: E402

ROOT_NODE = 'ns=1;s=Device'
CHANNEL_NAMESPACE_URI = 'urn:maronari:rp2-industrial-opcua:channel-model'  # MODEL_CHANNEL_NAMESPACE_URI
MATRIX_DOC = Path(__file__).resolve().parents[2] / 'docs' / 'security-permissions.md'
ROLES = ('Anonymous', 'Viewer', 'Operator', 'Service', 'Admin')
RANK = {name: index for index, name in enumerate(ROLES)}
# model_required_role_for_write_kind(): the Operator-writable kinds, by the
# last NodeId segment the address space gives them.
OPERATOR_WRITABLE = frozenset(('Value', 'AssetId', 'UpdatePeriodMs', 'HistoryIntervalMs', 'TimeZoneOffsetMinutes',
                               'SamplingPeriodMs', 'PublishPeriodMs', 'TempOffset', 'TempScale', 'HighAlarm',
                               'HighHighAlarm'))
WRITE_BIT = 0x02
DEFAULT_CHANNELS = ('Temperature1', 'GpioOutput1')  # reference board, factory configuration
PROBE_READ_METHOD = ('ns=1;s=Device.Maintenance.Configuration', 'ns=1;s=Device.Maintenance.GetConfigState')
PROBE_ADMIN_METHOD = (policy.COMMISSIONING_OBJECT, policy.METHOD_EXIT_COMMISSIONING)
PROBE_WRITE_NODE = 'ns=1;s=Device.Identification.AssetId'
DENIED = ('BadUserAccessDenied', 'BadNotWritable', 'BadSecurityModeInsufficient', 'BadNotExecutable')
# ActivateSession refusals of the anonymous token. BadSecurityPolicyRejected is
# not one: it refuses the channel and says nothing about the token.
ANONYMOUS_REFUSED = ('BadIdentityTokenRejected', 'BadIdentityTokenInvalid', 'BadUserAccessDenied')
OPEN_CHANNEL_REFUSED = ('BadSecurityPolicyRejected', 'BadSecurityModeRejected', 'BadSecurityModeInsufficient')


class ToolError(policy.ToolError):
    pass


def parse_matrix(text):
    """{'ns=1;s=<id>': 'Operator'|'Service'|'Admin'} from the custom method matrix table."""
    section = text.split('## Custom method matrix', 1)
    if len(section) != 2:
        raise ToolError('security-permissions.md has no "Custom method matrix" section')
    matrix = {}
    for line in section[1].split('\n## ', 1)[0].splitlines():
        cells = [cell.strip() for cell in line.strip().strip('|').split('|')]
        if len(cells) != 2 or cells[0] not in ('Operator', 'Service', 'Admin'):
            continue
        for node in re.findall(r'`([^`]+)`', cells[1]):
            key = 'ns=1;s=' + node
            if key in matrix:
                raise ToolError(f'{node} appears twice in the matrix')
            matrix[key] = cells[0]
    if not matrix:
        raise ToolError('the custom method matrix is empty')
    return matrix


def parse_writable_inventory(text):
    """(fixed writable NodeIds, per-channel writable suffixes) from the writable variable inventory table."""
    section = text.split('### Writable variable inventory', 1)
    if len(section) != 2:
        raise ToolError('security-permissions.md has no "Writable variable inventory" section')
    rows = {}
    for line in section[1].split('\n## ', 1)[0].splitlines():
        cells = [cell.strip() for cell in line.strip().strip('|').split('|')]
        if len(cells) == 2 and cells[0] in ('Fixed', 'Every channel'):
            rows[cells[0]] = re.findall(r'`([^`]+)`', cells[1])
    if not rows.get('Fixed') or not rows.get('Every channel'):
        raise ToolError('the writable variable inventory needs a Fixed and an Every channel row')
    return ['ns=1;s=' + node for node in rows['Fixed']], rows['Every channel']


def channel_value_node(channel_id, namespace):
    """NodeId of a channel's generic Value, as model_build_channel_node_id() makes it."""
    return f'ns={namespace};s=Device.Channels.c_{channel_id.encode("utf-8").hex().upper()}.Value'


def expected_writable(text, channels, writable_channel_ids, namespace):
    fixed, suffixes = parse_writable_inventory(text)
    expected = set(fixed)
    expected.update(f'ns=1;s=Device.Channels.{name}.{suffix}' for name in channels for suffix in suffixes)
    expected.update(channel_value_node(channel_id, namespace) for channel_id in writable_channel_ids)
    return expected


def write_role(node_id):
    return 'Operator' if node_id.rsplit('.', 1)[-1] in OPERATOR_WRITABLE else 'Admin'


class AsyncuaMatrixSession(policy.AsyncuaSession):
    """Adds browsing, attribute reads and a write to the policy tool's session."""

    @classmethod
    async def open_anonymous(cls, args):
        """Anonymous user token on the secure channel."""
        options = policy.session_options(args, None, None)
        options.secure_anonymous = True
        return await cls._connect(options)

    @classmethod
    async def open_unsecured(cls, args):
        """Anonymous session on an open channel (SecurityPolicy None)."""
        return await cls._connect(policy.session_options(args, None, None))

    @classmethod
    async def _connect(cls, options):
        try:
            client = await rotate_identity.connect_client(options)
        except Exception as exc:
            raise policy.StatusError(policy.status_name_of(exc) or type(exc).__name__) from None
        return cls(client)

    async def channel_namespace(self):
        namespaces = await self._client.get_namespace_array()
        if CHANNEL_NAMESPACE_URI not in namespaces:
            raise ToolError(f'the device has no namespace {CHANNEL_NAMESPACE_URI}')
        return namespaces.index(CHANNEL_NAMESPACE_URI)

    async def endpoint_modes(self):
        """Security mode names of every endpoint the device offers."""
        return sorted(rotate_identity.ua.MessageSecurityMode(endpoint.SecurityMode).name
                      for endpoint in await self._client.get_endpoints())

    async def browse(self, root=ROOT_NODE, limit=5000):
        """(method NodeIds, variable NodeIds) under root, objects descended, namespace 0 left out."""
        ua = rotate_identity.ua
        methods, variables, seen, queue = set(), set(), {root}, [root]
        while queue:
            node_id = queue.pop()
            for ref in await self._client.get_node(node_id).get_children_descriptions():
                child = ref.NodeId.to_string()
                if ref.NodeId.NamespaceIndex == 0 or child in seen:
                    continue
                seen.add(child)
                if len(seen) > limit:
                    raise ToolError(f'more than {limit} nodes under {root}')
                if ref.NodeClass == ua.NodeClass.Method:
                    methods.add(child)
                elif ref.NodeClass == ua.NodeClass.Variable:
                    variables.add(child)
                    queue.append(child)
                elif ref.NodeClass == ua.NodeClass.Object:
                    queue.append(child)
        return sorted(methods), sorted(variables)

    async def read_attribute(self, node_ids, attribute):
        """{node_id: value or None} for one attribute of many nodes, in one request each 100."""
        ua = rotate_identity.ua
        attribute_id = {'UserExecutable': ua.AttributeIds.UserExecutable, 'AccessLevel': ua.AttributeIds.AccessLevel,
                        'UserAccessLevel': ua.AttributeIds.UserAccessLevel}[attribute]
        values = {}
        for start in range(0, len(node_ids), 100):
            chunk = node_ids[start:start + 100]
            params = ua.ReadParameters()
            for node_id in chunk:
                item = ua.ReadValueId()
                item.NodeId = ua.NodeId.from_string(node_id)
                item.AttributeId = attribute_id
                params.NodesToRead.append(item)
            results = await self._client.uaclient.read(params)
            for node_id, result in zip(chunk, results):
                values[node_id] = result.Value.Value if result.StatusCode.is_good() and result.Value else None
        return values

    async def rewrite_value(self, node_id):
        """Writes the node's current value back; StatusError on refusal."""
        node = self._client.get_node(node_id)
        try:
            value = await node.read_data_value()
            await node.write_value(rotate_identity.ua.DataValue(value.Value))
        except Exception as exc:
            name = policy.status_name_of(exc)
            if name is None:
                raise
            raise policy.StatusError(name) from None


SESSION = AsyncuaMatrixSession  # replaced by the host test with a fake device


async def open_role(args, role, users, admin_password, passwords):
    if role == 'Anonymous':
        return await SESSION.open_anonymous(args)
    if role == 'Admin':
        return await SESSION.open(args, args.admin_user, admin_password)
    return await SESSION.open(args, policy.BENCH_PREFIX + role.lower(), passwords[role])


def check_readable(report, name, values):
    """Fails the check when an attribute read failed: an unreadable value is no evidence of a refusal."""
    unreadable = sorted(node for node, value in values.items() if value is None)
    return report.check(name, not unreadable, f'{len(values)} read; unreadable: {unreadable[:8]}'
                        + (' ...' if len(unreadable) > 8 else ''))


def compare_methods(report, role, matrix, executable):
    rank = RANK[role]
    check_readable(report, f'{role}: UserExecutable readable', executable)
    wrong = sorted(node for node, minimum in matrix.items()
                   if executable.get(node) is not None and bool(executable[node]) != (rank >= RANK[minimum]))
    report.check(f'{role}: UserExecutable matches the matrix', not wrong,
                 f'{len(executable)} methods; wrong: {wrong[:8]}' + (' ...' if len(wrong) > 8 else ''))


def compare_writes(report, role, writable, user_access):
    rank = RANK[role]
    check_readable(report, f'{role}: UserAccessLevel readable', {node: user_access.get(node) for node in writable})
    wrong = sorted(node for node in writable if user_access.get(node) is not None
                   and bool(user_access[node] & WRITE_BIT) != (rank >= RANK[write_role(node)]))
    report.check(f'{role}: UserAccessLevel write bit matches the matrix', not wrong,
                 f'{len(writable)} writable nodes; wrong: {wrong[:8]}')


async def expect_denied(report, name, coroutine):
    report.operation_probes = getattr(report, 'operation_probes', 0) + 1
    try:
        result = await coroutine
        report.check(name, False, f'accepted ({result!r})')
    except policy.StatusError as exc:
        report.check(name, exc.name in DENIED, f'status {exc.name}')


async def run_matrix(args, report, admin_password):
    document = Path(args.matrix).read_text(encoding='utf-8')
    matrix = parse_matrix(document)
    channels = args.channel or DEFAULT_CHANNELS
    report.check('matrix parsed', True, f"{len(matrix)} methods from {Path(args.matrix).name}: "
                 + ', '.join(f'{r} {sum(v == r for v in matrix.values())}' for r in ('Operator', 'Service', 'Admin')))
    users = policy.BenchUsers(report)
    passwords = {role: report.secret(policy.bench_password()) for role in ('Viewer', 'Operator', 'Service')}
    admin, status = await policy.try_login(args, args.admin_user, admin_password)
    if not report.check('admin login', admin is not None, status if admin is None else 'accepted'):
        return
    try:
        expected = expected_writable(document, channels, args.writable_channel, await admin.channel_namespace())
        modes = await admin.endpoint_modes()
        report.check('only encrypted endpoints offered', bool(modes) and set(modes) == {'SignAndEncrypt'},
                     ', '.join(modes) or 'none')
        methods, variables = await admin.browse()
        unlisted = [node for node in methods if node not in matrix]
        absent = [node for node in matrix if node not in methods]
        report.check('every device method has a matrix entry', not unlisted, f'{len(methods)} methods; '
                     f'unlisted: {unlisted[:8]}')
        report.check('every matrix entry exists on the device', not absent, f'absent: {absent[:8]}')
        access = await admin.read_attribute(variables, 'AccessLevel')
        check_readable(report, 'AccessLevel readable', access)
        found = {node for node, level in access.items() if (level or 0) & WRITE_BIT}
        report.check('writable variables match the inventory', found == expected,
                     f'{len(found)} on the device, {len(expected)} expected; '
                     f'missing: {sorted(expected - found)[:8]}; unexpected: {sorted(found - expected)[:8]}')
        # Both sides, so a node missing on one of them still gets its role check.
        writable = sorted((expected & set(variables)) | found)
        for role in ('Viewer', 'Operator', 'Service'):
            _, added = await users.add(admin, role.lower(), passwords[role], role)
            report.check(f'bench {role} user created', added)
    except BaseException:
        await admin.close()
        await users.cleanup(args, admin_password)
        raise
    await admin.close()
    try:
        await check_open_channel(args, report)
        await check_roles(args, report, users, admin_password, passwords, matrix, methods, writable)
        probes = getattr(report, 'operation_probes', 0)
        report.check('coverage', probes > 0, f'UserExecutable of {len(methods)} methods and UserAccessLevel of '
                     f'{len(writable)} variables read per session; operations attempted: {probes} '
                     '(all other rights are shown by attributes only)')
    finally:
        await users.cleanup(args, admin_password)


async def check_open_channel(args, report):
    try:
        session = await SESSION.open_unsecured(args)
    except policy.StatusError as exc:
        report.check('open channel refused', exc.name in OPEN_CHANNEL_REFUSED, f'status {exc.name}')
        return
    await session.close()
    report.check('open channel refused', False, 'accepted')


async def check_roles(args, report, users, admin_password, passwords, matrix, methods, writable):
    present = [node for node in matrix if node in methods]
    for role in ROLES:
        try:
            session = await open_role(args, role, users, admin_password, passwords)
        except policy.StatusError as exc:
            # An anonymous identity refused by the server executes nothing: that
            # satisfies the matrix.  A transport failure proves nothing.
            report.check(f'{role}: session', role == 'Anonymous' and exc.name in ANONYMOUS_REFUSED,
                         f'refused with {exc.name}')
            continue
        try:
            report.check(f'{role}: session', True, 'accepted')
            compare_methods(report, role, matrix, await session.read_attribute(present, 'UserExecutable'))
            compare_writes(report, role, writable, await session.read_attribute(writable, 'UserAccessLevel'))
            if role in ('Anonymous', 'Viewer', 'Operator'):
                await expect_denied(report, f'{role}: GetConfigState (Service) refused',
                                    session.call(*PROBE_READ_METHOD))
            if role == 'Service':
                await expect_denied(report, 'Service: ExitCommissioningMode (Admin) refused',
                                    session.call(*PROBE_ADMIN_METHOD))
            if role in ('Anonymous', 'Viewer') and PROBE_WRITE_NODE in writable:
                await expect_denied(report, f'{role}: AssetId write refused', session.rewrite_value(PROBE_WRITE_NODE))
        finally:
            await session.close()


def parse_args(argv=None):
    common = rotate_identity.build_common_parser()
    for action in common._actions:
        if action.dest in ('username', 'password'):
            action.help = argparse.SUPPRESS
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0], parents=[common])
    parser.add_argument('--admin-user', default=policy.FACTORY_USERNAME)
    parser.add_argument('--matrix', default=str(MATRIX_DOC), help='Path of security-permissions.md')
    parser.add_argument('--channel', action='append', default=[],
                        help=f'Channel name on the device, repeatable; default: {", ".join(DEFAULT_CHANNELS)}')
    parser.add_argument('--writable-channel', action='append', default=[],
                        help='Stable ID (not name) of a channel whose Value is configured writable, '
                             'repeatable; default: none')
    parser.add_argument('--report', help='Also write the JSON report to this path')
    parser.add_argument('--test-state', action='store_true',
                        help='Required: confirms bench users may be created and deleted')
    args = parser.parse_args(argv)
    if not (args.server_cert and args.client_cert and args.client_key):
        parser.error('needs --server-cert, --client-cert and --client-key')
    if not args.test_state:
        parser.error('the run creates and deletes bench users: confirm a disposable test state with --test-state')
    return args


def main(argv=None):
    args = parse_args(argv)
    policy.SESSION = SESSION  # BenchUsers.cleanup logs in through the policy tool
    report = policy.Report('access-matrix')
    try:
        admin_password = report.secret(policy.secret_from_env('OPCUA_ADMIN_PASSWORD',
                                                              f'Password for {args.admin_user}: '))
        asyncio.run(run_matrix(args, report, admin_password))
    except policy.StatusError as exc:
        report.check('run', False, f'status {exc.name}')
    except policy.ToolError as exc:
        report.check('run', False, str(exc))
    except Exception as exc:  # type only: exception text may quote arguments or secrets
        report.check('run', False, f'{type(exc).__name__} (message not reported)')
    passed, text = report.render()
    if args.report:
        Path(args.report).write_text(text + '\n', encoding='utf-8')
    print(text)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
