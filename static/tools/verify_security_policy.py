#!/usr/bin/env python3
"""Bench verification of the v0.6.1 security policy (P1-P4, commissioning).

Owner decisions B2-B5 in docs/releases/v0.6.1-bench-policy-verification-design.md.
Every subcommand prints one secret-free JSON report and exits nonzero when
any check deviates from docs/security-operations-policy.md.

Subcommands that change device state (passwords, users, commissioning,
reboot) refuse to run without --test-state.  Passwords come from the
environment or a prompt and never appear in output or reports:
  OPCUA_ADMIN_PASSWORD      current password of --admin-user (not for p1)
  OPCUA_NEW_ADMIN_PASSWORD  p1: the replacement for the factory password
  OPCUA_CERT_PASSWORD       cert-connect: password of --username
Test users carry the prefix v061-bench- and are deleted at the end, also
after a failure.  lockout never uses the admin account.
"""
from __future__ import annotations

import argparse
import asyncio
import datetime
import getpass
import json
import math
import os
import secrets
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rotate_identity  # noqa: E402  (connection helpers, certificate generator)

FACTORY_USERNAME = 'admin'
FACTORY_PASSWORD = 'admin'  # public firmware seed, not a secret
BENCH_PREFIX = 'v061-bench-'
# asyncua's default client ApplicationUri (2.x), which stage_trust.py sends; a
# generated certificate must carry it or CreateSession fails BadCertificateInvalid.
DEFAULT_CLIENT_URI = 'urn:example.org:FreeOpcUa:opcua-asyncio'
COMMISSIONING_WINDOW_S = 900  # SECURITY_SERVICE_COMMISSIONING_WINDOW_SECONDS
# Closing the window rebuilds the server in-process: ~4 s teardown plus ~16 s
# rebuild on the reference board (bench 2026-12-17), during which reads are
# refused.  Seeing the closure then takes up to restart + --poll + one session
# (~3.5 s): 20 + 10 + 3.5 = 33.5 s.  A 30 s margin failed a compliant device by
# 1 s (2026-12-18).  45 s still fails any extension: a second Enter would add
# at least --reenter-after (60 s by default).
EXPIRY_MARGIN_S = 45.0
BACKOFF_BASE_S = 1  # LOGIN_BACKOFF_BASE_MS
BACKOFF_MAX_S = 32  # LOGIN_BACKOFF_MAX_MS
LOGIN_MARGIN_S = 1.5

SECURITY_OBJECT = 'ns=1;s=Device.Maintenance.Security'
SYSTEM_OBJECT = 'ns=1;s=Device.Maintenance.System'
COMMISSIONING_OBJECT = 'ns=1;s=Device.Security'
METHOD_ADD_USER = 'ns=1;s=Device.Maintenance.AddUser'
METHOD_CHANGE_PASSWORD = 'ns=1;s=Device.Maintenance.ChangePassword'
METHOD_DELETE_USER = 'ns=1;s=Device.Maintenance.DeleteUser'
METHOD_GET_TRUST_STATE = 'ns=1;s=Device.Maintenance.Security.GetTrustState'
METHOD_ENTER_COMMISSIONING = 'ns=1;s=Device.Security.EnterCommissioningMode'
METHOD_EXIT_COMMISSIONING = 'ns=1;s=Device.Security.ExitCommissioningMode'
METHOD_REBOOT = 'ns=1;s=Device.Maintenance.Reboot'
# Boot-lifetime ticks: a controlled server restart keeps counting, a device
# reboot starts again from 0, so boot = monotonic() - uptime tells them apart.
UPTIME_NODE = 'ns=1;s=Device.Diagnostics.UptimeSec'
BOOT_TOLERANCE_S = 5.0
NODE_CLOCK_QUALITY = 'ns=1;s=Device.Time.ClockQuality'

DENIED = 'BadUserAccessDenied'
DEVICE_COMMANDS = ('p1', 'passwords', 'lockout', 'commissioning', 'cert-connect')
STATE_OPEN = 'commissioning_open'
STATE_STRICT = 'strict'


class ToolError(ValueError):
    """A refusal raised by this tool; its text is written here and holds no secret."""


class StatusError(Exception):
    """A Bad status from the device, reduced to its symbolic name."""

    def __init__(self, name):
        super().__init__(name)
        self.name = name


def status_name_of(exc):
    """Symbolic OPC UA status of an asyncua exception, or None."""
    code = getattr(exc, 'code', None)
    if code is None:
        return None
    try:
        from asyncua.ua.status_codes import get_name_and_doc
        return get_name_and_doc(code)[0]
    except Exception:
        return f'0x{int(code):08X}'


def session_options(args, username, password, client_cert=None, client_key=None):
    """Connection options; the client ApplicationUri follows the certificate's URI SAN.

    open62541 compares the session's ApplicationUri with the client
    certificate, and asyncua's default differs between versions, so a P4
    rejection must never come from that mismatch.
    """
    options = dict(vars(args))
    options.update(username=username, password=password)
    if client_cert is not None:
        options.update(client_cert=str(client_cert), client_key=str(client_key))
    certificate = options.get('client_cert')
    if certificate:
        uris = rotate_identity.certificate_application_uris(Path(certificate).read_bytes())
        if not uris:
            raise ToolError(f'client certificate {certificate} has no URI SAN')
        options['client_application_uri'] = uris[0]
    return argparse.Namespace(**options)


