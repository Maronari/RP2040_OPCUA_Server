#!/usr/bin/env python3
"""Host tests for verify_security_policy.py (stage 2 decisions B2-B5).

A fake device implements the documented policy (P1 latch, P2 lengths, P3
doubling backoff, 900 s monotonic commissioning window, reboot) on a virtual
clock.  The tool must pass against it, fail (exit 1) against each injected
policy defect, refuse to run without --test-state, never print a password,
and delete its bench users even after a failure.  No asyncua or device needed.
Exits nonzero on any failure.
"""
from __future__ import annotations

import asyncio
import contextlib
import datetime as dt
import io
import json
import os
import pathlib
import stat
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "static" / "tools"))
import verify_security_policy as tool  # noqa: E402
from cryptography import x509  # noqa: E402

ADMIN_PASSWORD = "bench-admin-Secret-1"
RANK = {"Viewer": 0, "Operator": 1, "Service": 2, "Admin": 3}
REQUIRED = {
    tool.METHOD_ADD_USER: "Admin", tool.METHOD_CHANGE_PASSWORD: "Admin", tool.METHOD_DELETE_USER: "Admin",
    tool.METHOD_ENTER_COMMISSIONING: "Admin", tool.METHOD_EXIT_COMMISSIONING: "Admin",
    tool.METHOD_GET_TRUST_STATE: "Service", tool.METHOD_REBOOT: "Service",
}


class Device:
    def __init__(self, faults=(), admin_password="admin", fail_on=None, fail_on_nth=1, handshake=0.5,
                 fail_repeat=False):
        self.faults = set(faults)
        self.users = {"admin": [admin_password, "Admin"]}
        self.clock = 0.0
        self.failures = {}
        self.locked_until = {}
        self.window_until = None
        self.received = set()
        self.fail_on = fail_on
        self.fail_on_nth = fail_on_nth
        self.fail_repeat = fail_repeat  # fail the nth call and every later one
        self.handshake = handshake
        self.calls = []
        self.boot_at = 0.0
        self.unreachable_until = 0.0  # "restart-20": expiry rebuilds the server for 20 s
        self.pending_reboot = None  # "restart-reboots": a controlled restart ends in a hard reboot

    def expire(self):
        if self.pending_reboot is not None and self.clock >= self.pending_reboot:
            self.pending_reboot = None
            self.window_until = None
            self.boot_at = self.clock
        if self.window_until is not None and self.clock >= self.window_until:
            if "restart-20" in self.faults:
                self.unreachable_until = self.window_until + 20.0
            self.window_until = None

    def restart(self):
        if "restart-reboots" in self.faults and self.pending_reboot is None:
            self.pending_reboot = self.clock + 8.0

    def login(self, name, password, cost=None):
        # Secure channel and session activation; a prepared login pays only
        # the ActivateSession part here.
        self.clock += self.handshake if cost is None else cost
        self.received.add(password)
        self.expire()
        if "transport-timeout" in self.faults:
            raise tool.StatusError("TimeoutError")
        if self.clock < self.unreachable_until:
            raise tool.StatusError("ConnectionRefusedError")
        if self.clock < self.locked_until.get(name, 0.0):
            raise tool.StatusError(tool.DENIED)
        user = self.users.get(name)
        if user is None or user[0] != password:
            count = self.failures.get(name, 0) + 1
            self.failures[name] = count
            if "constant-2s" in self.faults:
                self.locked_until[name] = self.clock + 2
            elif "linear" in self.faults:
                self.locked_until[name] = self.clock + count
            elif "no-backoff" not in self.faults:
                self.locked_until[name] = self.clock + min(2 ** (count - 1), 32)
            raise tool.StatusError(tool.DENIED)
        self.failures[name] = 0
        return FakeSession(self, name, user[1], factory=(password == "admin"))

    def reboot(self):
        if "reboot-keeps-window" not in self.faults:
            self.window_until = None
        if "reboot-not-reset" not in self.faults:
            self.boot_at = self.clock
        self.failures.clear()
        self.locked_until.clear()


