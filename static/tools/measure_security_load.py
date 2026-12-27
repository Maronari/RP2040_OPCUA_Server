#!/usr/bin/env python3
"""Measure SRAM, PSRAM and task stacks under v0.6.1 security load on a device.

Each phase reboots the device first, so the lifetime peaks, minimum-ever
free values and stack high-water marks that Device.Diagnostics reports all
belong to that phase.  During the load the tool reads Device.Diagnostics.*
every --sample-interval seconds over its own session.  Phases:

  idle             no load for --idle-seconds
  audit            admin logins in sequence and in parallel, refused logins
  rotate-validate  identity rotation uploads, validated and aborted
  import           signed configuration uploads, validated and aborted, then one applied
  mixed            audit, rotation and import validation at the same time
  rotate-apply     one identity rotation applied, rebooted and confirmed

Checks: every load step succeeds; no heap, PSRAM or lwIP allocation failure
or PSRAM lock timeout appears during a phase; every present task keeps at
least --min-stack-free bytes of stack.  The report carries the first, min,
max and last value of each metric per phase; --samples writes every sample.

The run reboots the device, applies configuration and may rotate its
identity, so it refuses to run without --test-state.  The admin password
comes from OPCUA_ADMIN_PASSWORD or a prompt; the configuration signing key
from --signer-key or CONFIG_SIGNING_PRIVATE_KEY_PEM.  Neither reaches output
or the report.  Exit status: 0 when every check passes, 1 otherwise.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rotate_identity  # noqa: E402
import sign_config  # noqa: E402
import stage_config  # noqa: E402
import verify_security_policy as policy  # noqa: E402
import verify_signed_config_import as signed  # noqa: E402

PHASES = ('idle', 'audit', 'rotate-validate', 'import', 'mixed', 'rotate-apply')
DIAG = 'ns=1;s=Device.Diagnostics.'
TASKS_NODE = DIAG + 'Tasks'
METRICS = ('UptimeSec', 'Heap.TotalBytes', 'Heap.UsedBytes', 'Heap.PeakUsedBytes', 'Heap.MinimumEverFreeBytes',
           'Heap.LargestFreeBlockBytes', 'Heap.FailedAllocations', 'PSRAM.TotalBytes', 'PSRAM.UsedBytes',
           'PSRAM.PeakUsedBytes', 'PSRAM.PeakRequestedBytesInUse', 'PSRAM.LargestFreeBlockBytes',
           'PSRAM.FailedAllocations', 'PSRAM.LockTimeouts', 'PSRAM.LwIP.PeakUsedBytes',
           'PSRAM.LwIP.FailedAllocations', 'OpcUa.Sessions.Peak', 'OpcUa.Sessions.Capacity',
           'OpcUa.SecureChannels.Peak', 'OpcUa.SecureChannels.Capacity', 'OpcUa.RejectedRequests')
FAILURE_COUNTERS = ('Heap.FailedAllocations', 'PSRAM.FailedAllocations', 'PSRAM.LockTimeouts',
                    'PSRAM.LwIP.FailedAllocations')
UNKNOWN_USER = policy.BENCH_PREFIX + 'absent'
UNKNOWN_PASSWORD = 'not-a-bench-password'  # refused by design; not a secret
REFUSED_LOGIN_SPACING_S = 2.0  # keeps the refused logins inside the login backoff budget


class AsyncuaLoadDevice:
    """Sessions, diagnostics, rotation and import against one device (the only network code)."""

    def __init__(self, args, password):
        self.args = args
        self.password = password
        self.server_cert = args.server_cert
        self.tasks = None

    def options(self, username, password):
        options = policy.session_options(self.args, username, password)
        options.server_cert = self.server_cert
        return options

    async def connect(self, username='admin', password=None, attempts=1):
        last = None
        for attempt in range(attempts):
            try:
                return await rotate_identity.connect_client(
                    self.options(username, self.password if password is None else password))
            except Exception as exc:
                last = exc
                if attempt + 1 < attempts:
                    await asyncio.sleep(3)
        raise policy.StatusError(policy.status_name_of(last) or type(last).__name__)

    @staticmethod
    async def close(client):
        try:
            await client.disconnect()
        except Exception:
            pass

    async def login(self, username=None, password=None):
        client = await self.connect(username or self.args.admin_user, password)
        await self.close(client)

    async def reboot(self, wait_s):
        client = await self.connect(self.args.admin_user, attempts=10)
        try:
            await stage_config.call_bool_method(client.get_node(stage_config.SYSTEM_NODE_ID),
                                                stage_config.METHOD_REBOOT)
        except Exception:  # the reboot may drop the reply
            pass
        finally:
            await self.close(client)
        await asyncio.sleep(wait_s)
        await self.close(await self.connect(self.args.admin_user, attempts=40))

    async def sampler_session(self):
        # Few attempts: the sampler loop retries, and must notice the stop request.
        client = await self.connect(self.args.admin_user, attempts=3)
        if self.tasks is None:
            children = await client.get_node(TASKS_NODE).get_children()
            self.tasks = sorted([(await child.read_browse_name()).Name for child in children])
        fields = list(METRICS) + [f'Tasks.{t}.{f}' for t in self.tasks for f in ('Present', 'StackHighWatermarkBytes')]
        nodes = [client.get_node(DIAG + field) for field in fields]

        async def read():
            values = await client.read_values(nodes)
            return {field: (value.name if hasattr(value, 'name') else value) for field, value in zip(fields, values)}
        return client, read

    def _rotate_command(self, *extra):
        return [sys.executable, str(Path(rotate_identity.__file__).resolve()), 'import', self.args.server_url,
                '--username', self.args.admin_user, '--client-cert', self.args.client_cert,
                '--client-key', self.args.client_key, '--server-cert', str(self.server_cert),
                '--no-auto-client-cert', self.args.identity_cert, self.args.identity_key, *extra]

    async def rotate(self, apply):
        extra = ('--reboot-after-apply', '--wait-confirmation', str(self.args.confirm_timeout)) if apply \
            else ('--validate-only',)
        env = dict(os.environ, OPCUA_PASSWORD=self.password)
        proc = await asyncio.to_thread(subprocess.run, self._rotate_command(*extra), env=env, capture_output=True,
                                       text=True, timeout=self.args.confirm_timeout + 300)
        if apply and proc.returncode == 0:
            self.server_cert = self.args.identity_cert
        return proc.returncode == 0

    def _config_device(self):
        options = argparse.Namespace(**vars(self.args))
        options.server_cert = self.server_cert
        return signed.AsyncuaConfigDevice(options, self.password)

    async def target(self):
        raw = await self._config_device().export(attempts=12)
        return json.loads(raw)['device']['productInstanceUri']

    async def config(self, packages, sequence, apply):
        device = self._config_device()
        raw = await device.export(attempts=12)
        document = json.loads(raw)
        report, _, applied = await device.upload(packages.build(document, sequence), signed.PACKAGE_SCHEMA, apply)
        return report.get('valid') is True and (not apply or applied is True)


DEVICE = AsyncuaLoadDevice  # replaced by the host test with a fake device


class Phase:
    def __init__(self, name, device, args):
        self.name, self.device, self.args = name, device, args
        self.samples, self.steps, self.started = [], [], time.monotonic()

    def step(self, name, ok, detail=''):
        self.steps.append({'step': name, 'ok': bool(ok), 'detail': detail,
                           't': round(time.monotonic() - self.started, 2)})


async def sampler(phase, stop):
    client = read = None
    while not stop.is_set():
        try:
            if read is None:
                client, read = await phase.device.sampler_session()
            sample = await read()
            sample['t'] = round(time.monotonic() - phase.started, 2)
            phase.samples.append(sample)
        except Exception:
            if client is not None:
                await phase.device.close(client)
            client = read = None
        try:
            await asyncio.wait_for(stop.wait(), phase.args.sample_interval)
        except asyncio.TimeoutError:
            pass
    if client is not None:
        await phase.device.close(client)


async def attempt(phase, name, coroutine):
    started = time.monotonic()
    try:
        result = await coroutine
        ok, detail = result is not False, ''
    except Exception as exc:
        ok, detail = False, policy.status_name_of(exc) or type(exc).__name__
    phase.step(name, ok, f'{time.monotonic() - started:.2f} s' + (f'; {detail}' if detail else ''))
    return ok


async def audit_load(phase, logins, parallel):
    device = phase.device
    for index in range(logins):
        await attempt(phase, f'admin login {index + 1}/{logins}', device.login())
    if parallel:
        # With the sampler's session, parallel + 1 must stay within the 4-session capacity.
        results = await asyncio.gather(*(device.login() for _ in range(parallel)), return_exceptions=True)
        phase.step(f'{parallel} parallel admin logins', all(result is None for result in results),
                   f'{sum(result is None for result in results)} accepted')
    for index in range(5):
        try:
            await device.login(UNKNOWN_USER, UNKNOWN_PASSWORD)
            phase.step(f'unknown-user login {index + 1} refused', False, 'accepted')
        except Exception:
            phase.step(f'unknown-user login {index + 1} refused', True)
        await asyncio.sleep(REFUSED_LOGIN_SPACING_S)


async def rotate_validate_load(phase, count):
    for index in range(count):
        await attempt(phase, f'rotation validate-only {index + 1}/{count}', phase.device.rotate(apply=False))


async def import_load(phase, packages, sequences, validations, apply):
    for index in range(validations):
        await attempt(phase, f'import validate {index + 1}/{validations}',
                      phase.device.config(packages, next(sequences), apply=False))
    if apply:
        await attempt(phase, 'import apply', phase.device.config(packages, next(sequences), apply=True))


async def run_phase(name, device, args, packages, sequences):
    phase = Phase(name, device, args)
    await attempt(phase, 'reboot', device.reboot(args.reboot_wait))
    phase.started = time.monotonic()
    stop = asyncio.Event()
    task = asyncio.create_task(sampler(phase, stop))
    await asyncio.sleep(args.idle_seconds if name == 'idle' else args.settle_seconds)
    if name == 'audit':
        await audit_load(phase, 30, 3)
    elif name == 'rotate-validate':
        await rotate_validate_load(phase, 3)
    elif name == 'import':
        await import_load(phase, packages, sequences, 3, True)
    elif name == 'mixed':
        await asyncio.gather(audit_load(phase, 20, 0), import_load(phase, packages, sequences, 2, False),
                             rotate_validate_load(phase, 2))
    elif name == 'rotate-apply':
        await attempt(phase, 'rotation apply, reboot, confirmation', device.rotate(apply=True))
    await asyncio.sleep(args.settle_seconds)
    stop.set()
    await task
    return phase


def summarize(samples):
    summary = {}
    for field in sorted({key for sample in samples for key in sample if key != 't'}):
        values = [sample[field] for sample in samples
                  if isinstance(sample.get(field), (int, float)) and not isinstance(sample.get(field), bool)]
        if values:
            summary[field] = {'first': values[0], 'min': min(values), 'max': max(values), 'last': values[-1]}
    return summary


def evaluate(report, phase, min_stack_free):
    for step in phase.steps:
        report.check(f'{phase.name}: {step["step"]}', step['ok'], step['detail'])
    if not report.check(f'{phase.name}: diagnostics sampled', bool(phase.samples), f'{len(phase.samples)} samples'):
        return {}
    summary = summarize(phase.samples)
    for counter in FAILURE_COUNTERS:
        values = summary.get(counter)
        report.check(f'{phase.name}: no new {counter}', values is not None and values['max'] == values['first'] == 0,
                     'not reported' if values is None else f"{values['first']} -> {values['max']}")
    last = phase.samples[-1]
    tasks = sorted({key.split('.')[1] for key in last if key.startswith('Tasks.')})
    measured = {task: summary.get(f'Tasks.{task}.StackHighWatermarkBytes', {}).get('min')
                for task in tasks if last.get(f'Tasks.{task}.Present') is True}
    low = {task: value for task, value in measured.items() if value is None or value < min_stack_free}
    report.check(f'{phase.name}: every present task keeps {min_stack_free} B of stack', bool(measured) and not low,
                 f'lowest {min(measured.items(), key=lambda kv: kv[1] or 0) if measured else None}; below: {low}')
    return summary


async def dispatch(args, report):
    password = report.secret(policy.secret_from_env('OPCUA_ADMIN_PASSWORD', f'Password for {args.admin_user}: '))
    packages = None
    if {'import', 'mixed'} & set(args.phases):
        try:
            signer = sign_config.load_private_key(args.signer_key, sign_config.DEFAULT_KEY_ENV)
        except ValueError as exc:
            raise policy.ToolError(str(exc)) from None
        packages = signed.Packages(signer, args.key_id, args.target_device, args.hardware_profile)
    device = DEVICE(args, password)
    sequences = iter(range(args.sequence, 0xFFFFFFFF)) if args.sequence else iter(())
    if packages is not None and packages.target is None:
        packages.target = await device.target()
    results = {}
    for name in args.phases:
        phase = await run_phase(name, device, args, packages, sequences)
        results[name] = {'summary': evaluate(report, phase, args.min_stack_free), 'steps': phase.steps,
                         'samples': len(phase.samples)}
        if args.samples:
            Path(args.samples).mkdir(parents=True, exist_ok=True)
            (Path(args.samples) / f'{name}.json').write_text(json.dumps(phase.samples, indent=1), encoding='utf-8')
    return results


def phase_list(text):
    phases = [item.strip() for item in text.split(',') if item.strip()]
    unknown = [item for item in phases if item not in PHASES]
    if unknown or not phases:
        raise argparse.ArgumentTypeError(f'phases from {", ".join(PHASES)}; unknown: {unknown}')
    if phases.count('rotate-apply') > 1:
        raise argparse.ArgumentTypeError('rotate-apply needs a new identity: at most once per run')
    return phases


def parse_args(argv=None):
    common = rotate_identity.build_common_parser()
    for action in common._actions:
        if action.dest in ('username', 'password'):
            action.help = argparse.SUPPRESS
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0], parents=[common])
    parser.add_argument('--admin-user', default=policy.FACTORY_USERNAME)
    parser.add_argument('--phases', type=phase_list, default=list(PHASES), help='Comma list; default: all, in order')
    parser.add_argument('--identity-cert', help='rotate-*: DER certificate of a bench identity for the device')
    parser.add_argument('--identity-key', help='rotate-*: its private key, outside the repository')
    parser.add_argument('--signer-key', help='import/mixed: P-256 PEM; default: $' + sign_config.DEFAULT_KEY_ENV)
    parser.add_argument('--key-id', type=signed.sequence_value, default=1)
    parser.add_argument('--sequence', type=signed.sequence_value, help='import/mixed: first package sequence')
    parser.add_argument('--hardware-profile', default=sign_config.DEFAULT_HARDWARE_PROFILE)
    parser.add_argument('--target-device', help='Default: the exported device.productInstanceUri')
    parser.add_argument('--sample-interval', type=policy.bounded(0, 10), default=0.5, help='(0, 10] s')
    parser.add_argument('--idle-seconds', type=policy.bounded(0, 3600), default=60.0, help='(0, 3600] s')
    parser.add_argument('--settle-seconds', type=policy.bounded(0, 120, low_inclusive=True), default=15.0)
    parser.add_argument('--reboot-wait', type=policy.bounded(0, 300, low_inclusive=True), default=20.0)
    parser.add_argument('--confirm-timeout', type=policy.bounded(0, 900), default=240.0)
    parser.add_argument('--min-stack-free', type=int, default=256, help='Bytes every present task must keep')
    parser.add_argument('--samples', help='Directory for every sample, one JSON file per phase')
    parser.add_argument('--report', help='Also write the JSON report to this path')
    parser.add_argument('--test-state', action='store_true',
                        help='Required: confirms the device holds a disposable test state')
    args = parser.parse_args(argv)
    if not (args.server_cert and args.client_cert and args.client_key):
        parser.error('needs --server-cert, --client-cert and --client-key')
    if {'rotate-validate', 'mixed', 'rotate-apply'} & set(args.phases) and not (args.identity_cert and
                                                                                 args.identity_key):
        parser.error('rotation phases need --identity-cert and --identity-key')
    if {'import', 'mixed'} & set(args.phases) and not args.sequence:
        parser.error('import phases need --sequence above the device floor')
    if not args.test_state:
        parser.error('the run reboots, applies configuration and may rotate the identity: '
                     'confirm a disposable test state with --test-state')
    return args


def main(argv=None):
    args = parse_args(argv)
    report = policy.Report('security-load')
    results = {}
    try:
        results = asyncio.run(dispatch(args, report))
    except policy.StatusError as exc:
        report.check('run', False, f'status {exc.name}')
    except policy.ToolError as exc:
        report.check('run', False, str(exc))
    except Exception as exc:  # type only: exception text may quote arguments or secrets
        report.check('run', False, f'{type(exc).__name__} (message not reported)')
    passed, text = report.render()
    payload = json.loads(text)
    payload['phases'] = results
    text = json.dumps(payload, indent=2, sort_keys=True)
    text, leaked = report._scrub(text)  # the phase data must not carry a secret either
    if leaked:
        passed = False
        text = json.dumps({'command': report.command, 'passed': False,
                           'checks': [{'check': 'report', 'ok': False,
                                       'detail': 'secret material in report; redacted'}]}, indent=2, sort_keys=True)
    if args.report:
        Path(args.report).write_text(text + '\n', encoding='utf-8')
    print(text)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