class AsyncuaSession:
    """One authenticated SignAndEncrypt session (the only network code)."""

    def __init__(self, client):
        self._client = client

    @classmethod
    async def open(cls, args, username, password, client_cert=None, client_key=None):
        options = session_options(args, username, password, client_cert, client_key)
        try:
            client = await rotate_identity.connect_client(options)
        except Exception as exc:
            raise StatusError(status_name_of(exc) or type(exc).__name__) from None
        return cls(client)

    async def call(self, object_id, method_id, *inputs):
        ua = rotate_identity.ua
        try:
            result = await self._client.get_node(object_id).call_method(
                ua.NodeId.from_string(method_id), *inputs)
        except Exception as exc:
            name = status_name_of(exc)
            if name is None:
                raise
            raise StatusError(name) from None
        return rotate_identity.unwrap_scalar_result(result)

    async def user_executable(self, method_id):
        ua = rotate_identity.ua
        value = await self._client.get_node(method_id).read_attribute(ua.AttributeIds.UserExecutable)
        return bool(value.Value.Value)

    async def read_value(self, node_id):
        # A non-Good value status (ClockQuality is Uncertain while time is
        # untrusted) must reach callers as StatusError, like call() does.
        try:
            return await self._client.get_node(node_id).read_value()
        except Exception as exc:
            name = status_name_of(exc)
            if name is None:
                raise
            raise StatusError(name) from None

    async def close(self):
        try:
            await self._client.disconnect()
        except Exception:
            pass


# Replaced by the host test with a fake device.
class AsyncuaPreparedLogin:
    """Secure channel and session already created; only ActivateSession left.

    The device checks the password and the login backoff in ActivateSession.
    On the reference board the channel and session handshake takes 4-6 s,
    longer than half the 4 s backoff, so P3 times ActivateSession alone.
    """

    def __init__(self, client, username, password):
        self._client = client
        self._username = username
        self._password = password

    @classmethod
    async def prepare(cls, args, username, password):
        options = session_options(args, username, password)
        try:
            client = await rotate_identity.build_client(options)
            await client.connect_socket()
            try:
                await client.send_hello()
                await client.open_secure_channel()
                await client.create_session()
            except Exception:
                client.disconnect_socket()
                raise
        except Exception as exc:
            raise StatusError(status_name_of(exc) or type(exc).__name__) from None
        return cls(client, username, password)

    async def activate(self):
        """(accepted, status, start, end) around ActivateSession; always closes."""
        start = monotonic()
        try:
            await self._client.activate_session(username=self._username, password=self._password)
            status = 'Good'
        except Exception as exc:
            status = status_name_of(exc) or type(exc).__name__
        end = monotonic()
        try:
            await self._client.disconnect()
        except Exception:
            pass
        return status == 'Good', status, start, end


SESSION = AsyncuaSession
PREPARED_LOGIN = AsyncuaPreparedLogin
sleep = asyncio.sleep
monotonic = time.monotonic


class Report:
    """Secret-free result list; any leaked secret fails the run."""

    def __init__(self, command):
        self.command = command
        self.checks = []
        self._secrets = set()

    def secret(self, value):
        if value:
            self._secrets.add(value)
        return value

    def _forms(self):
        """Every registered secret as raw text, repr() body and JSON-escaped body, longest first.

        An exception or a value printed with !r may carry an already escaped
        form; the report is JSON, so each form is also checked escaped once
        more.  The admin username is a public seed, never a secret.
        """
        forms = set()
        for value in self._secrets:
            if value == FACTORY_USERNAME:
                continue
            for form in (value, repr(value)[1:-1], json.dumps(value)[1:-1]):
                forms.add(form)
                forms.add(json.dumps(form)[1:-1])
        return sorted(forms, key=len, reverse=True)

    def _scrub(self, text):
        """Replaces every form of every registered secret; True when one was present."""
        found = False
        for form in self._forms():
            if form in text:
                text = text.replace(form, '<redacted>')
                found = True
        return text, found

    def check(self, name, ok, detail=''):
        """Records and prints one result; secret text never reaches either."""
        name, leaked_name = self._scrub(str(name))
        detail, leaked_detail = self._scrub(str(detail))
        if leaked_name or leaked_detail:
            ok = False
            detail += ' (secret material redacted; the run is failed)'
        self.checks.append({'check': name, 'ok': bool(ok), 'detail': detail})
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")
        return bool(ok)

    def render(self):
        payload = {
            'command': self.command,
            'passed': all(item['ok'] for item in self.checks) and bool(self.checks),
            'checks': self.checks,
        }
        text = json.dumps(payload, indent=2, sort_keys=True)
        # Second line of defence over the final JSON text.
        leaked = [form for form in self._forms() if form in text]
        if leaked:
            self.checks = [{'check': 'report', 'ok': False, 'detail': 'secret material in report; redacted'}]
            payload = {'command': self.command, 'passed': False, 'checks': self.checks}
            text = json.dumps(payload, indent=2, sort_keys=True)
        return payload['passed'], text


