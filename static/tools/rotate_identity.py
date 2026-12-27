#!/usr/bin/env python3
"""Stage and apply device identity rotation over OPC UA maintenance methods."""

import argparse
import asyncio
import datetime
import getpass
import hashlib
import ipaddress
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

Client = None
ua = None
security_policies = None
setup_self_signed_certificate = None
ExtendedKeyUsageOID = None


def load_asyncua():
    global Client, ua, security_policies, setup_self_signed_certificate, ExtendedKeyUsageOID

    if Client is not None:
        return

    try:
        from asyncua import Client as imported_client, ua as imported_ua
        from asyncua.crypto import security_policies as imported_security_policies
        from asyncua.crypto.cert_gen import setup_self_signed_certificate as imported_setup_certificate
        from cryptography.x509.oid import ExtendedKeyUsageOID as imported_extended_key_usage_oid
    except ImportError:
        print('ERROR: asyncua library not installed')
        print(r'Install with: C:\Python312\python.exe -m pip install --user asyncua')
        sys.exit(1)

    Client = imported_client
    ua = imported_ua
    security_policies = imported_security_policies
    setup_self_signed_certificate = imported_setup_certificate
    ExtendedKeyUsageOID = imported_extended_key_usage_oid


DEFAULT_CHUNK_SIZE = 4096
DEFAULT_SCHEMA_VERSION = 1
DEFAULT_AUTO_CLIENT_CERT_DIR = 'rp2040_opcua_trust'
LEGACY_AUTO_CLIENT_CERT_DIRS = (
    'rp2040_opcua_client',
    'rp2040_opcua_ota',
    'rp2040_opcua_config',
)
IDENTITY_PACKAGE_MAGIC = 0x31444953
SECURITY_NODE_ID = 'ns=1;s=Device.Maintenance.Security'
SYSTEM_NODE_ID = 'ns=1;s=Device.Maintenance.System'
METHOD_GET_CERTIFICATE_STATE = 'ns=1;s=Device.Maintenance.Security.GetCertificateState'
METHOD_EXPORT_CERTIFICATE_METADATA = 'ns=1;s=Device.Maintenance.Security.ExportCertificateMetadata'
METHOD_BEGIN_IDENTITY_ROTATION = 'ns=1;s=Device.Maintenance.Security.BeginIdentityRotation'
METHOD_WRITE_IDENTITY_ROTATION_CHUNK = 'ns=1;s=Device.Maintenance.Security.WriteIdentityRotationChunk'
METHOD_ABORT_IDENTITY_ROTATION = 'ns=1;s=Device.Maintenance.Security.AbortIdentityRotation'
METHOD_VALIDATE_STAGED_IDENTITY = 'ns=1;s=Device.Maintenance.Security.ValidateStagedIdentity'
METHOD_APPLY_STAGED_IDENTITY = 'ns=1;s=Device.Maintenance.Security.ApplyStagedIdentity'
METHOD_REBOOT = 'ns=1;s=Device.Maintenance.Reboot'

# Outcomes reported by classify_identity_rotation(). Only CONFIRMED means the
# requested identity is the one the device serves and will keep serving.
OUTCOME_CONFIRMED = 'confirmed'
OUTCOME_PENDING = 'pending_confirmation'
OUTCOME_NOT_ACTIVE = 'not_active'
OUTCOME_UNAVAILABLE = 'unavailable'
DEFAULT_CONFIRMATION_POLL_INTERVAL_S = 5.0
# ApplicationUri follow-up U5 (docs/releases/v0.6.1-application-uri-design.md).
DEFAULT_GENERATED_VALIDITY_DAYS = 365
MAX_GENERATED_VALIDITY_DAYS = 3650
GENERATED_RSA_KEY_BITS = 2048
# Matches CONFIG_SERVICE_URI_MAX_LEN - 1: the device cannot hold a longer URI.
MAX_APPLICATION_URI_LENGTH = 63
REPOSITORY_ROOT = Path(__file__).resolve().parents[2]


