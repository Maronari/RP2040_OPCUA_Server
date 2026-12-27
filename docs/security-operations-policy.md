# Device security operations policy — v0.6.1

Status: **owner-approved (P1–P7 accepted 2026-12-12); implemented at host
level, see section 10.** Release-plan step 6 and the ROADMAP item "Document
lockout, password storage, certificate-expiry and recovery policy". Sections
1–8 describe the working-tree behaviour after P1–P7, with source references.
Hardware and live client checks remain open. The threat model is
`security-threat-model.md`; the role matrix is `security-permissions.md`.

## 1. Accounts and passwords

| Item | Implemented behaviour | Source |
|---|---|---|
| Capacity | 8 local accounts; roles Viewer, Operator, Service, Admin | `SECURITY_SERVICE_MAX_USERS` |
| Storage | Per-account 16-byte salt from the RP2350 TRNG (`get_rand_32`) and `SHA-256(salt ‖ password)` computed once on the SHA-256 peripheral. Kept in the security transaction record (identity slot 1 + trust slot 0); never exported, logged or journaled. | `security_service_hash_password`, `security_service_fill_random` |
| Comparison | Full 32-byte constant-time XOR compare | `security_service_verify_password_record` |
| Password rules | New or changed passwords (`AddUser`, `ChangePassword`): 8–128 bytes (P2). Stored records verify at any length 1–128, so existing accounts keep working. No complexity, history or expiry rules. | `SECURITY_SERVICE_PASSWORD_MIN_LEN`, `security_service_new_password_is_acceptable` |
| Factory account | On an empty, reset or corrupt store the firmware seeds `admin` / `admin` (Admin). While an account's password is still the factory value, every Admin-only method except `ChangePassword` is refused with `BadUserAccessDenied`, audited as `factory-password-block`, and advertised as not executable (P1). Session activation checks the factory value against the salted hash. The restriction persists for that session until fresh authentication, including after a password change by another client. Viewer/Operator/Service methods are not affected. No Admin-level node writes exist (every writable kind is Operator). | `security_service_user_has_factory_password`, `model_refuse_factory_password_session`, `model_method_allowed_with_factory_password` |
| Last admin | The last enabled Admin cannot be disabled or deleted | `security_service_disable_user`, `_delete_user` |
| Management | `AddUser`, `ChangePassword`, `SetRole`, `DisableUser`, `DeleteUser`: Admin, secure session only; each is audited and journaled | `security-permissions.md` |

Assessment (P2, accepted limitation for v0.6.1): a single salted SHA-256 is
a fast hash. Anyone who obtains the record (Flash dump over SWD, a leaked
factory image) can test passwords offline at hardware speed; physical access
is out of scope (section 8, rule 5). Over the network the login backoff
bounds guessing (section 2). The salt prevents precomputed tables, not brute
force. A slow hash with a measured iteration count and record migration is
left to a later release.

## 2. Login lockout

| Item | Implemented behaviour | Source |
|---|---|---|
| Backoff | After each failed login the account waits 1 s, doubling up to 32 s. A success resets it. | `login_backoff.c` (`LOGIN_BACKOFF_BASE_MS`, `_MAX_MS`) |
| Scope | Per known account; all unknown usernames share one bucket | `security_service_authenticate_user` |
| Clock | Monotonic `time_us_64()`; SNTP corrections cannot shorten or stretch it | `security_service_now_us`, `test_login_backoff.py` |
| Persistence | Volatile: a reboot clears it. No permanent lockout, so an attacker cannot lock the administrator out. | — |
| Evidence | Every failure is audited (`login`, failure). Unknown names are recorded as `<unknown-user>`. The persistent journal admits failures only above its 8-token reserve. | `v0.6.1-audit-journal-design.md` |

Worst-case online guessing rate against one account: at most one attempt
per 32 s after the sixth failure, i.e. ≤ 2 700 per day *computed*. A reboot
resets the backoff, but an unauthenticated client cannot request one.

## 3. Certificates and expiry