def secret_from_env(name, prompt):
    value = os.environ.get(name)
    if value:
        return value
    if not sys.stdin.isatty():
        raise ToolError(f'{name} is not set and no terminal is available for a prompt')
    return getpass.getpass(prompt)


def bench_password(length=16):
    return secrets.token_urlsafe(length)[:length]


async def expect_status(report, name, coroutine, expected, on_value=None):
    try:
        value = await coroutine
    except StatusError as exc:
        return report.check(name, exc.name == expected, f'status {exc.name}, expected {expected}')
    if on_value is not None:
        on_value(value)
    if isinstance(expected, bool):
        return report.check(name, value is expected, f'returned {value!r}, expected {expected}')
    return report.check(name, False, f'returned {value!r}, expected status {expected}')


async def expect_value(report, name, coroutine, expected):
    try:
        value = await coroutine
    except StatusError as exc:
        return report.check(name, False, f'status {exc.name}, expected {expected!r}')
    return report.check(name, value == expected, f'returned {value!r}, expected {expected!r}')


async def try_login(args, username, password, **kwargs):
    """Returns (session or None, status name or 'Good')."""
    try:
        return await SESSION.open(args, username, password, **kwargs), 'Good'
    except StatusError as exc:
        return None, exc.name


async def trust_state(session):
    return json.loads(await session.call(SECURITY_OBJECT, METHOD_GET_TRUST_STATE))


class BenchUsers:
    """Creates v061-bench-* users and always deletes them."""

    def __init__(self, report):
        self.report = report
        self.created = []      # still to delete
        self.uncertain = set()  # the add outcome is unknown: False on delete means absent

    def confirmed(self, name):
        return name in self.created and name not in self.uncertain

    async def add(self, session, suffix, password, role):
        name = BENCH_PREFIX + suffix
        # Registered before the call: a lost response may still have created it.
        self.created.append(name)
        self.uncertain.add(name)
        try:
            ok = await session.call(SECURITY_OBJECT, METHOD_ADD_USER, name, password, role)
        except StatusError as exc:
            self.report.check(f'add {name}', False, f'status {exc.name}')
            return name, False
        if ok is True:
            self.uncertain.discard(name)
        return name, ok is True

    async def cleanup(self, args, admin_password):
        """Deletes every user; one failure never stops the others.

        DeleteUser returns False for an absent user, which is accepted only
        for users whose creation was not confirmed.  Anything not confirmed
        gone is listed.
        """
        if not self.created:
            return
        try:
            session, status = await try_login(args, args.admin_user, admin_password)
        except Exception as exc:
            session, status = None, type(exc).__name__
        if session is None:
            self.report.check('cleanup login', False, f'status {status}; delete {self.created} manually')
            return
        try:
            for name in list(self.created):
                try:
                    ok = await session.call(SECURITY_OBJECT, METHOD_DELETE_USER, name)
                except StatusError as exc:
                    ok = f'status {exc.name}'
                except Exception as exc:
                    ok = type(exc).__name__
                gone = ok is True or (ok is False and name in self.uncertain)
                self.report.check(f'cleanup delete {name}', gone,
                                  f'returned {ok!r}' + (' (not created)' if ok is False and gone else ''))
                if gone:
                    self.created.remove(name)
        finally:
            try:
                await session.close()
            except Exception:
                pass
            if self.created:
                self.report.check('cleanup complete', False, f'delete {self.created} manually')


# --------------------------------------------------------------- p1 ------