def build_common_parser(server_url_optional=False):
    parser = argparse.ArgumentParser(add_help=False)
    if server_url_optional:
        parser.add_argument(
            '--server-url', dest='server_url',
            help='Read the ApplicationUri from this device (GetCertificateState)',
        )
    else:
        parser.add_argument('server_url', help='OPC UA endpoint, e.g. opc.tcp://192.168.1.100:4840')
    parser.add_argument('--username', default=os.getenv('OPCUA_USERNAME'), help='Username')
    parser.add_argument('--password', default=os.getenv('OPCUA_PASSWORD'), help='Password')
    parser.add_argument('--timeout', type=float, default=30.0, help='Client timeout in seconds')
    parser.add_argument('--client-cert', help='Client certificate for secure endpoint login')
    parser.add_argument('--client-key', help='Client private key for secure endpoint login')
    parser.add_argument('--server-cert', help='Server certificate path')
    parser.add_argument('--security-policy', default='Basic256Sha256', choices=['Basic256Sha256'])
    parser.add_argument('--security-mode', default='SignAndEncrypt', choices=['Sign', 'SignAndEncrypt'])
    parser.add_argument('--no-auto-client-cert', action='store_true')
    return parser


def parse_args():
    common = build_common_parser()
    parser = argparse.ArgumentParser(
        description='Inspect and rotate the device identity over OPC UA maintenance methods.'
    )
    subparsers = parser.add_subparsers(dest='command', required=True)

    status_parser = subparsers.add_parser('status', parents=[common], help='Read GetCertificateState()')
    status_parser.set_defaults(handler=run_status)

    metadata_parser = subparsers.add_parser(
        'metadata', parents=[common], help='Read ExportCertificateMetadata()'
    )
    metadata_parser.set_defaults(handler=run_metadata)

    import_parser = subparsers.add_parser(
        'import', parents=[common], help='Upload and apply a new certificate/private-key package'
    )
    import_parser.add_argument('certificate_path', help='Path to certificate file (DER or PEM)')
    import_parser.add_argument('private_key_path', help='Path to private key file (DER or PEM)')
    import_parser.add_argument('--chunk-size', type=int, default=DEFAULT_CHUNK_SIZE)
    import_parser.add_argument('--schema-version', type=int, default=DEFAULT_SCHEMA_VERSION)
    import_parser.add_argument('--skip-pre-status', action='store_true')
    import_parser.add_argument('--skip-post-status', action='store_true')
    import_parser.add_argument('--validate-only', action='store_true', help='Upload and validate, but do not apply')
    import_parser.add_argument(
        '--keep-staged',
        action='store_true',
        help='Keep the staged import session active after validate-only or failure',
    )
    import_parser.add_argument('--reboot-after-apply', action='store_true')
    import_parser.add_argument(
        '--wait-confirmation',
        type=float,
        metavar='SECONDS',
        help=(
            'With --reboot-after-apply: reconnect until the device reports the rotation '
            'confirmed or reverted, at most SECONDS; exits nonzero unless the new identity is confirmed'
        ),
    )
    import_parser.add_argument(
        '--write-package',
        help='Optional path to write the exact binary SID1 package that is sent to the device',
    )
    import_parser.add_argument(
        '--allow-uri-mismatch',
        action='store_true',
        help=(
            'Negative tests only: upload even when the certificate URI SAN does not carry the '
            "device ApplicationUri (the device still refuses it)"
        ),
    )
    import_parser.set_defaults(handler=run_import)

    generate_parser = subparsers.add_parser(
        'generate',
        parents=[build_common_parser(server_url_optional=True)],
        help='Create an RSA-2048 key and a self-signed certificate for the device ApplicationUri',
    )
    generate_parser.add_argument('certificate_path', help='Output DER certificate (must not exist)')
    generate_parser.add_argument(
        'private_key_path',
        help='Output DER private key (must not exist, must be outside the repository)',
    )
    generate_parser.add_argument(
        '--application-uri',
        help='Offline: URI to embed, e.g. urn:rp2-opcua:<serial>; otherwise read via --server-url',
    )
    generate_parser.add_argument('--common-name', help='Subject CN (default: derived from the URI)')
    generate_parser.add_argument('--dns', action='append', default=[], help='DNS SAN; repeatable')
    generate_parser.add_argument('--ip', action='append', default=[], help='IP address SAN; repeatable')
    generate_parser.add_argument('--days', type=int, default=DEFAULT_GENERATED_VALIDITY_DAYS)
    generate_parser.set_defaults(handler=run_generate)

    return parser.parse_args()


def resolve_default_server_cert():
    candidate = Path(__file__).resolve().parent.parent / 'certs' / 'server.crt.der'
    return candidate if candidate.is_file() else None


async def ensure_client_certificate(cert_path, key_path, app_uri):
    cert_path.parent.mkdir(parents=True, exist_ok=True)
    key_path.parent.mkdir(parents=True, exist_ok=True)
    await setup_self_signed_certificate(
        key_path,
        cert_path,
        app_uri=app_uri,
        host_name=socket.gethostname() or 'localhost',
        cert_use=[ExtendedKeyUsageOID.CLIENT_AUTH],
        subject_attrs={'organizationName': 'RP2040_OPCUA_Server'},
    )