| Item | Implemented behaviour | Source |
|---|---|---|
| Device certificate | Diagnosed only. The states are MISSING, UNKNOWN (no time or no notAfter), VALID, EXPIRES_SOON_MEDIUM (≤ 30 days), EXPIRES_SOON_HIGH (≤ 7 days) and EXPIRED. An expired certificate keeps being served; clients decide. | `model_get_certificate_expiry_state`, `MODEL_CERTIFICATE_EXPIRY_*_DAYS` |
| Trust list | One trusted client certificate. Issuer certificates, CRLs and multi-entry lists are rejected as unsupported. Expiry is diagnosed with the same 30/7-day thresholds (`EMPTY`, `UNKNOWN`, `VALID`, `EXPIRES_SOON`, `EXPIRES_SOON_HIGH`, `EXPIRED`, `PARSE_FAILED`). | `security_certificate_group_service.c`, `security_trust_expiry_service.h` |
| **Client certificate validity at connect** | **Enforced while time quality is GOOD (P4).** After the trust-store decision the certificate group reads notBefore/notAfter with a bounded DER reader and refuses a certificate outside the period with `BadCertificateTimeInvalid` (audited, `certificate-validity`). A certificate whose period cannot be parsed is refused with `BadCertificateInvalid` at any time quality. With UNCERTAIN or BAD time the period is not compared; the connection is accepted and the skipped check is logged. open62541's own step still never rejects, because `MBEDTLS_HAVE_TIME_DATE` stays undefined. While the commissioning window is open, `AcceptAll` replaces the certificate group, so no period check applies (section 6). | `security_certificate_validity.c`, `security_certificate_group_service_check_validity` |
| Revocation | No CRL support. Revoking a client means replacing the trust list (`stage_trust.py`, Admin). | — |
| **ApplicationUri** | The configured `product_instance_uri` is the server ApplicationUri; the certificate must carry it as a URI SAN (U1). Remote rotation refuses a mismatched certificate (`APPLICATION_URI_MISMATCH`). Build-embedded and bootstrap identities are not checked; at every server start a mismatch is printed and audited once per state as `identity-uri-mismatch` (`mismatch`, `absent` or `malformed`) and the server still starts, so the identity stays rotatable (U2). `GetCertificateState` reports `certificateApplicationUri` and `applicationUriMatches` (U3). Changing the URI (`SetDeviceIdentity`, configuration import) is allowed and then reported as a mismatch until the identity is rotated (U4). | `v0.6.1-application-uri-design.md`, `security_service_report_identity_uri` |
| Renewal | External key generation, no CSR (rotation design D6). `rotate_identity.py generate` creates the key and a self-signed certificate for the device URI (U5); `rotate_identity.py import` checks the URI before upload (U6) and imports the new key and certificate over a SignAndEncrypt Admin session. The new identity is pending until a secure server start confirms it, and it is reverted once otherwise. | `v0.6.1-rotation-design.md` |

## 4. Time trust

- **Sources.** Wall time comes from the RTC set by unauthenticated SNTP
  (lwIP). `time_service` reports GOOD (SNTP this boot), UNCERTAIN (RTC valid
  but not set by SNTP this boot) or BAD.
- **Uses of wall time.** Certificate expiry diagnostics, which run when the
  quality is not BAD; audit `epoch_s`, flagged valid or invalid per record;
  and the client certificate period check, which runs only when the quality
  is GOOD (P4).
- **Timers never use wall time.** Login backoff, the commissioning window
  (900 s), the OTA confirmation window and the audit rate bucket all run on
  the monotonic clock.
- **Network attacker.** Spoofed SNTP can shift the wall clock. That can
  falsify expiry diagnostics and audit timestamps. Against the P4 check it
  can at worst move time back into an already-trusted certificate's period
  (the pre-v0.6.1 behaviour) or out of it (denial of service); it cannot
  admit a certificate that is not on the trust list, extend a security
  window or bypass any other check.

## 5. Provisioning