async def run_p1(args, report):
    """P1: two factory sessions, password change, restriction until reauth."""
    new_password = report.secret(secret_from_env('OPCUA_NEW_ADMIN_PASSWORD', 'New admin password: '))
    if len(new_password.encode()) < 8:
        raise ToolError('OPCUA_NEW_ADMIN_PASSWORD must have at least 8 bytes (P2)')
    users = BenchUsers(report)
    sessions = []
    changed = False
    try:
        first, status = await try_login(args, args.admin_user, FACTORY_PASSWORD)
        if not report.check('factory login 1', first is not None,
                            status if first is None else 'accepted'):
            report.check('precondition', False, 'factory password already changed? p1 needs a fresh store')
            return
        sessions.append(first)
        second, status = await try_login(args, args.admin_user, FACTORY_PASSWORD)
        report.check('factory login 2', second is not None, status if second is None else 'accepted')
        if second is not None:
            sessions.append(second)

        await expect_value(report, 'UserExecutable AddUser (factory)', first.user_executable(METHOD_ADD_USER), False)
        await expect_value(report, 'UserExecutable ChangePassword (factory)',
                           first.user_executable(METHOD_CHANGE_PASSWORD), True)
        probe = BENCH_PREFIX + 'p1'
        probe_password = report.secret(bench_password())

        def track_probe(value):
            # A device that wrongly accepts the call created the probe: delete it at the end.
            if value is True and probe not in users.created:
                users.created.append(probe)

        await expect_status(report, 'AddUser refused (factory session 1)',
                            first.call(SECURITY_OBJECT, METHOD_ADD_USER, probe, probe_password, 'Viewer'), DENIED,
                            track_probe)
        await expect_status(report, 'ChangePassword to 7 bytes refused',
                            first.call(SECURITY_OBJECT, METHOD_CHANGE_PASSWORD, args.admin_user,
                                       FACTORY_PASSWORD, report.secret(bench_password(7))), False)
        changed = await expect_status(report, 'ChangePassword (factory session 1)',
                                      first.call(SECURITY_OBJECT, METHOD_CHANGE_PASSWORD, args.admin_user,
                                                 FACTORY_PASSWORD, new_password), True)
        if not changed:
            return
        await expect_status(report, 'AddUser still refused (session 1, same login)',
                            first.call(SECURITY_OBJECT, METHOD_ADD_USER, probe, probe_password, 'Viewer'), DENIED,
                            track_probe)
        if second is not None:
            await expect_status(report, 'AddUser still refused (session 2)',
                                second.call(SECURITY_OBJECT, METHOD_ADD_USER, probe, probe_password, 'Viewer'),
                                DENIED, track_probe)
        stale_started = monotonic()
        stale, status = await try_login(args, args.admin_user, FACTORY_PASSWORD)
        report.check('factory password rejected after change', stale is None and status == DENIED, status)
        if stale is not None:
            sessions.append(stale)
        else:
            # That failure started the admin backoff (P3): wait it out before the next login.
            await sleep(max(0.0, stale_started + expected_backoff_s(1) + LOGIN_MARGIN_S - monotonic()))
        fresh, status = await try_login(args, args.admin_user, new_password)
        if not report.check('login with new password', fresh is not None, status if fresh is None else 'accepted'):
            return
        sessions.append(fresh)
        await expect_value(report, 'UserExecutable AddUser (new login)', fresh.user_executable(METHOD_ADD_USER), True)
        if probe in users.created:
            report.check('AddUser allowed after reauthentication', False, 'probe already created by a refused call')
        else:
            _, added = await users.add(fresh, 'p1', probe_password, 'Viewer')
            report.check('AddUser allowed after reauthentication', added, 'returned True' if added else 'refused')
    finally:
        for session in sessions:
            await session.close()
        if changed:
            await users.cleanup(args, new_password)


# --------------------------------------------------------- passwords ------

async def run_passwords(args, report, admin_password):
    """P2: 8..128 bytes for AddUser and ChangePassword."""
    users = BenchUsers(report)
    session, status = await try_login(args, args.admin_user, admin_password)
    if not report.check('admin login', session is not None, status if session is None else 'accepted'):
        return
    try:
        for length, accepted in ((7, False), (8, True), (128, True), (129, False)):
            password = report.secret(bench_password(length))
            name, added = await users.add(session, f'len{length}', password, 'Viewer')
            report.check(f'AddUser with {length}-byte password', added == accepted,
                         f"{'accepted' if added else 'refused'}, expected {'accepted' if accepted else 'refused'}")
        target = BENCH_PREFIX + 'len8'
        if users.confirmed(target):
            await expect_status(report, 'ChangePassword to 7 bytes refused',
                                session.call(SECURITY_OBJECT, METHOD_CHANGE_PASSWORD, target, '',
                                             report.secret(bench_password(7))), False)
            await expect_status(report, 'ChangePassword to 9 bytes accepted',
                                session.call(SECURITY_OBJECT, METHOD_CHANGE_PASSWORD, target, '',
                                             report.secret(bench_password(9))), True)
    finally:
        await session.close()
        await users.cleanup(args, admin_password)


# ----------------------------------------------------------- lockout ------

# Mid-backoff probes need a handshake shorter than half the backoff.
PROBE_MIN_BACKOFF_S = 4


def expected_backoff_s(failures):
    return min(BACKOFF_BASE_S * (2 ** (failures - 1)), BACKOFF_MAX_S)


async def prepare_login(args, username, password):
    """A prepared login, or the status name when the channel failed."""
    try:
        return await PREPARED_LOGIN.prepare(args, username, password)
    except StatusError as exc:
        return exc.name


async def timed_login(args, username, password, at=None):
    """One login, closed at once: (accepted, status, start, end).

    The channel and session are prepared first; ActivateSession, the only
    step the device times, is sent at monotonic() time @p at (or at once) and
    is the only part timed (see AsyncuaPreparedLogin).  A failure to reach
    that step is returned as not accepted with its status.
    """
    try:
        prepared = await PREPARED_LOGIN.prepare(args, username, password)
    except StatusError as exc:
        now = monotonic()
        return False, exc.name, now, now
    if at is not None:
        await sleep(max(0.0, at - monotonic()))
    return await prepared.activate()


