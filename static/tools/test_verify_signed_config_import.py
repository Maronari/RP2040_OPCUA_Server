#!/usr/bin/env python3
"""Host test of verify_signed_config_import.py against a fake device.

A compliant fake device must pass; each injected defect (accepted high-S
signature, no replay check, floor lost on reboot, secret in the export,
apply without effect, wrong target accepted, rogue signer accepted, Apply
that skips validation, a reboot that never happens) must
fail the run.  Also checks argument refusals and that the admin password
never reaches the report.
"""
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import struct
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import sign_config  # noqa: E402
import verify_signed_config_import as tool  # noqa: E402

PASSWORD = 'Bench-Pass-1234'
TARGET = 'urn:rp2-opcua:FAKE0001'


def load_fixture():
    spec = importlib.util.spec_from_file_location('roundtrip_fixture', HERE / 'test_stage_config_roundtrip.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    document = module.export_shaped_document()
    document['device']['productInstanceUri'] = TARGET
    return document


class FakeDevice:
    """Device-side checks of the signed import, in the device's order."""

    defects: set = set()
    public_keys: dict = {}
    state: dict = {}

    def __init__(self, args, password):
        self.args = args

    @classmethod
    def reset(cls, document, public_keys, defects=()):
        cls.defects = set(defects)
        cls.public_keys = public_keys
        cls.state = {'config': json.loads(json.dumps(document)), 'floor': 0, 'persisted_floor': 0,
                     'boot': 1000.0}

    def _verdict(self, blob, schema):
        if schema != tool.PACKAGE_SCHEMA:
            return {'valid': False, 'result': 'PACKAGE_INVALID' if blob[:8] == sign_config.MAGIC else 'UNSIGNED_REJECTED'}
        if len(blob) < sign_config.HEADER_BYTES or blob[:8] != sign_config.MAGIC:
            return {'valid': False, 'result': 'PACKAGE_INVALID'}
        (_, _, _, key_id, payload_len, _, _, sequence, _) = struct.unpack_from('<HHIIIIIII', blob, 8)
        payload = blob[sign_config.HEADER_BYTES:]
        if len(payload) != payload_len:
            return {'valid': False, 'result': 'PACKAGE_INVALID'}
        if key_id not in self.public_keys:
            return {'valid': False, 'result': 'UNKNOWN_KEY'}
        r = int.from_bytes(blob[224:256], 'big')
        s = int.from_bytes(blob[256:288], 'big')
        if s > sign_config.P256_ORDER // 2:
            if 'accept_high_s' not in self.defects:
                return {'valid': False, 'result': 'PACKAGE_INVALID'}
            s = sign_config.P256_ORDER - s
        if 'accept_any_signer' not in self.defects:
            from cryptography.exceptions import InvalidSignature
            from cryptography.hazmat.primitives import hashes
            from cryptography.hazmat.primitives.asymmetric import ec
            from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
            try:
                self.public_keys[key_id].verify(encode_dss_signature(r, s), blob[:224], ec.ECDSA(hashes.SHA256()))
            except InvalidSignature:
                return {'valid': False, 'result': 'SIGNATURE_INVALID'}
        if hashlib.sha256(payload).digest() != blob[168:200]:
            return {'valid': False, 'result': 'PAYLOAD_HASH_MISMATCH'}
        if blob[104:168].rstrip(b'\0').decode() != TARGET and 'accept_any_target' not in self.defects:
            return {'valid': False, 'result': 'WRONG_TARGET'}
        if blob[40:72].rstrip(b'\0').decode() != sign_config.DEFAULT_HARDWARE_PROFILE:
            return {'valid': False, 'result': 'INCOMPATIBLE_PROFILE'}
        if sequence <= self.state['floor'] and 'no_replay' not in self.defects:
            return {'valid': False, 'result': 'REPLAYED'}
        document = json.loads(payload)
        if '@' in document['mqtt']['brokerUrl']:
            return {'valid': False, 'result': 'CREDENTIALS_IN_URL'}
        return {'valid': True, 'result': 'OK', 'sequence': sequence, 'document': document}

    async def export(self, attempts=1):
        config = json.loads(json.dumps(self.state['config']))
        if 'leak_secret' in self.defects:
            config['device']['adminPasswordHash'] = PASSWORD
        return json.dumps(config)

    async def upload(self, blob, schema, apply=False):
        verdict = self._verdict(bytes(blob), schema)
        report = {'valid': verdict['valid'], 'result': verdict['result']}
        applied = None
        if not verdict['valid']:
            applied = False
            if 'apply_skips_validation' in self.defects and blob[:8] == sign_config.MAGIC:
                try:
                    self.state['config'] = json.loads(bytes(blob)[sign_config.HEADER_BYTES:])
                except ValueError:
                    pass
        if apply and verdict['valid']:
            if 'apply_noop' not in self.defects:
                self.state['config'] = verdict['document']
            self.state['floor'] = max(self.state['floor'], verdict['sequence'])
            self.state['persisted_floor'] = self.state['floor']
            applied = True
            report['apply_s'] = 0.0
        return report, 0.01, applied

    async def boot(self, attempts=1):
        return self.state['boot']

    async def reboot(self):
        if 'reboot_ignored' in self.defects:
            return True  # as seen with a lost or refused reset: the method answers, nothing restarts
        self.state['boot'] += 60.0
        if 'floor_lost_on_reboot' in self.defects:
            self.state['floor'] = 0
        else:
            self.state['floor'] = self.state['persisted_floor']
        return True


def run_tool(argv, document, public_keys, defects=()):
    FakeDevice.reset(document, public_keys, defects)
    tool.DEVICE = FakeDevice
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        code = tool.main(argv)
    return code, output.getvalue()


def check_signed_rtu(base, document, keys, failures):
    rtu = json.loads(json.dumps(document))
    rtu['schemaVersion'] = 2
    rtu['device']['hwRevision'] = 'rp2350_industrial_mvp_v1/W5500'
    rtu['channels'][0].update(inUse=True, driverId=11, kind=0, valueType=1, sourceIndex=0,
                              sourceFlags=0, enabled=True, unit='°C', flags=1, scale=0.25, samplePeriodMs=2000)
    rtu['modbusRtu'] = dict(baud=19200, parity=1, stopBits=1, mappings=[
        dict(index=0, slave=1, function=3, address=100, type=4, width=2, byteOrder=0, wordOrder=1)])
    code, out = run_tool(base, rtu, keys)
    if code or FakeDevice.state['config'] != rtu or FakeDevice.state['floor'] != 8:
        failures.append('schema 2 signed round trip failed')
    tcp = json.loads(json.dumps(rtu))
    tcp["schemaVersion"] = 3
    tcp["channels"][0]["driverId"] = 12
    point = tcp.pop("modbusRtu")["mappings"][0]
    del point["slave"]
    point["endpoint"] = 0
    tcp["modbusTcp"] = dict(endpoints=[dict(index=0, ipv4="192.168.10.20", port=502, unit=255)], mappings=[point])
    code, out = run_tool(base, tcp, keys)
    if code or FakeDevice.state["config"] != tcp or FakeDevice.state["floor"] != 8:
        failures.append("schema 3 signed round trip failed")
    for limit in (1, 4, 16):
        reduced = dict(rtu, channels=rtu['channels'][:limit])
        if len(json.loads(tool.canonical(reduced))['channels']) != limit:
            failures.append(f'schema 2 lost channel capacity {limit}')
    for enabled, flags in ((True, 6), (False, 7)):
        invalid = json.loads(json.dumps(rtu))
        invalid['channels'][0].update(enabled=enabled, flags=flags)
        try:
            tool.canonical(invalid)
        except ValueError:
            continue
        failures.append('accepted inconsistent RTU enabled flag')
    rtu['modbusRtu']['mappings'][0]['address'] = 65535
    try:
        tool.canonical(rtu)
    except ValueError:
        pass
    else:
        failures.append('accepted wrapping RTU mapping')


def main():
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    document = load_fixture()
    signer = ec.generate_private_key(ec.SECP256R1())
    keys = {1: signer.public_key()}
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        key_path = Path(tmp) / 'signer.pem'
        key_path.write_bytes(signer.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                                  serialization.NoEncryption()))
        report_path = Path(tmp) / 'report.json'
        base = ['opc.tcp://fake:4840', '--server-cert', 's.der', '--client-cert', 'c.der', '--client-key', 'c.pem',
                '--signer-key', str(key_path), '--sequence', '7', '--reboot-wait', '0', '--test-state',
                '--report', str(report_path)]
        os.environ['OPCUA_ADMIN_PASSWORD'] = PASSWORD

        code, out = run_tool(base, document, keys)
        report = json.loads(report_path.read_text(encoding='utf-8'))
        checks = len(report['checks'])
        if code != 0 or not report['passed']:
            failures.append('compliant device: ' + '; '.join(c['check'] for c in report['checks'] if not c['ok']))
        if checks != 30:
            failures.append(f'compliant device: {checks} checks, expected 30')
        if FakeDevice.state['floor'] != 8 or FakeDevice.state['config'] != json.loads(json.dumps(document)):
            failures.append('compliant device: run must leave floor N+1 and the original configuration')
        print(f'compliant device: exit {code}, {checks} checks')

        check_signed_rtu(base, document, keys, failures)

        for defect in ('accept_high_s', 'no_replay', 'floor_lost_on_reboot', 'leak_secret', 'apply_noop',
                       'accept_any_target', 'accept_any_signer', 'apply_skips_validation', 'reboot_ignored'):
            code, out = run_tool(base, document, keys, {defect})
            text = report_path.read_text(encoding='utf-8')
            failed = [c['check'] for c in json.loads(text)['checks'] if not c['ok']]
            if code == 0 or not failed:
                failures.append(f'{defect}: not detected')
            if PASSWORD in text or PASSWORD in out:
                failures.append(f'{defect}: password reached the output')
            print(f'{defect}: exit {code}, failed {failed[:3]}')

        code, _ = run_tool(base, document, {2: signer.public_key()})
        if code == 0:
            failures.append('device without key id 1 accepted')

        for argv, why in ((base[:-3] + base[-2:], 'without --test-state'),
                          ([a for a in base if a not in ('--server-cert', 's.der')], 'without --server-cert'),
                          (base[:9] + ['--sequence', '0'] + base[11:], 'sequence 0')):
            try:
                with contextlib.redirect_stderr(io.StringIO()):
                    tool.parse_args(argv)
                failures.append(f'parse_args accepted a run {why}')
            except SystemExit as exc:
                if exc.code == 0:
                    failures.append(f'parse_args exited 0 {why}')

    suspicious, leaked, long_hex, _ = tool.secret_scan('{"a": {"privateKey": "' + 'ab' * 40 + '"}}',
                                                       {'a': {'privateKey': 'x'}}, PASSWORD)
    if suspicious != ['.a.privateKey'] or leaked or not long_hex:
        failures.append(f'secret_scan: {suspicious} {leaked} {long_hex}')
    if tool.secret_scan('{"device": {"gitHash": "abc"}}', {'device': {'gitHash': 'abc'}}, PASSWORD)[0]:
        failures.append('secret_scan flags the public gitHash')

    for failure in failures:
        print('FAIL:', failure)
    print('test_verify_signed_config_import:', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