| Asset | Initial | Change in service |
|---|---|---|
| Device identity (key + certificate) | Build-embedded (`DEVICE_IDENTITY_CERT_DER_FILE` / `_PRIVATE_KEY_FILE`, defaulting to `static/certs/server.*` when present, which is git-ignored), flashed over USB/SWD; seeded only into a store without an identity (P5). Generate these per device with `rotate_identity.py generate --application-uri urn:rp2-opcua:<serial>`, because the build cannot check the URI (U7). Without build assets the OPC UA task seeds a **bootstrap identity whose private key is the public mbedTLS test key** (`TEST_SRV_KEY_RSA_PEM`): it gives no confidentiality or server authentication until it is rotated. | Admin identity rotation (section 3) |
| Trust list | Build-embedded (`DEVICE_TRUST_LIST_FILE`), seeded only into an empty trust list (P5). Strict start without a trust list stops the OPC UA task. | Admin trust import |
| Admin account | Factory seed `admin`/`admin`; Admin methods blocked until it is changed (P1). The password is set on the isolated commissioning bench (rule 1). The USB/SWD admin preprovisioning recorded on 2026-12-09 was **superseded by P1** for v0.6.1 (owner decision B1, 2026-12-13). | `ChangePassword` |
| Configuration signing keys | Build-time public policy (`CONFIG_SIGNING_POLICY`) | Signed OTA |
| OTA keys | Build-time public policy | Signed OTA |

Rules implemented for the two findings recorded before the decisions:
- **Build assets seed an empty store only (P5).** `provision_device_identity_if_configured()`
  and `provision_trust_list_if_configured()` (`main.c`) keep any stored
  identity (including a pending rotation and the bootstrap identity) and any
  non-empty trust list, and log that the stored value was kept. Consequence:
  flashing an image with new build assets does not replace a stored
  identity; use rotation, or the erase procedure in section 7. An operator
  who clears the trust list gets the build trust list back at the next boot.
- **No private key in a signed OTA build (P6).** Configuring with
  `OTA_RELEASE_POLICY` and a non-empty `DEVICE_IDENTITY_PRIVATE_KEY_FILE`
  stops with a CMake `FATAL_ERROR`. Because the top-level default picks up
  `static/certs/server.key.pem` when it exists, a local release build must
  pass `-DDEVICE_IDENTITY_CERT_DER_FILE= -DDEVICE_IDENTITY_PRIVATE_KEY_FILE=`.
  CI checkouts have no such file.

## 6. Commissioning

The commissioning rules are unchanged from step 2 (`security-threat-model.md`
§Assets):
- the window is closed by default and only an authenticated Admin can open
  it, over a secure session;
- it lasts exactly 900 s on the monotonic clock and is not extended by a
  repeated Enter;
- an MCU reboot closes it; a server-only restart keeps the deadline;
- while it is open, client certificates are accepted without a trust check
  (`AcceptAll`) and the `None` policy endpoint is added. Unsigned
  configuration import is also allowed in the window (signed-config D4);
- outside the window, strict mode requires a trust list.

## 7. Recovery

| Situation | Behaviour today | Recovery |
|---|---|---|
| Interrupted security write | The last-known-good record is restored at boot; accounts and generations are kept | Automatic, audited |
| Corrupt store, nothing to restore | Reseed: `admin`/`admin` (Admin methods blocked again, P1), empty trust list and identity, then build assets seeded at the next boot step (P5) | Change the admin password, rotate the identity and re-import trust if the image has no build assets |
| Rotated identity fails secure start | Reverted once to the previous identity | Automatic, audited |
| Lost admin password | No remote path | USB/SWD erase-and-reseed (P7), below; verified on the reference board 2026-12-19 |
| Trust list empty | Strict start refuses; commissioning needs an Admin session it cannot get | USB/SWD reflash with a build trust list; it seeds an empty store (P5) |
| Trust list present, but no trusted client is left (certificate or key lost) | The server runs and refuses every client. A reflash alone does not help: P5 keeps a non-empty stored list | Import a new list from another trusted client if there is one. Otherwise flash an image with the new build trust list, then erase-and-reseed (P7), below. This also deletes all accounts, the device identity and the signed-configuration sequence floor |
| Device certificate expired | Served anyway; clients reject it | Rotate before the 7-day HIGH state; afterwards, rotate over a client that tolerates the expired certificate, or reflash |
| Client certificate expired | Refused while time is GOOD (P4) | Import a renewed client certificate with `stage_trust.py` from another trusted client, or over the commissioning window |
| Failed or unhealthy OTA candidate | v0.6.0 fallback to the known-good image | Automatic |
| Audit journal disabled (`FAILED`) | Events counted as dropped, stdout only | Reboot; persistent IO failure needs a hardware investigation |