def resolve_auto_client_certificate_paths():
    temp_root = Path(tempfile.gettempdir())

    for dirname in LEGACY_AUTO_CLIENT_CERT_DIRS:
        base_dir = temp_root / dirname
        client_cert = base_dir / 'client_cert.der'
        client_key = base_dir / 'client_key.pem'
        if client_cert.is_file() and client_key.is_file():
            return client_cert, client_key

    base_dir = temp_root / DEFAULT_AUTO_CLIENT_CERT_DIR
    return base_dir / 'client_cert.der', base_dir / 'client_key.pem'


async def configure_client_security(client, args):
    # No user name means an open channel, unless the caller asks for an
    # anonymous user token on the secure channel (verify_access_matrix.py).
    if not args.username and not getattr(args, 'secure_anonymous', False):
        return

    client_cert = Path(args.client_cert) if args.client_cert else None
    client_key = Path(args.client_key) if args.client_key else None
    server_cert = Path(args.server_cert) if args.server_cert else resolve_default_server_cert()

    if (client_cert is None) != (client_key is None):
        raise ValueError('Use both --client-cert and --client-key together')

    if client_cert is None and not args.no_auto_client_cert:
        client_cert, client_key = resolve_auto_client_certificate_paths()
        if not client_cert.is_file() or not client_key.is_file():
            await ensure_client_certificate(
                client_cert,
                client_key,
                getattr(client, 'application_uri', 'urn:freeopcua:client'),
            )
        print(f'Using auto client certificate: {client_cert}')

    if client_cert is None or client_key is None:
        raise ValueError(
            'Username authentication requires a secure endpoint. '
            'Provide --client-cert and --client-key, or omit --no-auto-client-cert.'
        )

    policy_class = getattr(security_policies, f'SecurityPolicy{args.security_policy}')
    mode = getattr(ua.MessageSecurityMode, args.security_mode)
    await client.set_security(
        policy_class,
        certificate=client_cert,
        private_key=client_key,
        server_certificate=server_cert,
        mode=mode,
    )
    print(f'Using secure channel: {args.security_policy}/{args.security_mode}')
    if server_cert is not None:
        print(f'Using server certificate: {server_cert}')


def unwrap_scalar_result(result):
    if isinstance(result, (list, tuple)):
        if len(result) != 1:
            raise ValueError(f'Expected a single method output, got {len(result)} items')
        return result[0]
    return result


async def call_bool_method(object_node, method_id, *args):
    result = await object_node.call_method(ua.NodeId.from_string(method_id), *args)
    return bool(unwrap_scalar_result(result))


async def call_string_method(object_node, method_id, *args):
    result = await object_node.call_method(ua.NodeId.from_string(method_id), *args)
    return str(unwrap_scalar_result(result))


async def get_certificate_state(security_node):
    return json.loads(await call_string_method(security_node, METHOD_GET_CERTIFICATE_STATE))


async def export_certificate_metadata(security_node):
    return json.loads(await call_string_method(security_node, METHOD_EXPORT_CERTIFICATE_METADATA))


async def validate_staged_identity(security_node):
    return json.loads(await call_string_method(security_node, METHOD_VALIDATE_STAGED_IDENTITY))


async def request_reboot(system_node):
    return await call_bool_method(system_node, METHOD_REBOOT)


def print_json(prefix, payload):
    print(f'{prefix}: {json.dumps(payload, indent=2, sort_keys=False)}')


def print_progress(sent_bytes, total_bytes):
    percent = (100.0 * sent_bytes / total_bytes) if total_bytes else 100.0
    print(f'\rUploaded {sent_bytes}/{total_bytes} bytes ({percent:5.1f}%)', end='', flush=True)


def certificate_thumbprint(certificate_bytes):
    """Device-compatible thumbprint: uppercase SHA-1 hex over the certificate bytes as uploaded."""
    return hashlib.sha1(certificate_bytes).hexdigest().upper()


