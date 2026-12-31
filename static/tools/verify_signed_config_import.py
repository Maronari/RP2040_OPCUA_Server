#!/usr/bin/env python3
"""Bench verification of v0.6.1 signed configuration import on a device.

Design: docs/releases/v0.6.1-signed-config-design.md.  One run:

1. exports the configuration and checks that the export is secret-free;
2. uploads eleven malformed, mis-signed, mis-targeted or unsigned packages
   and expects each rejection result before any sequence floor advance.
   Every rejected package is also sent to ApplyImportedConfig, which must
   refuse it, and the export must be unchanged afterwards;
3. applies sequence N (the export with a changed assetId) and checks that
   the export shows exactly that change, then expects REPLAYED for N
   re-uploaded and for N re-signed over the original document;
4. applies sequence N+1 (the original document), reboots, checks from the
   device uptime that it really restarted, and expects the original export
   and REPLAYED for N and N+1 after the reboot.

The device must have been built with the public key of --signer-key
(CONFIG_SIGNING_POLICY) under --key-id.  N must be above the device floor;
the run leaves the floor at N+1 and the original configuration in place.
A run stopped between the two applies leaves the changed assetId in place:
restore it (stage_config.py, or sign_config.py with a higher sequence)
before the next run, which takes the exported document as the original.
It changes device state, so it refuses to run without --test-state.

The admin password comes from OPCUA_ADMIN_PASSWORD or a prompt.  The
signing key comes from --signer-key or CONFIG_SIGNING_PRIVATE_KEY_PEM; the
rogue key is generated in memory.  Neither key, nor the password, reaches
output or the report.  Exit status: 0 when every check passes, 1 otherwise.
"""
from __future__ import annotations

import argparse
import asyncio
import copy
import datetime
import json
import sys
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rotate_identity  # noqa: E402  (connection helpers)
import sign_config  # noqa: E402  (RP2CFG01 package builder)
import stage_config  # noqa: E402  (canonical JSON, method NodeIds)
import verify_security_policy as policy  # noqa: E402  (Report, session options, secrets)

PACKAGE_SCHEMA = stage_config.CONFIG_PACKAGE_IMPORT_SCHEMA_VERSION
CHUNK_BYTES = 4096
SECRET_WORDS = ('password', 'passwd', 'secret', 'private', 'salt', 'hash', 'token', 'credential', 'pem')
PUBLIC_KEYS = ('.device.gitHash',)  # public firmware build id
HEX_BLOB_CHARS = 64
OFFSET_SEQUENCE = 32  # sign_config.build_signed_header: little-endian u32
OFFSET_SIGNATURE_S = 256