### USB/SWD erase-and-reseed (P7)

**Precondition: the running image must carry a build trust list**
(`DEVICE_TRUST_LIST_FILE`). The erase empties the trust list; without a build
trust list a Strict device then accepts no client, and the commissioning
window cannot be opened because it needs an Admin session. The only way out
is then a USB/SWD reflash with a build trust list. Flash such an image first
if the device runs one without (it is the same firmware with a public client
certificate added; no private key).

1. Take a full Flash backup, twice, and compare the hashes.
2. Put the device in BOOTSEL and erase the legacy record and the security
   transaction record, `0xfa0000`–`0xfcffff` (identity slots 0 and 1, trust
   slot 0), so no older record can be migrated or restored:
   ```
   picotool erase -r 0x10fa0000 0x10fd0000
   picotool reboot
   ```
   Over SWD the same range is XIP `0x10fa0000`, length `0x30000` (an OpenOCD
   `flash erase_address` line; not run on the bench). Leave the audit journal
   (`0xfd0000`), security state (`0xfe0000`), OTA state (`0xff0000`) and the
   configuration region untouched.
3. The firmware logs `Store boot action: factory seed`, audits
   `bootstrap store created`, seeds the build trust list (and a build identity,
   if any, otherwise the bootstrap identity) and starts Strict with
   `admin`/`admin` and the P1 block.
4. Change the admin password, sign in again, then rotate the identity (the
   bootstrap identity has no ApplicationUri; the device logs and audits
   `identity-uri-mismatch`) and import further trust entries.
5. Take a second full dump and compare it with the backup:
   ```
   python3 static/tools/compare_security_store_dumps.py before.bin after.bin --expect-reseed --expect-trust-seed
   ```
   It requires the configuration, security state and OTA state to be
   byte-identical, every surviving audit record unchanged, evictions only of
   the oldest whole sectors, and the boot and reseed records among the new ones.

Verified on the reference board on 2026-12-19 (RP2350 + W5500, image
`8e23456` with a one-certificate build trust list), using `picotool` in
BOOTSEL: the erased range read back as `0xFF` and nothing else changed; the
boot took the reseed path above; `verify_security_policy.py p1` passed 14/14
against the bootstrap identity; the configuration region was byte-identical
and the security state and OTA state unchanged; the audit journal kept every
surviving record unchanged, evicted only its 16 oldest records (the ring had 4
free pages) and continued the sequence with the boot and reseed records.

## 8. Operational rules

1. Change `admin`/`admin` before the device is reachable from any network
   other than an isolated commissioning bench. The firmware blocks Admin
   methods except `ChangePassword` on all factory sessions. Sign in again
   with the new password before invoking any other Admin method.
2. Generate identity keys off-device on a trusted host. Never commit them and
   never build them into an image intended for signing or distribution.
3. Rotate the device identity while the certificate state is
   EXPIRES_SOON_MEDIUM, and plan trust-list updates before client
   certificates expire: once SNTP has synchronized, an expired client is
   refused (P4). Removing a client from the trust list remains the only
   revocation.
6. Release images are built without a device private key (P6); install
   per-device identities by rotation.
4. Open the commissioning window only on an isolated network, and close it
   explicitly when done.
5. Restrict USB/SWD access physically: it bypasses every control in this
   document.

Bench verification of sections 1, 2, 3 (P4), 6 and 7 (P7) uses
`static/tools/verify_security_policy.py` in the order of
`releases/v0.6.1-bench-policy-verification-design.md` §5 (owner decisions
B1–B6, 2026-12-13). Run on the reference board from 2026-12-13 to 2026-12-19;
results are in `releases/v0.6.1-verification.md`.