async def run_lockout(args, report, admin_password):
    """P3: every backoff of the doubling series, on a bench user.

    After failure i (expected backoff b_i) the device is locked from its
    failure time, which lies between the start and end of that attempt.  A
    correct-password probe during the lock is refused without counting as a
    failure, so for b_i >= 4 s the tool probes at start + b_i / 2: a probe
    accepted before start + b_i proves a too-short backoff.  The next wrong
    attempt waits for end + b_i + margin, so it counts as a new failure.
    """
    users = BenchUsers(report)
    password = report.secret(bench_password())
    wrong = report.secret(bench_password())
    try:
        admin, status = await try_login(args, args.admin_user, admin_password)
        if not report.check('admin login', admin is not None, status if admin is None else 'accepted'):
            return
        try:
            name, added = await users.add(admin, 'lock', password, 'Viewer')
        finally:
            await admin.close()
        if not report.check('create bench user', added, name):
            return

        unlock_after = None
        for attempt in range(1, args.failures + 1):
            backoff = expected_backoff_s(attempt)
            # Both channels are opened before the wrong attempt: opening one
            # takes longer than half the shortest probed backoff.
            probe = None
            if backoff >= PROBE_MIN_BACKOFF_S:
                probe = await prepare_login(args, name, password)
            accepted, status, start, end = await timed_login(args, name, wrong, at=unlock_after)
            report.check(f'wrong password {attempt} rejected', not accepted and status == DENIED, status)
            if backoff >= PROBE_MIN_BACKOFF_S:
                if isinstance(probe, str):
                    report.check(f'locked after failure {attempt}', False, f'probe channel failed: {probe}')
                    return
                await sleep(max(0.0, start + backoff / 2 - monotonic()))
                probe_ok, probe_status, _, probe_end = await probe.activate()
                conclusive = probe_end < start + backoff
                timing = f'probe ended {probe_end - start:.1f} s after the failure, expected lock {backoff} s'
                if probe_ok:
                    report.check(f'locked after failure {attempt}', False,
                                 f'correct password accepted; {timing}'
                                 + ('' if conclusive else ' (inconclusive: handshake too slow; the series restarted)'))
                    return
                report.check(f'locked after failure {attempt}', conclusive and probe_status == DENIED,
                             f'{probe_status}; {timing}' + ('' if conclusive else ' (inconclusive: handshake too slow)'))
            unlock_after = end + backoff + args.margin

        accepted, status, start, _ = await timed_login(args, name, password, at=unlock_after)
        report.check('correct password accepted after the last backoff', accepted,
                     status if not accepted else f'accepted {start - (unlock_after - args.margin):.1f} s '
                     'after the expected unlock')
    finally:
        await users.cleanup(args, admin_password)


# ------------------------------------------------------- certificates ------

def run_cert_generate(args, report):
    """P4 fixtures: client certificates valid now, expired, or not yet valid."""
    now = datetime.datetime.now(datetime.timezone.utc)
    start, days = {
        'valid': (now, 365),
        'expired': (now - datetime.timedelta(days=400), 30),
        'not-yet-valid': (now + datetime.timedelta(days=30), 365),
    }[args.kind]
    cert_target, key_target = rotate_identity.validate_generate_outputs(args.certificate_path, args.private_key_path)
    cert_der, key_der = rotate_identity.generate_identity(
        args.application_uri, common_name=f'v061 bench client ({args.kind})', now=start, days=days)
    rotate_identity.write_private_key_file(key_target, key_der)
    with open(cert_target, 'xb') as handle:
        handle.write(cert_der)
    report.check('certificate written', True,
                 f'{args.kind}: {cert_target} thumbprint={rotate_identity.certificate_thumbprint(cert_der)}; '
                 f'key {key_target} (outside Git, 0600)')


def ota_test_policy():
    """P6: public-only reference OTA policy around a throwaway P-256 key.

    Satisfies ota/cmake/ota_release_policy.cmake so a configure reaches the
    P6 guard.  The private key is discarded: nothing built with this policy
    can ever accept a signed update, so it is for configure tests only.
    """
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    public = ec.generate_private_key(ec.SECP256R1()).public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    return {
        'board_revision': 1,
        'key_id': 1,
        'public_key_sec1': public.hex(),
        'hardware_profile_id': 'waveshare_core2350b_16m8m',
        'firmware_profile_id': 'device_profile_basic',
        'driver_pack_id': 'base',
        'driver_pack_contract_version': '1',
    }


def run_ota_test_policy(args, report):
    target = Path(args.output).expanduser().resolve()
    if target.exists():
        raise ToolError(f'Refusing to overwrite existing file {target}')
    with open(target, 'x', encoding='utf-8') as handle:
        json.dump(ota_test_policy(), handle)
    report.check('test OTA policy written', True, f'{target} (throwaway key, configure tests only)')