class AsyncuaConfigDevice:
    """Configuration methods over one fresh session per operation (the only network code).

    ApplyImportedConfig rebuilds the server and closes the session, so no
    operation reuses a session.
    """

    def __init__(self, args, password):
        self._options = policy.session_options(args, args.admin_user, password)
        stage_config.load_asyncua()

    async def _session(self, attempts=1, delay_s=5.0):
        last = None
        for attempt in range(attempts):
            try:
                return await rotate_identity.connect_client(self._options)
            except Exception as exc:  # the device may be restarting
                last = exc
                if attempt + 1 < attempts:
                    await asyncio.sleep(delay_s)
        raise policy.StatusError(policy.status_name_of(last) or type(last).__name__)

    @staticmethod
    async def _close(client):
        try:
            await client.disconnect()
        except Exception:
            pass

    async def export(self, attempts=1):
        client = await self._session(attempts)
        try:
            node = client.get_node(stage_config.CONFIGURATION_NODE_ID)
            return await stage_config.call_string_method(node, stage_config.METHOD_EXPORT_CONFIG)
        finally:
            await self._close(client)

    async def boot(self, attempts=1):
        """Device start on this host's monotonic clock; a server restart keeps it, a reboot moves it."""
        client = await self._session(attempts)
        try:
            uptime = await client.get_node(policy.UPTIME_NODE).read_value()
            return time.monotonic() - float(uptime)
        finally:
            await self._close(client)

    async def upload(self, blob, schema, apply=False):
        """Begin, write, validate (timed), then apply: (report, validate_s, applied).

        A valid package is applied only with @p apply and aborted otherwise.
        An invalid one is always sent to Apply too, because a client may skip
        Validate; applied is then the device's answer to that call.
        """
        ua = stage_config.ua
        client = await self._session()
        applied = None
        try:
            node = client.get_node(stage_config.CONFIGURATION_NODE_ID)
            begun = await stage_config.call_bool_method(
                node, stage_config.METHOD_BEGIN_CONFIG_IMPORT, ua.Variant(len(blob), ua.VariantType.UInt32),
                ua.Variant(zlib.crc32(blob) & 0xFFFFFFFF, ua.VariantType.UInt32),
                ua.Variant(schema, ua.VariantType.UInt32))
            if not begun:
                return {'result': 'BEGIN_REJECTED'}, 0.0, None
            for offset in range(0, len(blob), CHUNK_BYTES):
                if not await stage_config.call_bool_method(
                        node, stage_config.METHOD_WRITE_CONFIG_CHUNK,
                        ua.Variant(blob[offset:offset + CHUNK_BYTES], ua.VariantType.ByteString)):
                    await stage_config.call_bool_method(node, stage_config.METHOD_ABORT_CONFIG_IMPORT)
                    return {'result': f'WRITE_REJECTED@{offset}'}, 0.0, None
            started = time.monotonic()
            report = await stage_config.validate_imported_config(node)
            validate_s = time.monotonic() - started
            if apply and report.get('valid'):
                started = time.monotonic()
                try:
                    applied = await stage_config.call_bool_method(node, stage_config.METHOD_APPLY_IMPORTED_CONFIG)
                except Exception as exc:  # the rebuild may drop the reply after a successful apply
                    applied = policy.status_name_of(exc) or type(exc).__name__
                report['apply_s'] = round(time.monotonic() - started, 2)
            else:
                if not report.get('valid'):
                    try:
                        applied = await stage_config.call_bool_method(node, stage_config.METHOD_APPLY_IMPORTED_CONFIG)
                    except Exception as exc:
                        applied = policy.status_name_of(exc) or type(exc).__name__
                await stage_config.call_bool_method(node, stage_config.METHOD_ABORT_CONFIG_IMPORT)
            return report, validate_s, applied
        except Exception:
            # Do not leave a staged import behind: the next Begin would be refused.
            if applied is None:
                try:
                    await stage_config.call_bool_method(node, stage_config.METHOD_ABORT_CONFIG_IMPORT)
                except Exception:
                    pass
            raise
        finally:
            await self._close(client)

    async def reboot(self):
        client = await self._session(attempts=8)
        try:
            node = client.get_node(stage_config.SYSTEM_NODE_ID)
            return await stage_config.call_bool_method(node, stage_config.METHOD_REBOOT)
        except Exception as exc:  # the reboot may drop the reply
            return policy.status_name_of(exc) or type(exc).__name__
        finally:
            await self._close(client)


DEVICE = AsyncuaConfigDevice  # replaced by the host test with a fake device


def canonical(document):
    return stage_config.serialize_canonical_document(stage_config.canonicalize_config_document(document)).encode('utf-8')


def secret_scan(raw, document, password):
    """(suspicious key paths, password present, long hex token present, distinct key paths)."""
    keys = []

    def walk(node, path):
        if isinstance(node, dict):
            for key, value in node.items():
                keys.append(f'{path}.{key}')
                walk(value, f'{path}.{key}')
        elif isinstance(node, list):
            for index, value in enumerate(node):
                walk(value, f'{path}[{index}]')

    walk(document, '')
    suspicious = sorted({key for key in keys
                         if any(word in key.lower() for word in SECRET_WORDS) and key not in PUBLIC_KEYS})
    leaked = bool(password) and (password in raw or password.encode().hex() in raw.lower())
    tokens = raw.replace('"', ' ').replace(',', ' ').replace(':', ' ').split()
    long_hex = any(len(token) >= HEX_BLOB_CHARS and all(c in '0123456789abcdefABCDEF' for c in token)
                   for token in tokens)
    return suspicious, leaked, long_hex, len({key.split('[')[0] for key in keys})


class Packages:
    """Signed packages for one device target; the rogue key never leaves memory."""

    def __init__(self, signer, key_id, target, hardware_profile):
        from cryptography.hazmat.primitives.asymmetric import ec

        self.signer = signer
        self.rogue = ec.generate_private_key(ec.SECP256R1())
        self.key_id = key_id
        self.target = target
        self.hardware_profile = hardware_profile

    def build(self, document, sequence, *, key=None, key_id=None, target=None, hardware_profile=None):
        return sign_config.build_package(
            canonical(document), key or self.signer, key_id=self.key_id if key_id is None else key_id,
            sequence=sequence, payload_schema_version=int(document['schemaVersion']),
            target_device=target or self.target, hardware_profile=hardware_profile or self.hardware_profile)


def flip(blob, offset, mask):
    data = bytearray(blob)
    data[offset] ^= mask
    return bytes(data)


def high_s(blob):
    """The same signature with s replaced by n - s (rejected: the format requires low-S)."""
    data = bytearray(blob)
    s = int.from_bytes(data[OFFSET_SIGNATURE_S:OFFSET_SIGNATURE_S + 32], 'big')
    data[OFFSET_SIGNATURE_S:OFFSET_SIGNATURE_S + 32] = (sign_config.P256_ORDER - s).to_bytes(32, 'big')
    return bytes(data)