def classify_identity_rotation(metadata, expected_thumbprint=None):
    """Classify ExportCertificateMetadata() JSON using only existing public fields.

    Returns (outcome, detail):
    - pending_confirmation: pendingIdentityGeneration is set. v0.6.1 firmware
      keeps a rotated identity pending (fallback retained) until its first
      successful secure server start; v0.6.0 until the next server start.
    - confirmed: nothing pending and, when expected_thumbprint is given, the
      served certificate is the uploaded one.
    - not_active: nothing pending but another certificate is served. After a
      rotation this means the one-shot recovery restored the previous identity
      because the new one failed its first secure server start.
    """
    if not isinstance(metadata, dict):
        return OUTCOME_UNAVAILABLE, 'metadata is not a JSON object'
    try:
        have_identity = bool(metadata['haveDeviceIdentity'])
        thumbprint = str(metadata['thumbprint']).upper()
        active = int(metadata['activeIdentityGeneration'])
        pending = int(metadata['pendingIdentityGeneration'])
    except (KeyError, TypeError, ValueError) as exc:
        return OUTCOME_UNAVAILABLE, f'metadata lacks identity/generation fields: {exc}'
    if not have_identity:
        return OUTCOME_UNAVAILABLE, 'device reports no identity'
    generations = f'active generation={active} pending generation={pending}'
    if pending != 0:
        return OUTCOME_PENDING, f'new identity awaiting its first secure server start ({generations})'
    if expected_thumbprint is not None and thumbprint != expected_thumbprint.upper():
        return OUTCOME_NOT_ACTIVE, (
            f'device serves thumbprint={thumbprint}, expected {expected_thumbprint.upper()}; '
            f'the previous identity was restored or the identity was replaced ({generations})'
        )
    return OUTCOME_CONFIRMED, f'identity confirmed ({generations}, thumbprint={thumbprint})'


def print_rotation_summary(metadata, expected_thumbprint=None):
    outcome, detail = classify_identity_rotation(metadata, expected_thumbprint)
    print(f'Identity rotation: {outcome}: {detail}')
    return outcome


def load_x509_certificate(certificate_bytes):
    from cryptography import x509

    if certificate_bytes.lstrip().startswith(b'-----BEGIN'):
        return x509.load_pem_x509_certificate(certificate_bytes)
    return x509.load_der_x509_certificate(certificate_bytes)


def certificate_application_uris(certificate_bytes):
    """URI entries of the subjectAltName, in order; [] without the extension."""
    from cryptography import x509

    certificate = load_x509_certificate(certificate_bytes)
    try:
        san = certificate.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
    except x509.ExtensionNotFound:
        return []
    return list(san.get_values_for_type(x509.UniformResourceIdentifier))


def check_certificate_application_uri(certificate_bytes, application_uri):
    """U6: same rule as the device (any URI SAN equal). Returns (ok, detail)."""
    try:
        uris = certificate_application_uris(certificate_bytes)
    except ValueError as exc:
        return False, f'certificate cannot be parsed: {exc}'
    if application_uri in uris:
        return True, f'certificate URI SAN carries {application_uri}'
    if not uris:
        return False, f'certificate has no URI SAN; the device requires {application_uri}'
    return False, f'certificate URI SAN {uris} does not include the device ApplicationUri {application_uri}'


def validate_application_uri(application_uri):
    if not application_uri:
        raise ValueError('ApplicationUri is empty')
    if len(application_uri) > MAX_APPLICATION_URI_LENGTH:
        raise ValueError(f'ApplicationUri is longer than {MAX_APPLICATION_URI_LENGTH} characters')
    if any(ord(ch) < 0x21 or ord(ch) > 0x7E for ch in application_uri) or ':' not in application_uri:
        raise ValueError(f'ApplicationUri is not a printable ASCII URI: {application_uri!r}')
    return application_uri


def path_is_inside(path, directory):
    try:
        path.relative_to(directory)
    except ValueError:
        return False
    return True


def validate_generate_outputs(certificate_path, private_key_path, repository_root=REPOSITORY_ROOT):
    """Refuse a key inside the repository or any existing output file."""
    certificate_target = Path(certificate_path).expanduser().resolve()
    key_target = Path(private_key_path).expanduser().resolve()
    if path_is_inside(key_target, Path(repository_root).resolve()):
        raise ValueError(
            f'Refusing to write a private key inside the repository ({key_target}); '
            'choose a path outside it'
        )
    if certificate_target == key_target:
        raise ValueError('Certificate and private key paths must differ')
    for target in (certificate_target, key_target):
        if target.exists():
            raise ValueError(f'Refusing to overwrite existing file {target}')
        if not target.parent.is_dir():
            raise ValueError(f'Output directory does not exist: {target.parent}')
    return certificate_target, key_target