class FakeSession:
    def __init__(self, device, name, role, factory):
        self.device, self.name, self.role, self.factory = device, name, role, factory

    def factory_now(self):
        if "p1-not-latched" in self.device.faults:
            return self.device.users.get(self.name, ["", ""])[0] == "admin"
        return self.factory

    def allowed(self, method_id):
        required = REQUIRED[method_id]
        if "operator-commissions" in self.device.faults and method_id == tool.METHOD_ENTER_COMMISSIONING:
            required = "Operator"
        if RANK[self.role] < RANK[required]:
            return False
        if required == "Admin" and method_id != tool.METHOD_CHANGE_PASSWORD and self.factory_now() \
                and "no-p1" not in self.device.faults:
            return False
        return True

    async def user_executable(self, method_id):
        return self.allowed(method_id)

    async def read_value(self, node_id):
        if node_id == tool.UPTIME_NODE:
            self.device.expire()
            return int(self.device.clock - self.device.boot_at)
        return "GOOD"

    def length_ok(self, password, method):
        faults = self.device.faults
        lenient = "p2-accepts-7" in faults or f"p2-{method}-accepts-7" in faults
        return (7 if lenient else 8) <= len(password.encode()) <= 128

    async def call(self, object_id, method_id, *inputs):
        device = self.device
        device.calls.append(method_id)
        device.expire()
        if device.fail_on == method_id:
            device.fail_on_nth -= 1
            if device.fail_on_nth == 0 or (device.fail_repeat and device.fail_on_nth < 0):
                # Carries a password, as a careless exception text might.
                raise RuntimeError(f"injected transport failure {inputs[1:2]}")
        if method_id == tool.METHOD_ADD_USER:
            device.received.add(inputs[1])
        elif method_id == tool.METHOD_CHANGE_PASSWORD:
            device.received.update(inputs[1:])
        if not self.allowed(method_id):
            raise tool.StatusError(tool.DENIED)
        if method_id == tool.METHOD_ADD_USER:
            name, password, role = inputs
            if name in device.users or not self.length_ok(password, "add"):
                return False
            device.users[name] = [password, role]
            return True
        if method_id == tool.METHOD_CHANGE_PASSWORD:
            name, old, new = inputs
            user = device.users.get(name)
            if user is None or (old and user[0] != old) or not self.length_ok(new, "change") or new == "admin":
                return False
            user[0] = new
            return True
        if method_id == tool.METHOD_DELETE_USER:
            return device.users.pop(inputs[0], None) is not None
        if method_id == tool.METHOD_GET_TRUST_STATE:
            state = tool.STATE_OPEN if device.window_until is not None else tool.STATE_STRICT
            return json.dumps({"commissioningState": state})
        if method_id == tool.METHOD_ENTER_COMMISSIONING:
            if device.window_until is None or "extends" in device.faults:
                length = next((int(f.split("-")[1]) for f in device.faults if f.startswith("window-")),
                              tool.COMMISSIONING_WINDOW_S)
                device.window_until = device.clock + length
                device.restart()
            return True
        if method_id == tool.METHOD_EXIT_COMMISSIONING:
            if device.window_until is not None:
                device.restart()
            device.window_until = None
            return True
        if method_id == tool.METHOD_REBOOT:
            device.reboot()
            return True
        raise AssertionError(method_id)

    async def close(self):
        return None


DEVICE = Device()


class FakeSessionFactory:
    @staticmethod
    async def open(args, username, password, client_cert=None, client_key=None):
        if client_cert is not None and "expired" in str(client_cert) and "transport-timeout" not in DEVICE.faults:
            DEVICE.clock += 0.5
            raise tool.StatusError("BadCertificateTimeInvalid")
        return DEVICE.login(username, password)


class FakePreparedLogin:
    ACTIVATE_S = 0.3

    def __init__(self, username, password):
        self.username, self.password = username, password

    @classmethod
    async def prepare(cls, args, username, password):
        if "transport-timeout" in DEVICE.faults:
            DEVICE.clock += DEVICE.handshake
            raise tool.StatusError("TimeoutError")
        DEVICE.clock += max(0.0, DEVICE.handshake - cls.ACTIVATE_S)
        return cls(username, password)

    async def activate(self):
        start = DEVICE.clock
        try:
            DEVICE.login(self.username, self.password, cost=self.ACTIVATE_S)
            status = "Good"
        except tool.StatusError as exc:
            status = exc.name
        return status == "Good", status, start, DEVICE.clock


