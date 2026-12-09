# Device security threat model — v0.6.1 working baseline

This document distinguishes inspected implementation from release requirements.
It is not a declaration that v0.6.1 acceptance has passed. See the release plan
in releases/v0.6.1.md and the permission matrix in security-permissions.md.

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
for the reference board. The owner selected USB/SWD preprovisioning of identity, trust and admin.
Commissioning is closed by default and opens only for an authenticated Admin
for 15 minutes. A runtime monotonic timer is authoritative; MCU reboot closes
the window and a server-only restart preserves its original deadline. Repeated
entry must not extend an existing window. This policy is being implemented; a
persisted zero deadline must not become indefinite authorization.

## Threats and required controls

| Threat | Required control and evidence |
|---|---|
| Unauthorized write or method call | Exhaustive explicit permissions, secure-channel checks, callback enforcement and all-role positive/negative tests. |
| Prefix collision or newly registered unreviewed method | Exact NodeId matching, conservative unknown-method role and inventory completeness gate. |
| Interception or hostile commissioning client | Production encrypted endpoints, explicitly authorized finite commissioning and defined reboot/time-unavailable behavior. |
| Tampered/replayed remote configuration | Signed bounded package with frozen coverage, key authorization and replay/compatibility policy before apply. CRC alone is not authentication. |
| Power interruption during identity/trust rotation | Recoverable storage transaction and migration preserving accounts, commissioning state and previous valid identity/trust. Single-region erase/program is insufficient. |
| Secret disclosure | Normal configuration export excludes credentials, salts and private keys; provisioning/logging/artifact paths need separate validation. |
| Login guessing or client exhaustion | Existing bounded account/backoff resources plus negative/capacity tests; define lockout/recovery policy. |
| Audit flooding, interruption or storage exhaustion | Bounded durable journal, explicit retention/drop and Flash-failure policy, redaction and power-loss tests. |
| Modified firmware or failed candidate boot | Preserve v0.6.0 signed verification, compatibility checks, known-good fallback and unconfirmed-boot mutation restrictions. |

## Inspected credential and provisioning assumptions

security_service currently stores eight local account slots with 16-byte random
salts and 32-byte SHA-256(salt || password) hashes. This is a salted fast hash,
not a memory-hard password KDF. The existing factory seed is admin/admin; it
must not be treated as a provisioned production secret. Password hardening and
first-run policy must be assessed before production acceptance without silently
breaking persisted accounts.

Login backoff uses monotonic boot time, begins at one second and doubles to a
32-second maximum. Known users have per-slot state; unknown usernames share a
bucket. Backoff state is volatile and resets on reboot. Wall-clock correction
does not determine backoff duration. These describe current behavior, not
persistent lockout guarantees.

Build-time identity provisioning embeds certificate/private-key material into
generated firmware input. Trusted build operators and access to generated files,
firmware images and debugging interfaces therefore belong to the key trust
boundary. Do not place production private keys in repository files, normal
configuration exports, logs or public build artifacts. Configuration signing
key authorization must be decided separately from OTA key authorization.

Certificate expiry diagnostics distinguish unavailable time/unknown validity
from valid certificates. The final provisioning flow must define trusted time,
renewal before expiry, interrupted replacement and recovery from expired or
unusable identities. Do not interpret unavailable diagnostic data as a pass.

## Limits and open evidence

Signed OTA does not establish hardware secure boot or resistance to physical
Flash/debug access. An authorized administrator or compromised trusted build can
change device policy; restrict and audit those privileges operationally.
Availability under power loss and hostile load requires measured tests, not
static layout estimates. General task supervision belongs to v0.6.2.

Before release, verify the selected commissioning first-boot policy and resolve
signed-config format/key/replay
policy, atomic security-store migration and audit persistence budgets. Record
actual hardware, asyncua/open62541, UaExpert, memory/stack and platform signing
protection evidence. Existing owner acceptance of v0.6.0 does not supply missing
measurements or a release commit SHA.