def generate_identity(application_uri, common_name=None, dns_names=(), ip_addresses=(),
                      days=DEFAULT_GENERATED_VALIDITY_DAYS, now=None):
    """U5: RSA-2048 key and self-signed SHA-256 OPC UA application certificate.

    Returns (certificate_der, private_key_der).
    """
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import ExtendedKeyUsageOID as eku_oid, NameOID

    validate_application_uri(application_uri)
    if days <= 0 or days > MAX_GENERATED_VALIDITY_DAYS:
        raise ValueError(f'--days must be between 1 and {MAX_GENERATED_VALIDITY_DAYS}')
    names = [x509.UniformResourceIdentifier(application_uri)]
    names.extend(x509.DNSName(name) for name in dns_names)
    names.extend(x509.IPAddress(ipaddress.ip_address(address)) for address in ip_addresses)
    # X.520 caps CN at 64 characters; the derived name is cut, an explicit one is not.
    common_name = common_name or f'RP2 OPC UA Server {application_uri.rsplit(":", 1)[-1]}'[:64]
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, common_name)])
    now = now or datetime.datetime.now(datetime.timezone.utc)

    key = rsa.generate_private_key(public_exponent=65537, key_size=GENERATED_RSA_KEY_BITS)
    public_key = key.public_key()
    certificate = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(subject)
        .public_key(public_key)
        .serial_number(x509.random_serial_number())
        # One hour back tolerates small clock differences after time sync.
        .not_valid_before(now - datetime.timedelta(hours=1))
        .not_valid_after(now + datetime.timedelta(days=days))
        .add_extension(x509.SubjectAlternativeName(names), critical=False)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(
            x509.KeyUsage(
                digital_signature=True, content_commitment=True, key_encipherment=True,
                data_encipherment=True, key_agreement=False, key_cert_sign=True,
                crl_sign=False, encipher_only=False, decipher_only=False,
            ),
            critical=True,
        )
        .add_extension(
            x509.ExtendedKeyUsage([eku_oid.SERVER_AUTH, eku_oid.CLIENT_AUTH]), critical=False)
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(public_key), critical=False)
        .add_extension(
            x509.AuthorityKeyIdentifier.from_issuer_public_key(public_key), critical=False)
        .sign(key, hashes.SHA256())
    )
    certificate_der = certificate.public_bytes(serialization.Encoding.DER)
    private_key_der = key.private_bytes(
        serialization.Encoding.DER,
        serialization.PrivateFormat.PKCS8,
        serialization.NoEncryption(),
    )
    return certificate_der, private_key_der


# Replaces the whole DACL (protected, no inherited entries) with one Allow
# FullControl entry for the current user's SID, makes that SID the owner,
# then reads the DACL back and fails unless exactly that entry remains.
# SIDs, not account names, so localized names ("СИСТЕМА") do not matter.
WINDOWS_OWNER_ONLY_SCRIPT = r"""
$ErrorActionPreference = 'Stop'
$path = $env:RP2_OWNER_ONLY_PATH
$sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
$acl = Get-Acl -LiteralPath $path
$acl.SetAccessRuleProtection($true, $false)
foreach ($rule in @($acl.Access)) { [void]$acl.RemoveAccessRuleSpecific($rule) }
$acl.SetOwner($sid)
$acl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule(
    $sid, [System.Security.AccessControl.FileSystemRights]::FullControl,
    [System.Security.AccessControl.AccessControlType]::Allow)))
Set-Acl -LiteralPath $path -AclObject $acl
$check = Get-Acl -LiteralPath $path
$rules = @($check.Access)
if (-not $check.AreAccessRulesProtected -or $rules.Count -ne 1 -or
    $rules[0].AccessControlType -ne 'Allow' -or
    $rules[0].IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value -ne $sid.Value) {
    throw "DACL is not owner-only: $($rules.Count) entries"
}
Write-Output ('OWNER-ONLY ' + $sid.Value)
"""


def restrict_to_owner_windows(path, runner=subprocess.run):
    """Windows: exactly one ACE, FullControl for the current user (mode bits do not apply).

    The script verifies the result itself; its exit code and the OWNER-ONLY
    line are both required, so an ignored error can never pass.
    """
    result = runner(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command', WINDOWS_OWNER_ONLY_SCRIPT],
                    capture_output=True, text=True, env=dict(os.environ, RP2_OWNER_ONLY_PATH=str(path)))
    lines = (result.stdout or '').strip().splitlines()
    if result.returncode != 0 or not lines or not lines[-1].startswith('OWNER-ONLY S-'):
        raise OSError(f'could not restrict {path} to the current user: '
                      f'{(result.stdout or "").strip()} {(result.stderr or "").strip()}')