async def fake_sleep(seconds):
    DEVICE.clock += max(0.0, seconds)


tool.SESSION = FakeSessionFactory
tool.PREPARED_LOGIN = FakePreparedLogin
tool.sleep = fake_sleep
tool.monotonic = lambda: DEVICE.clock


def run(argv, device, env=None):
    global DEVICE
    DEVICE = device
    saved = dict(os.environ)
    os.environ.update(env or {})
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            try:
                code = tool.main(argv)
            except SystemExit as exc:
                code = exc.code
    finally:
        os.environ.clear()
        os.environ.update(saved)
    return code, out.getvalue()


# Paths only: the fake device does not read them (session_options is tested separately).
def certificate_without_uri() -> bytes:
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "no-uri")])
    now = dt.datetime.now(dt.timezone.utc)
    return (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(x509.random_serial_number()).not_valid_before(now)
            .not_valid_after(now + dt.timedelta(days=1)).sign(key, hashes.SHA256())
            .public_bytes(serialization.Encoding.DER))


URL = ["opc.tcp://192.0.2.10:4840", "--no-auto-client-cert", "--server-cert", "server.der",
       "--client-cert", "client.der", "--client-key", "client.key"]
ENV = {"OPCUA_ADMIN_PASSWORD": ADMIN_PASSWORD, "OPCUA_NEW_ADMIN_PASSWORD": ADMIN_PASSWORD}