P1 detail added after the external review of 2026-12-27: a session opened with
the factory password may call `ChangePassword` only for its own account, with
the old password, and only while that account still has the factory password.
A second session left open therefore cannot replace the new password. Admin
sessions opened with a changed password keep the administrative reset.

Trust-list content (second review, 2026-12-27): both remote paths accept one
DER certificate, or PEM certificate blocks with only whitespace between them.
Remove comments and other blocks from a PEM bundle before the import; never
send a private key. A list stored by an earlier version is not rechecked:
export it once after the update and import a clean one if it holds anything
else. The build file `DEVICE_TRUST_LIST_FILE` is not checked either.

## 9. Owner decisions (accepted 2026-12-12: every proposal below)

| ID | Question | Proposal | Alternatives |
|---|---|---|---|
| P1 | Factory `admin`/`admin` | While the Admin account still has the factory password (checked by hashing "admin" with its salt), every Admin-only method except `ChangePassword` is refused with `BadUserAccessDenied` and audited. No new NodeId. This also covers reseeds. | Document only (rule 1); build-time admin hash provisioning (per-image, so a fleet-shared password) |
| P2 | Password storage | Keep salted SHA-256 for v0.6.1, documented as a fast hash with physical access out of scope. Require ≥ 8 bytes for new or changed passwords; existing records are unaffected. | PBKDF2-HMAC-SHA256 with a measured iteration count and a record migration (later release); no length rule |
| P3 | Lockout | Keep the volatile 1–32 s exponential backoff; no permanent lockout | Persistent counters (Flash wear, lockout DoS); longer maximum |
| P4 | Client certificate validity | Enforce notBefore/notAfter in `security_certificate_group_service` **only while time quality is GOOD**, otherwise accept and diagnose. Spoofed SNTP can then deny service or restore the pre-v0.6.1 behaviour for an already-trusted certificate, but cannot admit an untrusted one (wording corrected during implementation). | Keep unenforced and documented; enable `MBEDTLS_HAVE_TIME_DATE` (rejects every client until SNTP succeeds) |
| P5 | Build assets vs rotation | Build identity/trust are written only when the store has none (first boot, after reseed); a rotated store is never overwritten | Keep the overwrite, with rotation documented as unusable on build-provisioned images |
| P6 | Private key in release builds | CMake `FATAL_ERROR` when `OTA_RELEASE_POLICY` is combined with `DEVICE_IDENTITY_PRIVATE_KEY_FILE` | Document only |
| P7 | Admin recovery | Document the SWD erase-and-reseed procedure (section 7), marked *to verify on hardware*; no new firmware path | A physical recovery input (none exists on the reference board) |

## 10. Implementation and evidence (2026-12-12)

This section records the state of that date. Later board results are in
`releases/v0.6.1-verification.md`.