def rejection_cases(packages, original, changed, sequence):
    """(name, blob, upload schema, accepted results) before any floor advance."""
    good = packages.build(changed, sequence)
    unsigned_schema = int(original['schemaVersion'])
    credentials = copy.deepcopy(changed)
    credentials['mqtt']['brokerUrl'] = 'mqtt://bench:notasecret@192.0.2.1:1883'
    return [
        ('unsigned-json', canonical(changed), unsigned_schema, {'UNSIGNED_REJECTED'}),
        ('unknown-key-id', packages.build(changed, sequence, key_id=packages.key_id + 1), PACKAGE_SCHEMA,
         {'UNKNOWN_KEY'}),
        ('rogue-signer', packages.build(changed, sequence, key=packages.rogue), PACKAGE_SCHEMA,
         {'SIGNATURE_INVALID'}),
        ('payload-tampered', flip(good, len(good) - 5, 0x01), PACKAGE_SCHEMA,
         {'PAYLOAD_HASH_MISMATCH', 'PACKAGE_INVALID'}),
        # Raises the signed sequence after signing: N -> N ^ 4.
        ('header-tampered', flip(good, OFFSET_SEQUENCE, 0x04), PACKAGE_SCHEMA, {'SIGNATURE_INVALID'}),
        ('high-s', high_s(good), PACKAGE_SCHEMA, {'PACKAGE_INVALID', 'SIGNATURE_INVALID'}),
        ('truncated', good[:-16], PACKAGE_SCHEMA, {'PACKAGE_INVALID'}),
        ('wrong-target', packages.build(changed, sequence, target='urn:rp2-opcua:not-this-device'), PACKAGE_SCHEMA,
         {'WRONG_TARGET'}),
        ('wrong-hw-profile', packages.build(changed, sequence, hardware_profile='other_board_rev9'), PACKAGE_SCHEMA,
         {'INCOMPATIBLE_PROFILE'}),
        ('credentials-in-url', packages.build(credentials, sequence), PACKAGE_SCHEMA, {'CREDENTIALS_IN_URL'}),
        ('package-as-unsigned-schema', good, unsigned_schema,
         {'INVALID_JSON', 'UNSIGNED_REJECTED', 'PACKAGE_INVALID'}),
    ]


async def expect_reject(report, device, name, blob, schema, accepted):
    result, validate_s, applied = await device.upload(blob, schema)
    outcome = result.get('result')
    return report.check(f'reject {name}', not result.get('valid') and outcome in accepted and applied is False,
                        f'result={outcome} expected one of {sorted(accepted)} apply={applied} '
                        f'validate={validate_s:.2f} s')


async def expect_unchanged(report, device, name, expected):
    document = export_document(report, name, await device.export(attempts=12))
    return document is not None and report.check(name, canonical(document) == canonical(expected),
                                                 f"assetId={document['device'].get('assetId')!r}")


def export_document(report, name, raw):
    try:
        return json.loads(raw)
    except ValueError:
        report.check(name, False, 'export is not JSON')
        return None