async def run_cert_connect(args, report):
    """P4: one connection with a given client certificate and an exact expected outcome.

    `--expect accepted` or the exact status, normally BadCertificateTimeInvalid.
    Any other failure (timeout, refused connection, wrong password, untrusted
    certificate) fails the check, so a missing device can never pass.
    """
    password = report.secret(secret_from_env('OPCUA_CERT_PASSWORD', f'Password for {args.username}: '))
    session, status = await try_login(args, args.username, password,
                                      client_cert=args.client_cert, client_key=args.client_key)
    accepted = session is not None
    detail = 'accepted' if accepted else f'rejected with {status}'
    if session is not None:
        try:
            detail += f'; ClockQuality={await session.read_value(NODE_CLOCK_QUALITY)}'
        except StatusError as exc:
            detail += f'; ClockQuality unreadable ({exc.name})'
        finally:
            await session.close()
    ok = accepted if args.expect == 'accepted' else (not accepted and status == args.expect)
    report.check(f'connection: expected {args.expect}', ok, detail)
    if ok and not accepted:
        report.check('confirm on the device', True,
                     'also record the matching "certificate-validity" audit entry (dump_audit_journal.py)')


# ------------------------------------------------------ commissioning ------

async def admin_snapshot(args, admin_password):
    """(state, boot) from a fresh session: opening and closing the window
    restarts the server.  boot is the monotonic() time the device booted."""
    session, status = await try_login(args, args.admin_user, admin_password)
    if session is None:
        raise StatusError(status)
    try:
        state = (await trust_state(session)).get('commissioningState')
        uptime = await session.read_value(UPTIME_NODE)
        return state, monotonic() - float(uptime)
    finally:
        await session.close()


async def admin_state(args, admin_password):
    return (await admin_snapshot(args, admin_password))[0]


async def timed_state(args, admin_password):
    """(state, read start, read end, boot); an unreachable device is a state too."""
    start = monotonic()
    try:
        state, boot = await admin_snapshot(args, admin_password)
    except StatusError as exc:
        state, boot = f'unreachable ({exc.name})', None
    return state, start, monotonic(), boot


def same_boot(boot, baseline):
    return boot is not None and baseline is not None and abs(boot - baseline) <= BOOT_TOLERANCE_S


def boot_detail(boot, baseline):
    if boot is None:
        return 'boot unknown'
    return 'same boot' if same_boot(boot, baseline) else f'device rebooted ({boot - baseline:+.0f} s)'


async def admin_call(args, admin_password, object_id, method_id):
    session, status = await try_login(args, args.admin_user, admin_password)
    if session is None:
        raise StatusError(status)
    try:
        return await session.call(object_id, method_id)
    finally:
        await session.close()


async def wait_for_state(args, admin_password, wanted, deadline):
    """Poll until @p wanted or the absolute @p deadline: (state, read start, read end, boot)."""
    while True:
        state, start, end, boot = await timed_state(args, admin_password)
        if state == wanted or monotonic() >= deadline:
            return state, start, end, boot
        await sleep(max(0.0, min(args.poll, deadline - monotonic())))