def write_private_key_file(path, data, os_name=None, runner=subprocess.run):
    """Create the key exclusively and owner-only before any key byte is written.

    POSIX: mode 0600.  Windows: while the empty file is still open, its DACL
    is replaced by a single entry for the current user and verified; the key
    is then written through the same handle (no reopen by name).  On any
    failure the file is removed.
    """
    os_name = os_name or os.name
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, 'O_BINARY', 0), 0o600)
    try:
        if os_name == 'nt':
            restrict_to_owner_windows(path, runner)
        with os.fdopen(descriptor, 'wb') as handle:
            descriptor = None
            handle.write(data)
    except BaseException:
        if descriptor is not None:
            os.close(descriptor)
        os.remove(path)
        raise


def build_identity_package(certificate_bytes, private_key_bytes, schema_version):
    if not certificate_bytes:
        raise ValueError('Certificate file is empty')
    if not private_key_bytes:
        raise ValueError('Private key file is empty')
    if len(certificate_bytes) > 0xFFFFFFFF or len(private_key_bytes) > 0xFFFFFFFF:
        raise ValueError('Certificate or private key is too large for the SID1 package format')

    header = struct.pack(
        '<IIIII',
        IDENTITY_PACKAGE_MAGIC,
        int(schema_version),
        len(certificate_bytes),
        len(private_key_bytes),
        0,
    )
    return header + certificate_bytes + private_key_bytes


def load_identity_package(certificate_path, private_key_path, schema_version):
    certificate_source = Path(certificate_path).resolve()
    private_key_source = Path(private_key_path).resolve()
    certificate_bytes = certificate_source.read_bytes()
    private_key_bytes = private_key_source.read_bytes()
    payload_bytes = build_identity_package(certificate_bytes, private_key_bytes, schema_version)
    payload_crc32 = zlib.crc32(payload_bytes) & 0xFFFFFFFF
    return {
        'certificate_source': certificate_source,
        'private_key_source': private_key_source,
        'certificate_size': len(certificate_bytes),
        'private_key_size': len(private_key_bytes),
        'payload_bytes': payload_bytes,
        'payload_size': len(payload_bytes),
        'payload_crc32': payload_crc32,
        'schema_version': int(schema_version),
        'certificate_bytes': certificate_bytes,
        'certificate_thumbprint': certificate_thumbprint(certificate_bytes),
    }


async def build_client(args, server_cert_override=None):
    """A configured, not yet connected client (security and user identity set)."""
    load_asyncua()
    # The device answers no request while it verifies a staged package (seconds);
    # asyncua's default 1 s watchdog probe would close the session mid-call.
    client = Client(url=args.server_url, timeout=args.timeout, watchdog_intervall=args.timeout)
    # verify_security_policy.py: the session ApplicationUri must match the client certificate.
    client_application_uri = getattr(args, 'client_application_uri', None)
    if client_application_uri:
        client.application_uri = client_application_uri
    if server_cert_override is not None:
        args = argparse.Namespace(**{**vars(args), 'server_cert': str(server_cert_override)})
    await configure_client_security(client, args)
    if args.username:
        client.set_user(args.username)
        client.set_password(args.password or '')
        print(f'Using authenticated session for user: {args.username}')
    return client


async def connect_client(args, server_cert_override=None):
    client = await build_client(args, server_cert_override)
    print(f'Connecting to {args.server_url}...')
    await client.connect()
    print('Connected')
    return client


async def run_status(args):
    client = await connect_client(args)
    try:
        security = client.get_node(ua.NodeId.from_string(SECURITY_NODE_ID))
        state = await get_certificate_state(security)
        print_json('Certificate state', state)
        print_rotation_summary(state.get('metadata'))
    finally:
        await client.disconnect()
        print('Disconnected')


async def run_metadata(args):
    client = await connect_client(args)
    try:
        security = client.get_node(ua.NodeId.from_string(SECURITY_NODE_ID))
        print_json('Certificate metadata', await export_certificate_metadata(security))
    finally:
        await client.disconnect()
        print('Disconnected')


async def read_metadata_after_reboot(args, server_cert_candidates):
    """One reconnect attempt per candidate server certificate; returns metadata or None."""
    last_error = None
    for candidate in server_cert_candidates:
        try:
            client = await connect_client(args, server_cert_override=candidate)
        except Exception as exc:  # device still restarting, or a different server certificate
            last_error = exc
            continue
        try:
            security = client.get_node(ua.NodeId.from_string(SECURITY_NODE_ID))
            return await export_certificate_metadata(security)
        finally:
            await client.disconnect()
    if last_error is not None:
        print(f'Reconnect not yet possible: {type(last_error).__name__}: {last_error}')
    return None


