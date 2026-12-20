# Device security threat model — v0.6.1 working baseline

This document distinguishes inspected implementation from release requirements.
It is not a declaration that v0.6.1 acceptance has passed. See the release plan
in releases/v0.6.1.md, the permission matrix in security-permissions.md and the
operational policy (lockout, passwords, certificate expiry, time trust,
provisioning, recovery) in security-operations-policy.md.

## Assets and trust boundaries

Protect device identity/private keys, local account credentials, client trust,
running/staged configuration, actuator commands, maintenance state, audit
records and known-good firmware. OPC UA clients cross the untrusted Ethernet
boundary into access-control adapters, then service-owned state. Services cross
the Flash-driver boundary for persistent mutation. Firmware, USB/SWD provisioning,
build infrastructure and authorized administrators are trusted administrative
boundaries. Network peers and imported configuration/identity/trust bytes are
untrusted until authenticated, authorized and validated.

The reference target is RP2350 + W5500. Industrial builds are compile/mock
validated, not hardware qualified. No physical-presence input is established
for the reference board. The owner selected USB/SWD preprovisioning of identity, trust and admin
on 2026-12-09; on 2026-12-13 (B1, releases/v0.6.1-bench-policy-verification-design.md)
the admin part was superseded for v0.6.1: identity and trust stay USB/SWD-provisioned
(build assets, P5), and the admin password is set on the isolated commissioning bench
over a SignAndEncrypt session while P1 blocks every other Admin action.
Commissioning is closed by default and opens only for an authenticated Admin
for 15 minutes. A runtime monotonic timer is authoritative; MCU reboot closes
the window and a server-only restart preserves its original deadline. Repeated
entry must not extend an existing window.

Current implementation (working tree, not release evidence): security_service
owns a runtime-only flag and a `time_us_64()` deadline; nothing reads the
legacy persisted commissioning flag or deadline, and the persisted snapshot is
synchronized closed. Enter opens exactly 900 s only for an initialized store
and a confirmed OTA boot; a repeated Enter reports "already open" and changes
neither the deadline nor the running sessions. Exit always closes (it writes no
Flash). Only an actual open/close transition or the expiry edge, polled before
every server iteration, schedules a controlled server restart; the restart
does not touch the deadline, while MCU init closes the window. An Enter after
the deadline but before the expiry rebuild is refused, so two windows cannot be
bridged. The existing Exit adapter still refuses to close while the trust list
is empty; expiry closes regardless, and strict startup without a trust list
stops the OPC UA server task (BadConfigurationError) until USB/SWD recovery.
Diagnostics report the runtime window, not the persisted flag. Host tests cover
these service transitions; live endpoint behavior still needs device/client
verification.

## Threats and required controls

| Threat | Required control and evidence |
|---|---|
| Unauthorized write or method call | Exhaustive explicit permissions, secure-channel checks, callback enforcement and all-role positive/negative tests. |
| Prefix collision or newly registered unreviewed method | Exact NodeId matching, conservative unknown-method role and inventory completeness gate. |
| Interception or hostile commissioning client | Production encrypted endpoints, explicitly authorized finite commissioning and defined reboot/time-unavailable behavior. |
| Tampered/replayed remote configuration | Signed bounded package with frozen coverage, key authorization and replay/compatibility policy before apply. CRC alone is not authentication. Implemented 2026-12-12 (releases/v0.6.1-signed-config-design.md): RP2CFG01 ECDSA P-256/SHA-256 package bound to productInstanceUri, hardware/firmware profile and a sequence floor persisted in the security record and advanced before the configuration commit; unsigned import only in the open commissioning window or test firmware. `Set*` methods and presets stay session-authorized (D7). Host evidence only; Debug build, cppcheck, hardware and live-client evidence are pending. |
| Power interruption during identity/trust rotation | Recoverable storage transaction and migration preserving accounts, commissioning state and previous valid identity/trust. Implemented 2026-12-09 (releases/v0.6.1-rotation-design.md): identity, fallback identity, trust, users and generations commit as one record through the staged/running/last-known-good backend; a torn write restores the previous record instead of reseeding. A rotated identity stays pending until a secure server start confirms it and is reverted once otherwise. Host power-cut sweeps pass; hardware power-cut and live-client evidence are pending. |
| Secret disclosure | Normal configuration export excludes credentials, salts and private keys; provisioning/logging/artifact paths need separate validation. The export service cannot reach the security store (structural gate), its key set is an allow-list checked by a host test, and credentials in `mqtt.brokerUrl` are rejected on import and make export fail closed (D6). |
| Login guessing or client exhaustion | Existing bounded account/backoff resources plus negative/capacity tests; define lockout/recovery policy. Policy accepted 2026-12-12 (security-operations-policy.md): volatile 1–32 s backoff kept (P3); new passwords ≥ 8 bytes (P2); Admin methods other than ChangePassword refused while an account has the factory password (P1). |
| Factory credentials on a reachable device | P1 block above, re-armed after every reseed; tested in the authorization matrix and the store suite. The login itself still succeeds, so `admin`/`admin` remains a Viewer-to-Service credential until changed. |
| Expired, not-yet-valid or malformed client certificate | P4: period enforced after the trust decision while time quality is GOOD (`BadCertificateTimeInvalid`, audited); unparsable period refused at any time quality; not compared with UNCERTAIN/BAD time or in the commissioning window (AcceptAll). |
| Rotation rolled back by build assets; device key in a fleet image | P5: build identity/trust seed an empty store only. P6: CMake error when `OTA_RELEASE_POLICY` meets a device private key. |
| Audit flooding, interruption or storage exhaustion | Bounded durable journal, explicit retention/drop and Flash-failure policy, redaction and power-loss tests. Implemented 2026-12-12 (releases/v0.6.1-audit-journal-design.md): one-page records in a 64 KiB ring in trust slot 1 (≥ 240 newest kept), an 8-entry queue that drops the newest and counts it, a 60/h persistence bucket with 8 tokens reserved for non-failure events, deferral while the OTA boot is unconfirmed, and unknown login names recorded as `<unknown-user>`. The journal is not tamper-evident against Flash/SWD access and has no OPC UA read path until v0.8.1. Host evidence only; board measurements, hardware power cuts and the 100 000-cycle endurance assumption are open. |
| Modified firmware or failed candidate boot | Preserve v0.6.0 signed verification, compatibility checks, known-good fallback and unconfirmed-boot mutation restrictions. |