async def run_commissioning(args, report, admin_password):
    """Role check, open, no extension, close by Exit / expiry / reboot.

    The cleanup closes the window only if this run sent an Enter (a
    non-compliant role may have opened it, or a lost response hides the
    outcome); a window found open at the start belongs to someone else and
    is never touched.
    """
    users = BenchUsers(report)
    entered = False
    try:
        admin, status = await try_login(args, args.admin_user, admin_password)
        if not report.check('admin login', admin is not None, status if admin is None else 'accepted'):
            return
        accounts = {}
        try:
            state = (await trust_state(admin)).get('commissioningState')
            if not report.check('window closed at start', state == STATE_STRICT, state):
                return
            for role in ('Viewer', 'Operator', 'Service'):
                password = report.secret(bench_password())
                name, added = await users.add(admin, role.lower(), password, role)
                if report.check(f'create {role} bench user', added, name):
                    accounts[role] = (name, password)
        finally:
            await admin.close()

        for role, (name, password) in accounts.items():
            session, status = await try_login(args, name, password)
            if not report.check(f'{role} login', session is not None, status):
                continue
            try:
                entered = True
                await expect_status(report, f'{role} EnterCommissioningMode refused',
                                    session.call(COMMISSIONING_OBJECT, METHOD_ENTER_COMMISSIONING), DENIED)
            finally:
                await session.close()
        state = await admin_state(args, admin_password)
        report.check('window still closed', state == STATE_STRICT, state)

        enter_started = monotonic()
        entered = True
        await expect_status(report, 'Admin EnterCommissioningMode',
                            admin_call(args, admin_password, COMMISSIONING_OBJECT, METHOD_ENTER_COMMISSIONING), True)
        enter_returned = monotonic()
        state, _, _, baseline = await wait_for_state(args, admin_password, STATE_OPEN,
                                                     monotonic() + args.restart_timeout)
        if not report.check('window open', state == STATE_OPEN and baseline is not None, state):
            return
        # Every later verdict also requires the boot seen here: a device
        # reboot closes the RAM-only window, and a later Enter would reopen
        # it, so neither may pass as expiry, Exit or "already open".
        if args.reenter_after > 0:
            await sleep(args.reenter_after)
            state, _, _, boot = await timed_state(args, admin_password)
            report.check('window still open before second Enter, no reboot',
                         state == STATE_OPEN and same_boot(boot, baseline),
                         f'{state}, {boot_detail(boot, baseline)}')
            await expect_status(report, 'second EnterCommissioningMode (already open)',
                                admin_call(args, admin_password, COMMISSIONING_OBJECT, METHOD_ENTER_COMMISSIONING),
                                True)
            state, _, _, boot = await timed_state(args, admin_password)
            report.check('second Enter kept the window, no reboot',
                         state == STATE_OPEN and same_boot(boot, baseline),
                         f'{state}, {boot_detail(boot, baseline)}')

        if args.wait_expiry:
            # The device opened between enter_started and enter_returned, so a
            # compliant window is open until at least enter_started + 900 s.
            await sleep(max(0.0, enter_started + COMMISSIONING_WINDOW_S - args.open_tolerance - monotonic()))
            state, read_start, read_end, boot = await timed_state(args, admin_password)
            report.check('window still open just before 900 s', state == STATE_OPEN and same_boot(boot, baseline),
                         f'{state}, {boot_detail(boot, baseline)}; read {read_start - enter_started:.0f}-{read_end - enter_started:.0f} s after '
                         f'Enter, so open for at least {read_start - enter_returned:.0f} s')
            deadline = enter_returned + COMMISSIONING_WINDOW_S + args.expiry_margin
            state, _, read_end, boot = await wait_for_state(args, admin_password, STATE_STRICT, deadline)
            report.check('window closed by expiry, not extended',
                         state == STATE_STRICT and read_end <= deadline and same_boot(boot, baseline),
                         f'{state}, {boot_detail(boot, baseline)}, seen {read_end - enter_returned:.0f} s after Enter returned '
                         f'(limit {COMMISSIONING_WINDOW_S}+{args.expiry_margin:.0f} s)')
        elif args.reboot:
            state, _, _, boot = await timed_state(args, admin_password)
            if not report.check('window open before Reboot, no reboot yet',
                                state == STATE_OPEN and same_boot(boot, baseline),
                                f'{state}, {boot_detail(boot, baseline)}'):
                return
            await expect_status(report, 'Reboot requested',
                                admin_call(args, admin_password, SYSTEM_OBJECT, METHOD_REBOOT), True)
            await sleep(args.poll)
            state, _, _, boot = await wait_for_state(args, admin_password, STATE_STRICT,
                                                     monotonic() + args.restart_timeout)
            report.check('reboot closed the window',
                         state == STATE_STRICT and boot is not None and boot > baseline + BOOT_TOLERANCE_S,
                         f'{state}, {boot_detail(boot, baseline)}')
        else:
            await expect_status(report, 'Admin ExitCommissioningMode',
                                admin_call(args, admin_password, COMMISSIONING_OBJECT, METHOD_EXIT_COMMISSIONING),
                                True)
            state, _, _, boot = await wait_for_state(args, admin_password, STATE_STRICT,
                                                     monotonic() + args.restart_timeout)
            report.check('window closed by Exit, no reboot', state == STATE_STRICT and same_boot(boot, baseline),
                         f'{state}, {boot_detail(boot, baseline)}')
    finally:
        try:
            if entered and await admin_state(args, admin_password) == STATE_OPEN:
                await admin_call(args, admin_password, COMMISSIONING_OBJECT, METHOD_EXIT_COMMISSIONING)
                state, _, _, _ = await wait_for_state(args, admin_password, STATE_STRICT,
                                                      monotonic() + args.restart_timeout)
                report.check('cleanup close window', state == STATE_STRICT, state)
        except StatusError as exc:
            report.check('cleanup close window', False, f'status {exc.name}; close it manually')
        except Exception as exc:
            report.check('cleanup close window', False, f'{type(exc).__name__}; close it manually')
        finally:
            await users.cleanup(args, admin_password)


# --------------------------------------------------------------- CLI ------

def bounded(low, high, low_inclusive=False):
    """argparse type: a finite number in (low, high] (or [low, high]).

    The bounds keep each check able to fail: wider timing settings would let
    a non-compliant device pass (review N04, N06).
    """
    def parse(text):
        try:
            value = float(text)
        except ValueError:
            raise argparse.ArgumentTypeError(f'{text!r} is not a number') from None
        if not math.isfinite(value) or value > high or value < low or (value == low and not low_inclusive):
            raise argparse.ArgumentTypeError(
                f'{text} is outside {"[" if low_inclusive else "("}{low:g}, {high:g}]')
        return value
    return parse


def lockout_failures(text):
    """At least one failure must be followed by a probe-able backoff (review N04)."""
    try:
        value = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f'{text!r} is not an integer') from None
    lowest = next(n for n in range(1, 16) if expected_backoff_s(n) >= PROBE_MIN_BACKOFF_S)
    if not lowest <= value <= 10:
        raise argparse.ArgumentTypeError(f'--failures must be {lowest}..10: fewer failures probe no backoff')
    return value