async def wait_for_rotation_outcome(args, identity_info):
    """Poll until the rotation leaves PENDING_CONFIRMATION or the deadline passes."""
    expected = identity_info['certificate_thumbprint']
    with tempfile.TemporaryDirectory(prefix='rotate-identity-') as directory:
        new_server_cert = Path(directory) / 'new_server_cert'
        new_server_cert.write_bytes(identity_info['certificate_bytes'])
        # The device restarts with the new identity, or with the previous one after a revert.
        candidates = [new_server_cert]
        original = Path(args.server_cert) if args.server_cert else resolve_default_server_cert()
        candidates.append(original)
        loop = asyncio.get_running_loop()
        deadline = loop.time() + args.wait_confirmation
        outcome = OUTCOME_UNAVAILABLE
        while loop.time() < deadline:
            await asyncio.sleep(min(DEFAULT_CONFIRMATION_POLL_INTERVAL_S, max(0.0, deadline - loop.time())))
            metadata = await read_metadata_after_reboot(args, candidates)
            if metadata is None:
                continue
            outcome = print_rotation_summary(metadata, expected)
            if outcome in (OUTCOME_CONFIRMED, OUTCOME_NOT_ACTIVE):
                break
    if outcome != OUTCOME_CONFIRMED:
        raise RuntimeError(f'Identity rotation not confirmed: {outcome}')
    print('Identity rotation confirmed on the device')


async def read_device_application_uri(args):
    client = await connect_client(args)
    try:
        security = client.get_node(ua.NodeId.from_string(SECURITY_NODE_ID))
        state = await get_certificate_state(security)
    finally:
        await client.disconnect()
    try:
        return str(state['metadata']['applicationUri'])
    except (KeyError, TypeError) as exc:
        raise RuntimeError(f'GetCertificateState lacks metadata.applicationUri: {exc}') from exc


async def run_generate(args):
    if bool(args.application_uri) == bool(args.server_url):
        raise ValueError('Give exactly one of --application-uri or --server-url')
    certificate_target, key_target = validate_generate_outputs(args.certificate_path, args.private_key_path)
    application_uri = args.application_uri or await read_device_application_uri(args)
    certificate_der, private_key_der = generate_identity(
        application_uri, args.common_name, args.dns, args.ip, args.days)
    write_private_key_file(key_target, private_key_der)
    with open(certificate_target, 'xb') as handle:
        handle.write(certificate_der)
    print(f'ApplicationUri: {application_uri}')
    print(f'Certificate:    {certificate_target} thumbprint={certificate_thumbprint(certificate_der)}')
    print(f'Private key:    {key_target} (keep outside Git; delete after a confirmed rotation)')