## Inspected credential and provisioning assumptions

security_service stores eight local account slots with 16-byte random salts and
32-byte SHA-256(salt || password) hashes. This is a salted fast hash, not a
memory-hard password KDF; the owner accepted it for v0.6.1 with physical access
out of scope (P2). Anyone with a Flash dump can brute-force passwords offline.
The factory seed is admin/admin; it is not a provisioned secret, and Admin
methods except ChangePassword remain blocked for every factory session until
fresh authentication with the changed password (P1). New and
changed passwords need at least 8 bytes; stored records keep verifying. The
USB/SWD admin preprovisioning selected on 2026-12-09 was superseded by P1 on
2026-12-13 (B1); per-device admin provisioning is not part of v0.6.1.

Login backoff uses monotonic boot time, begins at one second and doubles to a
32-second maximum. Known users have per-slot state; unknown usernames share a
bucket. Backoff state is volatile and resets on reboot. Wall-clock correction
does not determine backoff duration. These describe current behavior, not
persistent lockout guarantees.

Build-time identity provisioning embeds certificate/private-key material into
generated firmware input. Trusted build operators and access to generated files,
firmware images and debugging interfaces therefore belong to the key trust
boundary. Build assets seed an empty store only (P5), so they never replace a
rotated identity or imported trust list; a signed OTA release build refuses a
device private key at configure time (P6). Without build assets the server
starts with a bootstrap identity whose private key is the public mbedTLS test
key: until it is rotated the channel provides neither confidentiality nor
server authentication against anyone who knows that key. Do not place production private keys in repository files, normal
configuration exports, logs or public build artifacts. Configuration signing
keys are separate from the OTA key (D8): the build embeds up to two public
keys and the profile ids from `CONFIG_SIGNING_POLICY`; `sign_config.py` reads
the private key from a file or environment variable and never prints it.
Whoever holds a configuration signing key can reconfigure every device it
targets, and whoever controls the build input can replace the public keys.
Key rotation is a firmware update. A burnt sequence (floor advanced, commit
interrupted) requires re-signing with a higher sequence. Test-profile
firmware and `FIRMWARE_ALLOW_UNSIGNED_CONFIG_IMPORT` accept unsigned imports
and must never be deployed; the latter is a CMake error with the OTA release
policy.

Certificate expiry diagnostics distinguish unavailable time/unknown validity
from valid certificates. Trusted time means quality GOOD (SNTP set the RTC this
boot). SNTP is unauthenticated: a network attacker who controls it can deny
service to a trusted client or move time back into an already-trusted
certificate's period, but cannot admit an untrusted certificate or change a
monotonic security timer. Renewal, interrupted replacement and recovery are in
security-operations-policy.md §3 and §7. Do not interpret unavailable
diagnostic data as a pass.

## Limits and open evidence

Signed OTA does not establish hardware secure boot or resistance to physical
Flash/debug access. An authorized administrator or compromised trusted build can
change device policy; restrict and audit those privileges operationally.
Availability under power loss and hostile load requires measured tests, not
static layout estimates. General task supervision belongs to v0.6.2.

Bench evidence of 2026-12-13 to 2026-12-19 on the reference board covers the
USB erase-and-reseed recovery (P7, which needs a build trust list), the P6
CMake configure path, the reference Debug build and the P1–P4 behaviour
through the real open62541 server with asyncua. A UaExpert pass is still
open.

Before release, verify the selected commissioning first-boot policy, measure
the signed-config verification cost and the audit journal's stack, SRAM,
recovery time and Flash latency on the reference board. Record
actual hardware, asyncua/open62541, UaExpert, memory/stack and platform signing
protection evidence. Existing owner acceptance of v0.6.0 does not supply missing
measurements or a release commit SHA.