async def run(args, report, device, packages, password):
    raw0 = await device.export()
    original = export_document(report, 'export', raw0)
    if original is None:
        return
    target = original['device']['productInstanceUri']
    if packages.target is None:
        packages.target = target
    report.check('export', True, f"{len(raw0)} B, target {target}, schemaVersion {original['schemaVersion']}")
    suspicious, leaked, long_hex, distinct = secret_scan(raw0, original, password)
    report.check('export has no secret-like keys', not suspicious, f'{distinct} key paths; suspicious={suspicious}')
    report.check('export does not contain the admin password', not leaked, 'raw and hex searched')
    report.check('export has no long hex blobs', not long_hex, f'tokens of {HEX_BLOB_CHARS}+ hex characters')
    broker = original.get('mqtt', {}).get('brokerUrl', '')
    report.check('export broker URL has no user info', '@' not in broker, repr(broker))

    first, second = args.sequence, args.sequence + 1
    changed = copy.deepcopy(original)
    changed['device']['assetId'] = 'v061-cfg-' + datetime.datetime.now().strftime('%H%M%S')
    for name, blob, schema, accepted in rejection_cases(packages, original, changed, first):
        await expect_reject(report, device, name, blob, schema, accepted)
    if not await expect_unchanged(report, device, 'export unchanged by the rejected packages', original):
        return

    package_first = packages.build(changed, first)
    result, validate_s, applied = await device.upload(package_first, PACKAGE_SCHEMA, apply=True)
    report.check(f'sequence {first} validated', result.get('valid') is True,
                 f"result={result.get('result')} validate={validate_s:.2f} s")
    if not report.check(f'sequence {first} applied', applied is True,
                        f"applied={applied} apply={result.get('apply_s')} s"):
        return
    raw1 = await device.export(attempts=12)
    exported = export_document(report, f'export after sequence {first}', raw1)
    if exported is None:
        return
    report.check(f'export after sequence {first} = original + assetId', canonical(exported) == canonical(changed),
                 f"assetId={exported['device'].get('assetId')!r}")
    await expect_reject(report, device, f'replay of sequence {first}', package_first, PACKAGE_SCHEMA, {'REPLAYED'})
    await expect_reject(report, device, f'sequence {first} re-signed over the original',
                        packages.build(original, first), PACKAGE_SCHEMA, {'REPLAYED'})
    await expect_unchanged(report, device, 'export unchanged by the replays', changed)

    package_second = packages.build(original, second)
    result, validate_s, applied = await device.upload(package_second, PACKAGE_SCHEMA, apply=True)
    if not report.check(f'sequence {second} (original document) applied', applied is True,
                        f"result={result.get('result')} validate={validate_s:.2f} s apply={result.get('apply_s')} s"):
        return
    baseline = await device.boot(attempts=12)
    rebooted = await device.reboot()
    report.check('reboot requested', rebooted is True, str(rebooted))
    await asyncio.sleep(args.reboot_wait)
    boot = await device.boot(attempts=24)
    if not report.check('device restarted', boot > baseline + policy.BOOT_TOLERANCE_S,
                        policy.boot_detail(boot, baseline)):
        return
    raw2 = await device.export(attempts=24)
    after = export_document(report, 'export after reboot', raw2)
    if after is None:
        return
    report.check('export after reboot = original', canonical(after) == canonical(original),
                 f"assetId={after['device'].get('assetId')!r}")
    await expect_reject(report, device, f'replay of sequence {second} after reboot', package_second,
                        PACKAGE_SCHEMA, {'REPLAYED'})
    await expect_reject(report, device, f'replay of sequence {first} after reboot', package_first,
                        PACKAGE_SCHEMA, {'REPLAYED'})
    await expect_unchanged(report, device, 'export unchanged by the replays after reboot', original)


def sequence_value(text):
    value = int(text, 0)
    if not 0 < value < 0xFFFFFFFF:
        raise argparse.ArgumentTypeError('must be 1..4294967294 (the run uses N and N+1)')
    return value


def parse_args(argv=None):
    common = rotate_identity.build_common_parser()
    for action in common._actions:
        if action.dest in ('username', 'password'):
            action.help = argparse.SUPPRESS
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0], parents=[common])
    parser.add_argument('--admin-user', default=policy.FACTORY_USERNAME)
    parser.add_argument('--signer-key', help='Unencrypted P-256 PEM; default: $' + sign_config.DEFAULT_KEY_ENV)
    parser.add_argument('--key-id', type=sequence_value, default=1, help='Key id of --signer-key in the device policy')
    parser.add_argument('--sequence', type=sequence_value, required=True,
                        help='N: above the device floor; the run applies N and N+1')
    parser.add_argument('--hardware-profile', default=sign_config.DEFAULT_HARDWARE_PROFILE)
    parser.add_argument('--target-device', help='Default: the exported device.productInstanceUri')
    parser.add_argument('--reboot-wait', type=policy.bounded(0, 300, low_inclusive=True), default=25.0,
                        help='Seconds before the first export after the reboot, [0, 300]')
    parser.add_argument('--report', help='Also write the JSON report to this path')
    parser.add_argument('--test-state', action='store_true',
                        help='Required: confirms the device holds a disposable test state')
    args = parser.parse_args(argv)
    if not (args.server_cert and args.client_cert and args.client_key):
        parser.error('needs --server-cert, --client-cert and --client-key '
                     '(the trusted client certificate and the current server certificate)')
    if not args.test_state:
        parser.error('the run applies configuration and reboots: confirm a disposable test state with --test-state')
    return args


async def dispatch(args, report):
    password = report.secret(policy.secret_from_env('OPCUA_ADMIN_PASSWORD', f'Password for {args.admin_user}: '))
    try:
        signer = sign_config.load_private_key(args.signer_key, sign_config.DEFAULT_KEY_ENV)
    except ValueError as exc:
        raise policy.ToolError(str(exc)) from None
    packages = Packages(signer, args.key_id, args.target_device, args.hardware_profile)
    await run(args, report, DEVICE(args, password), packages, password)


def main(argv=None):
    args = parse_args(argv)
    report = policy.Report('signed-config-import')
    try:
        asyncio.run(dispatch(args, report))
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