async def run_import(args):
    if args.chunk_size <= 0 or args.chunk_size > DEFAULT_CHUNK_SIZE:
        raise ValueError('--chunk-size must be between 1 and 4096 bytes')
    if args.wait_confirmation is not None:
        if not args.reboot_after_apply:
            raise ValueError('--wait-confirmation requires --reboot-after-apply')
        if args.validate_only:
            raise ValueError('--wait-confirmation cannot be combined with --validate-only')
        if args.wait_confirmation <= 0:
            raise ValueError('--wait-confirmation must be a positive number of seconds')

    identity_info = load_identity_package(args.certificate_path, args.private_key_path, args.schema_version)
    if args.write_package:
        package_path = Path(args.write_package).resolve()
        package_path.parent.mkdir(parents=True, exist_ok=True)
        package_path.write_bytes(identity_info['payload_bytes'])
        print(f'Wrote SID1 package to {package_path}')

    print(f"Certificate: {identity_info['certificate_source']}")
    print(f"Private key: {identity_info['private_key_source']}")
    print(
        'Package:    '
        f"size={identity_info['payload_size']} bytes "
        f"crc32=0x{identity_info['payload_crc32']:08x} "
        f"schema={identity_info['schema_version']} "
        f"cert={identity_info['certificate_size']} key={identity_info['private_key_size']}"
    )

    client = await connect_client(args)
    upload_started = False
    keep_session = False
    security = None

    try:
        security = client.get_node(ua.NodeId.from_string(SECURITY_NODE_ID))
        system = client.get_node(ua.NodeId.from_string(SYSTEM_NODE_ID))

        status_before = None
        if not args.skip_pre_status:
            status_before = await get_certificate_state(security)
            print_json('Pre-import status', status_before)
            max_chunk_bytes = int(status_before.get('maxChunkBytes', DEFAULT_CHUNK_SIZE))
            if args.chunk_size > max_chunk_bytes:
                raise ValueError(
                    f'Requested chunk size {args.chunk_size} exceeds device limit {max_chunk_bytes}'
                )

        # U6: stop before BeginIdentityRotation; the device check stays authoritative.
        if not args.allow_uri_mismatch:
            if status_before is None:
                status_before = await get_certificate_state(security)
            device_uri = str((status_before.get('metadata') or {}).get('applicationUri', ''))
            uri_ok, uri_detail = check_certificate_application_uri(
                identity_info['certificate_bytes'], device_uri)
            print(f'ApplicationUri check: {uri_detail}')
            if not uri_ok:
                raise ValueError(
                    f'{uri_detail}; issue a certificate with "rotate_identity.py generate"')

        begin_ok = await call_bool_method(
            security,
            METHOD_BEGIN_IDENTITY_ROTATION,
            ua.Variant(identity_info['payload_size'], ua.VariantType.UInt32),
            ua.Variant(identity_info['payload_crc32'], ua.VariantType.UInt32),
            ua.Variant(identity_info['schema_version'], ua.VariantType.UInt32),
        )
        if not begin_ok:
            print_json('Begin rejected', await get_certificate_state(security))
            raise RuntimeError('BeginIdentityRotation returned false')

        upload_started = True
        sent_bytes = 0
        payload_bytes = identity_info['payload_bytes']
        print('Uploading identity rotation package...')
        while sent_bytes < len(payload_bytes):
            chunk = payload_bytes[sent_bytes : sent_bytes + args.chunk_size]
            write_ok = await call_bool_method(
                security,
                METHOD_WRITE_IDENTITY_ROTATION_CHUNK,
                ua.Variant(chunk, ua.VariantType.ByteString),
            )
            if not write_ok:
                print()
                print_json('Write rejected', await get_certificate_state(security))
                raise RuntimeError(f'WriteIdentityRotationChunk returned false at offset {sent_bytes}')
            sent_bytes += len(chunk)
            print_progress(sent_bytes, len(payload_bytes))
        print()

        validation_report = await validate_staged_identity(security)
        print_json('Validation report', validation_report)
        if not bool(validation_report.get('valid', False)):
            keep_session = args.keep_staged
            raise RuntimeError(
                validation_report.get('result') or 'ValidateStagedIdentity returned invalid result'
            )

        if args.validate_only:
            if args.keep_staged:
                keep_session = True
                print('Validation succeeded and the staged identity rotation session was kept active')
            else:
                abort_ok = await call_bool_method(security, METHOD_ABORT_IDENTITY_ROTATION)
                print(f'AbortIdentityRotation returned: {abort_ok}')
                upload_started = False
                print('Validation succeeded; staged identity rotation session was closed')
            return

        apply_ok = await call_bool_method(security, METHOD_APPLY_STAGED_IDENTITY)
        if not apply_ok:
            print_json('Apply failed status', await get_certificate_state(security))
            raise RuntimeError('ApplyStagedIdentity returned false')

        upload_started = False
        print('Identity rotation applied successfully; reboot required for activation')
        print(f"New certificate thumbprint: {identity_info['certificate_thumbprint']}")

        if not args.skip_post_status:
            status_after = await get_certificate_state(security)
            print_json('Post-import status', status_after)
            print_rotation_summary(status_after.get('metadata'))

        if args.reboot_after_apply:
            reboot_ok = await request_reboot(system)
            if not reboot_ok:
                raise RuntimeError('Reboot returned false after successful identity apply')
            print('Reboot requested')
    except Exception:
        if upload_started and not keep_session and security is not None:
            try:
                abort_ok = await call_bool_method(security, METHOD_ABORT_IDENTITY_ROTATION)
                print(f'AbortIdentityRotation returned: {abort_ok}')
            except Exception as abort_exc:
                print(f'AbortIdentityRotation failed: {abort_exc}')
        raise
    finally:
        await client.disconnect()
        print('Disconnected')

    if args.wait_confirmation is not None and not args.validate_only:
        await wait_for_rotation_outcome(args, identity_info)


def main():
    args = parse_args()
    if args.username and args.password is None:
        args.password = getpass.getpass(f'Password for {args.username}: ')

    try:
        asyncio.run(args.handler(args))
    except Exception as exc:
        detail = str(exc).strip()
        if detail:
            print(f'ERROR: {type(exc).__name__}: {detail}')
        else:
            print(f'ERROR: {type(exc).__name__}')
        sys.exit(1)


if __name__ == '__main__':
    main()