def main() -> int:
    failures: list[str] = []

    def expect(label, argv, device, code_wanted, env=ENV):
        code, out = run(argv, device, env)
        leaked = sorted(p for p in device.received if p not in ("admin", "") and p in out)
        if code != code_wanted:
            failures.append(f"{label}: exit {code}, expected {code_wanted}\n{out[-1500:]}")
        if leaked:
            failures.append(f"{label}: password printed")
        bench = [name for name in device.users if name.startswith(tool.BENCH_PREFIX)]
        if bench:
            failures.append(f"{label}: bench users left behind: {bench}")
        return out

    compliant = [
        ("p1", ["p1", *URL, "--test-state"], Device()),
        ("passwords", ["passwords", *URL, "--test-state"], Device(admin_password=ADMIN_PASSWORD)),
        ("lockout", ["lockout", *URL, "--test-state"], Device(admin_password=ADMIN_PASSWORD)),
        ("lockout 6 failures", ["lockout", *URL, "--test-state", "--failures", "6"], Device(admin_password=ADMIN_PASSWORD)),
        # Reference board: channel + session take 4-6 s, ActivateSession ~0.3 s.
        # Timing the whole login made the 4 s probe inconclusive (2026-12-13).
        ("lockout, 5 s handshake", ["lockout", *URL, "--test-state"],
         Device(admin_password=ADMIN_PASSWORD, handshake=5.0)),
        ("commissioning exit", ["commissioning", *URL, "--test-state"], Device(admin_password=ADMIN_PASSWORD)),
        ("commissioning expiry", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(admin_password=ADMIN_PASSWORD)),
        # 20 s per session: the open read still ends before 900 s, closure is seen in time.
        ("commissioning expiry, slow sessions", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(admin_password=ADMIN_PASSWORD, handshake=20.0)),
        ("commissioning reboot", ["commissioning", *URL, "--test-state", "--reboot"],
         Device(admin_password=ADMIN_PASSWORD)),
        # Reference board 2026-12-17/18: the expiry rebuild refuses reads for
        # ~20 s and a session takes ~3.5 s; the default margin must pass it.
        ("commissioning expiry, 20 s restart", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"restart-20"}, admin_password=ADMIN_PASSWORD, handshake=3.5)),
    ]
    for label, argv, device in compliant:
        out = expect(f"compliant {label}", argv, device, 0)
        if '"passed": true' not in out:
            failures.append(f"compliant {label}: report not passed")
    if tool.DEFAULT_CLIENT_URI != "urn:example.org:FreeOpcUa:opcua-asyncio":
        failures.append("DEFAULT_CLIENT_URI is not asyncua's default client ApplicationUri")
    try:
        from asyncua import Client
    except ImportError:
        pass
    else:
        if Client("opc.tcp://127.0.0.1:4840").application_uri != tool.DEFAULT_CLIENT_URI:
            failures.append("DEFAULT_CLIENT_URI differs from the installed asyncua client default")
    if Device().users["admin"][0] != "admin":
        failures.append("fixture")

    defects = [
        ("P1 not latched", ["p1", *URL, "--test-state"], Device(faults={"p1-not-latched"})),
        ("P1 missing", ["p1", *URL, "--test-state"], Device(faults={"no-p1"})),
        ("P1 on a changed store", ["p1", *URL, "--test-state"], Device(admin_password=ADMIN_PASSWORD)),
        ("P2 accepts 7 bytes", ["passwords", *URL, "--test-state"],
         Device(faults={"p2-accepts-7"}, admin_password=ADMIN_PASSWORD)),
        ("P2 change accepts 7 bytes", ["p1", *URL, "--test-state"], Device(faults={"p2-accepts-7"})),
        ("P2 AddUser only accepts 7 bytes", ["passwords", *URL, "--test-state"],
         Device(faults={"p2-add-accepts-7"}, admin_password=ADMIN_PASSWORD)),
        ("P2 ChangePassword only accepts 7 bytes", ["passwords", *URL, "--test-state"],
         Device(faults={"p2-change-accepts-7"}, admin_password=ADMIN_PASSWORD)),
        ("commissioning window too short", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"window-600"}, admin_password=ADMIN_PASSWORD)),
        # Review F06: a window only slightly short must fail too.
        ("commissioning window 870 s", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"window-870"}, admin_password=ADMIN_PASSWORD)),
        # Review F06: closure seen only by a read that ends after the deadline.
        ("commissioning closed late, slow sessions", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"window-950"}, admin_password=ADMIN_PASSWORD, handshake=20.0)),
        ("commissioning extended, 20 s restart", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"extends", "restart-20"}, admin_password=ADMIN_PASSWORD, handshake=3.5)),
        # Review F05: every step of the doubling series is probed.
        ("P3 constant 2 s backoff", ["lockout", *URL, "--test-state"],
         Device(faults={"constant-2s"}, admin_password=ADMIN_PASSWORD)),
        ("P3 linear backoff", ["lockout", *URL, "--test-state"],
         Device(faults={"linear"}, admin_password=ADMIN_PASSWORD)),
        ("P3 constant 2 s backoff, 5 s handshake", ["lockout", *URL, "--test-state"],
         Device(faults={"constant-2s"}, admin_password=ADMIN_PASSWORD, handshake=5.0)),
        ("P3 linear backoff, 5 s handshake", ["lockout", *URL, "--test-state"],
         Device(faults={"linear"}, admin_password=ADMIN_PASSWORD, handshake=5.0)),
        # Review F02: a transport failure on the second AddUser still cleans up.
        ("commissioning AddUser failure", ["commissioning", *URL, "--test-state"],
         Device(admin_password=ADMIN_PASSWORD, fail_on=tool.METHOD_ADD_USER, fail_on_nth=2)),
        ("lockout device unreachable", ["lockout", *URL, "--test-state"],
         Device(faults={"transport-timeout"}, admin_password=ADMIN_PASSWORD)),
        ("P3 no backoff", ["lockout", *URL, "--test-state"],
         Device(faults={"no-backoff"}, admin_password=ADMIN_PASSWORD)),
        ("commissioning extended", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"extends"}, admin_password=ADMIN_PASSWORD)),
        ("Operator commissions", ["commissioning", *URL, "--test-state"],
         Device(faults={"operator-commissions"}, admin_password=ADMIN_PASSWORD)),
        ("reboot keeps window", ["commissioning", *URL, "--test-state", "--reboot"],
         Device(faults={"reboot-keeps-window"}, admin_password=ADMIN_PASSWORD)),
        # 2026-12-13 bench: every controlled restart ended in the 8 s
        # hard-reboot fallback, which closed the window; a later Enter
        # reopened it.  None of the three modes may pass that device.
        ("restart reboots, Exit", ["commissioning", *URL, "--test-state"],
         Device(faults={"restart-reboots"}, admin_password=ADMIN_PASSWORD)),
        ("restart reboots, expiry", ["commissioning", *URL, "--test-state", "--wait-expiry"],
         Device(faults={"restart-reboots"}, admin_password=ADMIN_PASSWORD)),
        ("restart reboots, Reboot", ["commissioning", *URL, "--test-state", "--reboot"],
         Device(faults={"restart-reboots"}, admin_password=ADMIN_PASSWORD)),
        ("restart reboots, no second Enter", ["commissioning", *URL, "--test-state", "--wait-expiry",
                                               "--reenter-after", "0"],
         Device(faults={"restart-reboots"}, admin_password=ADMIN_PASSWORD)),
        ("Reboot closes the window without rebooting", ["commissioning", *URL, "--test-state", "--reboot"],
         Device(faults={"reboot-not-reset"}, admin_password=ADMIN_PASSWORD)),
        ("wrong admin password", ["passwords", *URL, "--test-state"], Device(admin_password="other-password")),
        ("transport failure mid-run", ["passwords", *URL, "--test-state"],
         Device(admin_password=ADMIN_PASSWORD, fail_on=tool.METHOD_CHANGE_PASSWORD)),
    ]
    for label, argv, device in defects:
        out = expect(f"defect {label}", argv, device, 1)
        if '"passed": false' not in out:
            failures.append(f"defect {label}: report not marked failed")

    # The P1 run actually changed the password and the fake saw both sessions restricted.
    device = Device()
    run(["p1", *URL, "--test-state"], device, ENV)
    if device.users["admin"][0] != ADMIN_PASSWORD:
        failures.append("p1 did not change the admin password")

    # Window still open after a failure is closed by the cleanup.
    device = Device(faults={"extends"}, admin_password=ADMIN_PASSWORD)
    run(["commissioning", *URL, "--test-state", "--wait-expiry"], device, ENV)
    if device.window_until is not None:
        failures.append("cleanup left the commissioning window open")

    # Review N03: a failing cleanup step never stops the rest of the cleanup.
    for nth in (1, 2, 3):
        device = Device(admin_password=ADMIN_PASSWORD, fail_on=tool.METHOD_DELETE_USER, fail_on_nth=nth)
        code, out = run(["commissioning", *URL, "--test-state"], device, ENV)
        left = [name for name in device.users if name.startswith(tool.BENCH_PREFIX)]
        if code != 1 or len(left) != 1 or f"delete {left}" not in out:
            failures.append(f"DeleteUser failure {nth}: exit {code}, left {left}, must be 1 and listed")
    device = Device(admin_password=ADMIN_PASSWORD, fail_on=tool.METHOD_GET_TRUST_STATE, fail_on_nth=3,
                    fail_repeat=True)
    out = expect("GetTrustState fails during the run and the cleanup", ["commissioning", *URL, "--test-state"],
                 device, 1)
    if "cleanup close window" not in out or "close it manually" not in out:
        failures.append("a failed window cleanup must be reported")

    # Review N05: a window opened by someone else is never closed by the tool.
    device = Device(admin_password=ADMIN_PASSWORD)
    device.window_until = 10_000.0
    expect("window already open", ["commissioning", *URL, "--test-state"], device, 1)
    if device.window_until is None or tool.METHOD_EXIT_COMMISSIONING in device.calls \
            or tool.METHOD_ENTER_COMMISSIONING in device.calls:
        failures.append("the tool changed a commissioning window it did not open")
    # ... but one this run opened is closed by the cleanup when the run's Exit fails.
    for label, faults, fail_on, nth in (
            ("own window", (), tool.METHOD_EXIT_COMMISSIONING, 1),
            ("Operator opened it, Exit fails", ("operator-commissions",), tool.METHOD_EXIT_COMMISSIONING, 1),
            # The run stops before the admin Enter: only the role's Enter opened it.
            ("Operator opened it, run stops", ("operator-commissions",), tool.METHOD_GET_TRUST_STATE, 2)):
        device = Device(faults=set(faults), admin_password=ADMIN_PASSWORD, fail_on=fail_on, fail_on_nth=nth)
        expect(f"Exit fails, {label}", ["commissioning", *URL, "--test-state"], device, 1)
        if device.window_until is not None:
            failures.append(f"{label}: a window opened during the run was left open")

    # Review N04 and N06: settings that would let a defect pass are usage errors.
    expect("lockout without backoff, 3 failures", ["lockout", *URL, "--test-state", "--failures", "3"],
           Device(faults={"no-backoff"}, admin_password=ADMIN_PASSWORD), 1)
    for extra in (["lockout", "--failures", "1"], ["lockout", "--failures", "2"], ["lockout", "--failures", "11"],
                  ["lockout", "--margin", "0"], ["lockout", "--margin", "nan"],
                  ["commissioning", "--open-tolerance", "100"], ["commissioning", "--open-tolerance", "inf"],
                  ["commissioning", "--open-tolerance", "0"], ["commissioning", "--poll", "0"],
                  ["commissioning", "--poll", "-1"], ["commissioning", "--expiry-margin", "1e9"],
                  ["commissioning", "--restart-timeout", "nan"], ["commissioning", "--reenter-after", "-1"]):
        device = Device(admin_password=ADMIN_PASSWORD)
        code, out = run([extra[0], *URL, "--test-state", *extra[1:]], device, ENV)
        if code != 2 or device.calls:
            failures.append(f"{' '.join(extra)} must be a usage error (exit {code})")
    expect("870 s window, widest tolerance", ["commissioning", *URL, "--test-state", "--wait-expiry",
                                               "--open-tolerance", "20"],
           Device(faults={"window-870"}, admin_password=ADMIN_PASSWORD), 1)

    # Review N02: secret forms that are already escaped never pass.
    secret_value = 'q"b\\s\nend-Secret'
    for label, shown in (("repr", repr(secret_value)), ("JSON-escaped", json.dumps(secret_value)),
                         ("repr in a tuple", repr((secret_value,))), ("twice JSON-escaped",
                                                                      json.dumps(json.dumps(secret_value)))):
        report = tool.Report("x")
        report.secret(secret_value)
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            ok = report.check("x", True, f"error {shown}")
        passed, text = report.render()
        if ok or passed or "end-Secret" in printed.getvalue() or "end-Secret" in text:
            failures.append(f"{label} form of a secret leaked or passed")

    # Guards: --test-state, short new password, missing secret without a terminal.
    for label, argv in (("p1", ["p1", *URL]), ("passwords", ["passwords", *URL]),
                        ("lockout", ["lockout", *URL]), ("commissioning", ["commissioning", *URL])):
        device = Device(admin_password=ADMIN_PASSWORD)
        code, out = run(argv, device, ENV)
        if code != 2 or "--test-state" not in out or device.calls or device.received:
            failures.append(f"{label} ran without --test-state (exit {code})")
    device = Device()
    code, out = run(["p1", *URL, "--test-state"], device, {"OPCUA_NEW_ADMIN_PASSWORD": "short7!"})
    if code != 1 or device.received or "at least 8 bytes" not in out:
        failures.append("p1 accepted a new password shorter than 8 bytes")
    device = Device(admin_password=ADMIN_PASSWORD)
    env = {key: value for key, value in os.environ.items() if not key.startswith("OPCUA_")}
    saved = dict(os.environ)
    os.environ.clear()
    os.environ.update(env)
    try:
        code, out = run(["passwords", *URL, "--test-state"], device, {})
    finally:
        os.environ.clear()
        os.environ.update(saved)
    if code != 1 or device.received:
        failures.append("missing OPCUA_ADMIN_PASSWORD without a terminal must fail before contacting the device")

    # A transport error whose text carries a password is scrubbed (run-level path).
    device = Device(admin_password=ADMIN_PASSWORD, fail_on=tool.METHOD_ADD_USER, fail_on_nth=2)
    code, out = run(["passwords", *URL, "--test-state"], device, ENV)
    if code != 1 or any(p in out for p in device.received if p not in ("admin", "")) \
            or "RuntimeError (message not reported)" not in out:
        failures.append("exception text with a password reached the output")

    # Report redaction is fail-closed.
    report = tool.Report("x")
    report.secret("leaky-secret-123")
    report.check("detail", True, "contains leaky-secret-123")
    passed, text = report.render()
    if passed or "leaky-secret-123" in text:
        failures.append("report leaked a secret or passed")
    if tool.Report("empty").render()[0]:
        failures.append("an empty report must not pass")

    # P4 fixtures and connection classification.
    with tempfile.TemporaryDirectory(prefix="v061-bench-certs-") as directory:
        out_dir = pathlib.Path(directory)
        now = dt.datetime.now(dt.timezone.utc)
        for kind in ("valid", "expired", "not-yet-valid"):
            cert, key = out_dir / f"{kind}.crt.der", out_dir / f"{kind}.key.der"
            code, out = run(["cert-generate", kind, str(cert), str(key)], Device())
            if code != 0:
                failures.append(f"cert-generate {kind} failed: {out}")
                continue
            parsed = x509.load_der_x509_certificate(cert.read_bytes())
            valid_now = parsed.not_valid_before_utc <= now <= parsed.not_valid_after_utc
            if valid_now != (kind == "valid") or \
                    (kind == "expired" and parsed.not_valid_after_utc >= now) or \
                    (kind == "not-yet-valid" and parsed.not_valid_before_utc <= now):
                failures.append(f"cert-generate {kind}: wrong validity period")
            uris = parsed.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
            if uris.get_values_for_type(x509.UniformResourceIdentifier) != [tool.DEFAULT_CLIENT_URI]:
                failures.append(f"cert-generate {kind}: client URI SAN wrong")
            if os.name == "posix" and stat.S_IMODE(key.stat().st_mode) != 0o600:
                failures.append(f"cert-generate {kind}: key not 0600")
        code, _ = run(["cert-generate", "valid", str(out_dir / "x.der"),
                       str(ROOT / "static" / "tools" / "bench.key.der")], Device())
        if code != 1 or (ROOT / "static" / "tools" / "bench.key.der").exists():
            failures.append("cert-generate wrote a key inside the repository")
        # P6 policy: exactly the seven fields and values ota_release_policy.cmake accepts.
        policy_path = out_dir / "ota-policy.json"
        code, out = run(["ota-test-policy", str(policy_path)], Device())
        policy = json.loads(policy_path.read_text(encoding="utf-8")) if code == 0 else {}
        cmake = (ROOT / "ota" / "cmake" / "ota_release_policy.cmake").read_text(encoding="utf-8")
        key = policy.get("public_key_sec1", "")
        if code != 0 or len(policy) != 7 or len(key) != 130 or not key.startswith("04") or \
                any(f'"{policy.get(field)}"' not in cmake for field in
                    ("hardware_profile_id", "firmware_profile_id", "driver_pack_id", "driver_pack_contract_version")) \
                or not (isinstance(policy.get("board_revision"), int) and isinstance(policy.get("key_id"), int)):
            failures.append(f"ota-test-policy does not satisfy ota_release_policy.cmake: {policy}")
        if run(["ota-test-policy", str(policy_path)], Device())[0] != 1:
            failures.append("ota-test-policy overwrote an existing file")
        connect = ["cert-connect", *URL, "--username", "admin", "--client-key", "k.der"]
        cert_env = {"OPCUA_CERT_PASSWORD": ADMIN_PASSWORD}
        time_invalid = "BadCertificateTimeInvalid"
        for label, cert, wanted, faults, password, code_wanted in (
            ("valid accepted", "valid.crt.der", "accepted", (), ADMIN_PASSWORD, 0),
            ("expired refused as expected", "expired.crt.der", time_invalid, (), ADMIN_PASSWORD, 0),
            ("expired but expected accepted", "expired.crt.der", "accepted", (), ADMIN_PASSWORD, 1),
            ("valid but expected refused", "valid.crt.der", time_invalid, (), ADMIN_PASSWORD, 1),
            # Review F01: a failure for another reason never passes.
            ("expired, other status expected", "expired.crt.der", "BadCertificateUntrusted", (), ADMIN_PASSWORD, 1),
            ("device unreachable", "expired.crt.der", time_invalid, ("transport-timeout",), ADMIN_PASSWORD, 1),
            ("wrong password", "valid.crt.der", time_invalid, (), "not-the-password", 1),
        ):
            code, out = run([*connect, "--client-cert", cert, "--expect", wanted],
                            Device(faults=set(faults), admin_password=ADMIN_PASSWORD),
                            {"OPCUA_CERT_PASSWORD": password})
            if code != code_wanted:
                failures.append(f"cert-connect {label}: exit {code}\n{out[-800:]}")
        for argv in (["cert-connect", URL[0], "--username", "admin", "--expect", "accepted"],
                     [*connect, "--client-cert", "c.der", "--expect", "rejected"],
                     # Review F04: device commands need the trusted certificates explicitly.
                     ["passwords", URL[0], "--test-state"],
                     ["p1", URL[0], "--test-state", "--client-cert", "c", "--client-key", "k"]):
            code, out = run(argv, Device(), cert_env)
            if code != 2:
                failures.append(f"usage error expected for {argv[:3]}: exit {code}")

        # Review F09: the session ApplicationUri follows the client certificate.
        cert_path, key_path = out_dir / "uri.crt.der", out_dir / "uri.key.der"
        run(["cert-generate", "valid", str(cert_path), str(key_path), "--application-uri", "urn:bench:client"], Device())
        options = tool.session_options(tool.parse_args(["cert-connect", *URL, "--username", "admin",
                                                        "--expect", "accepted"]),
                                       "admin", "pw", cert_path, key_path)
        if options.client_application_uri != "urn:bench:client" or options.client_cert != str(cert_path):
            failures.append("session_options must take the ApplicationUri from the client certificate")
        no_uri = out_dir / "no-uri.der"
        no_uri.write_bytes(certificate_without_uri())
        try:
            tool.session_options(options, "admin", "pw", no_uri, key_path)
            failures.append("a client certificate without URI SAN must be refused")
        except ValueError:
            pass

        # Bench 2026-12-13: the real session factory hands session_options() to
        # connect_client unchanged (it raised TypeError before any connection).
        seen = []

        async def fake_connect(connect_args, server_cert_override=None):
            seen.append(connect_args)
            return object()

        real_connect = tool.rotate_identity.connect_client
        tool.rotate_identity.connect_client = fake_connect
        try:
            asyncio.run(tool.AsyncuaSession.open(options, "admin", "pw", cert_path, key_path))
        except Exception as exc:  # noqa: BLE001 - any failure here is the defect
            failures.append(f"AsyncuaSession.open must pass session options through: {exc!r}")
        finally:
            tool.rotate_identity.connect_client = real_connect
        if len(seen) != 1 or getattr(seen[0], "client_application_uri", None) != "urn:bench:client" or \
                getattr(seen[0], "username", None) != "admin":
            failures.append("AsyncuaSession.open must connect once with the session options")

        # Bench 2026-12-13: a non-Good read status (ClockQuality Uncertain while
        # time is untrusted) must become StatusError, not abort cert-connect.
        class UncertainRead(Exception):
            code = 0x40000000  # Uncertain

        class UncertainNode:
            async def read_value(self):
                raise UncertainRead()

        class UncertainClient:
            def get_node(self, node_id):
                return UncertainNode()

        try:
            asyncio.run(tool.AsyncuaSession(UncertainClient()).read_value(tool.NODE_CLOCK_QUALITY))
            failures.append("read_value must raise StatusError for a non-Good status")
        except tool.StatusError:
            pass
        except Exception as exc:  # noqa: BLE001 - the defect: the raw client error escapes
            failures.append(f"read_value must map a non-Good status to StatusError, got {exc!r}")

    # Review F03: secrets never reach the console, including JSON-escaped ones.
    for secret_value in ('plain-Secret-42', 'quote"and\\back\\slash', 'line\nbreak-secret'):
        report = tool.Report("x")
        report.secret(secret_value)
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            ok = report.check(f"name {secret_value}", True, f"detail {secret_value}")
        passed, text = report.render()
        if ok or passed or secret_value in printed.getvalue() or secret_value in text or \
                json.dumps(secret_value)[1:-1] in text:
            failures.append(f"secret {secret_value!r} leaked or the run passed")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print(f"verify_security_policy host suite: PASS ({len(compliant)} compliant runs, "
          f"{len(defects)} detected defects)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