def parse_args(argv=None):
    common = rotate_identity.build_common_parser()
    for action in common._actions:
        if action.dest in ('username', 'password'):
            action.help = argparse.SUPPRESS
    common.add_argument('--admin-user', default=FACTORY_USERNAME)
    common.add_argument('--report', help='Also write the JSON report to this path')
    destructive = argparse.ArgumentParser(add_help=False)
    destructive.add_argument('--test-state', action='store_true',
                             help='Required: confirms the device holds a disposable test state')

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('p1', parents=[common, destructive], help='P1: factory password flow (changes the admin password)')
    sub.add_parser('passwords', parents=[common, destructive], help='P2: password length bounds')
    lockout = sub.add_parser('lockout', parents=[common, destructive], help='P3: login backoff on a bench user')
    lockout.add_argument('--failures', type=lockout_failures, default=4,
                         help='Failures, 3..10 (default 4: probes the 4 s and 8 s backoffs)')
    lockout.add_argument('--margin', type=bounded(0, 5), default=1.5,
                         help='Seconds added to each expected backoff, (0, 5]')
    commissioning = sub.add_parser('commissioning', parents=[common, destructive], help='Commissioning window')
    mode = commissioning.add_mutually_exclusive_group()
    mode.add_argument('--wait-expiry', action='store_true', help='Wait for the 900 s expiry instead of Exit')
    mode.add_argument('--reboot', action='store_true', help='Close the window with a Reboot')
    commissioning.add_argument('--reenter-after', type=bounded(0, 600, low_inclusive=True), default=60.0,
                               help='Seconds before the second Enter, [0, 600] (0 skips it)')
    commissioning.add_argument('--poll', type=bounded(0, 30), default=10.0, help='(0, 30] s')
    commissioning.add_argument('--restart-timeout', type=bounded(0, 300), default=120.0, help='(0, 300] s')
    commissioning.add_argument('--expiry-margin', type=bounded(0, 60), default=EXPIRY_MARGIN_S,
                               help='Closure must be seen by 900 s plus this, (0, 60] s '
                                    '(covers the in-process server restart)')
    commissioning.add_argument('--open-tolerance', type=bounded(0, 20), default=10.0,
                               help='Read the open state this many seconds before 900 s, (0, 20] '
                                    '(longer than one session read)')

    generate = sub.add_parser('cert-generate', help='P4: create a valid, expired or not-yet-valid client certificate')
    generate.add_argument('kind', choices=['valid', 'expired', 'not-yet-valid'])
    generate.add_argument('certificate_path')
    generate.add_argument('private_key_path', help='Must be outside the repository')
    generate.add_argument('--application-uri', default=DEFAULT_CLIENT_URI)
    generate.add_argument('--report')
    policy = sub.add_parser('ota-test-policy', help='P6: write a public-only OTA policy for configure tests')
    policy.add_argument('output')
    policy.add_argument('--report')
    connect = sub.add_parser('cert-connect', parents=[common], help='P4: connect with one client certificate')
    connect.add_argument('--expect', required=True,
                         help='"accepted" or the exact rejection status, normally BadCertificateTimeInvalid')
    args = parser.parse_args(argv)
    if args.command == 'cert-connect' and not (args.username and (args.expect == 'accepted' or
                                                                  args.expect.startswith('Bad'))):
        parser.error('cert-connect needs --username and --expect accepted|Bad<status>')
    if args.command in DEVICE_COMMANDS and not (args.server_cert and args.client_cert and args.client_key):
        # Strict firmware refuses unencrypted endpoint discovery, and an
        # automatic client certificate is not in the device trust list.
        parser.error(f'{args.command} needs --server-cert, --client-cert and --client-key '
                     '(the trusted client certificate and the current server certificate)')
    if getattr(args, 'test_state', None) is False:
        parser.error(f'{args.command} changes device state: confirm a disposable test state with --test-state')
    return args


async def dispatch(args, report):
    if args.command == 'p1':
        await run_p1(args, report)
        return
    if args.command == 'cert-generate':
        run_cert_generate(args, report)
        return
    if args.command == 'ota-test-policy':
        run_ota_test_policy(args, report)
        return
    if args.command == 'cert-connect':
        await run_cert_connect(args, report)
        return
    admin_password = report.secret(secret_from_env('OPCUA_ADMIN_PASSWORD', f'Password for {args.admin_user}: '))
    handler = {'passwords': run_passwords, 'lockout': run_lockout, 'commissioning': run_commissioning}[args.command]
    await handler(args, report, admin_password)


def main(argv=None):
    args = parse_args(argv)
    report = Report(args.command)
    try:
        asyncio.run(dispatch(args, report))
    except StatusError as exc:
        report.check('run', False, f'status {exc.name}')
    except ToolError as exc:
        report.check('run', False, str(exc))
    except Exception as exc:  # type only: exception text may quote arguments or secrets
        report.check('run', False, f'{type(exc).__name__} (message not reported)')
    passed, text = report.render()
    if getattr(args, 'report', None):
        Path(args.report).write_text(text + '\n', encoding='utf-8')
    print(text)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