| ID | Implementation | Host evidence |
|---|---|---|
| P1 | `security_service_user_has_factory_password` and `security_service_audit_factory_password_block` (service-owned audit text); `model_require_method_role` and `model_require_admin_session` call `model_refuse_factory_password_session`; `model_session_may_execute_method` (UserExecutable) applies the same rule; `ChangePassword` now uses the method-table gate so its exemption applies | `test_v061_authorization.py`: every policy entry × factory/changed Admin, insecure channel, Operator; structural gates on both callback gates and ChangePassword. `test_security_store_rotation.py`: detection, persistence over reboot, clearing on change, re-arming after reseed, disabled account |
| P2 | `SECURITY_SERVICE_PASSWORD_MIN_LEN` 8 in `security_service_add_user` / `_change_password`; verification unchanged | rotation suite: 7 bytes refused, 8 accepted, factory value cannot be set again, refusals change nothing. `verify_maintenance_workflow.py` is a byte-frozen contract file and was not changed: its default role passwords (`Admin`, 5 bytes) no longer pass `AddUser`, so pass 8-byte or longer `--*-password` values with `--bootstrap-users` |
| P3 | No change | `test_login_backoff.py` |
| P4 | `services/src/security_certificate_validity.c` (bounded DER reader, inclusive bounds); `security_certificate_group_service_check_validity` after the store decision, gated on `SERVICE_QUALITY_GOOD` | `test_certificate_validity.py` (ASan/UBSan): `cryptography`-generated certificates (UTCTime, GeneralizedTime, 2049/2050 pivot, leap day) with ±1 s bounds and untrusted time; 5 accepted and 17 rejected hand-built DER cases; every prefix and single-bit flip; structural gates on ordering, time quality, status and audit |
| P5 | `provision_*_if_configured` seed only; new `security_service_seed_trust_list_if_empty` | rotation suite: rotated identity, imported trust list and pending rotation survive repeated provisioning boots; no write while the OTA boot is unconfirmed. `test_build_provisioning_policy.py` structural gates with self-tested mutants |
| P6 | `FATAL_ERROR` in `app/basic_profile/CMakeLists.txt` before the key is embedded | `test_build_provisioning_policy.py` (text gate; CMake was not executed in this environment) |
| P7 | Section 7 procedure | None: to verify on hardware |

Mutation checks (each restored afterwards): P2 length (2 mutants), P1
UserExecutable and callback gates and the ChangePassword exemption (3), and
P4 leap year, upper bound, time trust, century pivot, trailing validity
field, length bound and time-quality gate (7) were all detected.

Full host run (each of the 113 suites in `run_host_tests.py` executed
individually, because the runner stops at the first failure): 106 pass. The 7
failures are environmental and unchanged from step 5: no asyncua
(`test_load_test_opcua`, `test_verify_channel_model_e2e`, `test_export_nodeset`),
no pyserial (`test_probe_boot_clock`), no CMake (`test_benchmark_cmake`,
`test_ota_measurement_profile`) and a CRLF `git apply` fixture
(`test_freertos_stack_hwm`). `verify_opcua_public_contract.py` against
`2881230c…` (with `--allow-v052-additions`) and `2a0bcd8…`, both with
`--allow-v060-ota --allow-v061-authorization`: PASS, inventory `640999cc…`
unchanged at that checkpoint (superseded by the reviewed `4cbf5285…`, see
"Review follow-up" below). The changed firmware sources (`security_service.c`,
`security_certificate_group_service.c`, `model_access.c`, `model_ota.c`,
`main.c` with build provisioning on and off) pass a host `gcc -fsyntax-only
-Wall -Wextra` check using the recorded reference compile flags, with no
diagnostics in project files; this is not an ARM build.

Public contract: no NodeId, BrowseName or method signature changed. Existing
Admin methods gain the documented `BadUserAccessDenied` refusal while the
factory password is in use; `AddUser`/`ChangePassword` return `false` for
passwords shorter than 8 bytes; client connections can fail with
`BadCertificateTimeInvalid`.

At the original checkpoint, outstanding checks included the reference Debug build (no CMake or ARM toolchain here), cppcheck,
any board, network, asyncua or UaExpert check, the P6 CMake configure path,
the P7 procedure, and SRAM/stack/ELF size measurement of the change.

### Review follow-up

Both Debug profiles built with ARM GCC 16.2.0. The release-policy configure
test reached the P6 fatal error with a nonempty placeholder key path. Contract
checks against v0.5.1 and v0.5.2 passed with lexical inventory `4cbf5285…`.
The changed strings are the two login diagnostics, the removed PEM prefix
and the obsolete bootstrap migration message. The host authorization suite
exercises the access-control wrappers for two sessions. A denied Call
produces one audit event and reading UserExecutable produces none.
The login callback test checks both rejection and lockout output for a
sentinel username. Blocking first-party cppcheck 2.22.0 passed against the
reference compilation database. The FreeRTOS patch fixture passed with
process-local Git whitespace handling for a CRLF working tree. MinGW lacks
the ASan/UBSan runtime libraries, so the local package-format, certificate
validity and journal reruns omitted sanitizer flags. CI retains the flags.
