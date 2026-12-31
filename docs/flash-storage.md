# Flash storage ownership

The generated OTA layout defines the outer regions. On the 16 MiB reference
target the loader occupies 256 KiB. Signed OTA uses three 0x508000-byte
banks including one manifest sector each. A executes at offset `0x040000`,
B retains the backup at `0x548000` and C stages the candidate at `0xa50000`.
The maintenance journal starts at `0xf58000` (32 KiB) and history at
`0xf60000` (128 KiB). See the [complete map](code/persistence.md#flash-region-map).

Each 32-byte history record contains a 4-byte `channel_id_hash`. The
service combines the full 32-bit FNV-1a hash of the stable channel ID
with the committed source discriminator using XOR. The discriminator
is zero for existing non-RTU channels. The service discovers physical
owners before binding RAM rings. Registry order does not determine the
slot. See [channel history](channel_model.md) for reuse and collision
limits. A
1-byte `RECORD_FORMAT_VERSION` marker (occupying the exact offset a
pre-2026-08-22 record always wrote as its fixed valid-marker byte) makes
this widening self-versioning: records written under the prior 8-bit-hash
layout are deterministically rejected as corrupt/foreign on restore rather
than risk misattributing history to the wrong channel, following the same
embedded-schema-version precedent as `maintenance_journal_backend`'s record
schema field. See `drivers/src/history_flash_backend.c` for the exact byte
offsets.

## History recovery

The driver scans both sectors of a slot. Discovery searches backwards for
the last intact record of each sector. Restore scans forwards to reconstruct
the cursor and collect matching records. Both use the same physical
generation decision. The requested channel hash filters replay only.

- A sector with valid records takes precedence over one with none. Two
  full sectors indicate an interrupted swap. Compare their last intact
  sequence numbers using 32-bit serial arithmetic. A tie favors sector B.
- A partial sector normally follows a full one. When sequence numbers
  adjusted for record positions show the full generation starts one
  sector after the partial generation, the partial sector is the remainder
  of an interrupted erase. Scan beyond blank pages to detect erased prefixes.
- Restore completes any required erase before publishing the cursor or
  replaying samples. A failed read or erase aborts recovery. The next
  sequence includes records belonging to previous owners.
- A failed program can leave an erased, identical or torn page. Retry
  programs the erased page, accepts the identical page or reports an I/O
  error for a torn page. Rebind and restore, including on reboot, advance
  past the torn page and retain records passing the marker, format and CRC
  checks. Unwritten samples in RAM are lost on power failure.

The format contains no separate commit marker for a sector generation.
Older images could restart the counter on rebind. When those records
are indistinguishable from an interrupted erase, the physical ordering
rule above is deterministic but cannot establish the true write order.

<a id="config-txn-backend"></a>
## Configuration transaction backend (v0.5.0)

The 128 KiB configuration region (`0xf80000`-`0xf9ffff`, generated as
`OTA_LAYOUT_CONFIG_SLOT_0`/`_1` by `ota/cmake/ota_layout.cmake`) is no
longer the pre-v0.5.0 two-slot generation store. `drivers/src/
config_transaction_backend.c` repartitions the same 128 KiB budget into
three equal `CONFIG_TXN_ROLE_SIZE_BYTES` (10 sectors x 4096 bytes = 40 KiB)
roles — STAGED, RUNNING, LAST_KNOWN_GOOD, in that order — at `0xf80000`,
`0xf8a000`, and `0xf94000`, respectively. Since v0.6.2 the final
8 KiB (`0xf9e000`-`0xf9ffff`) belong to the [boot diagnostic journal](releases/v0.6.2-t3-verification.md).
Preserve those sectors when servicing configuration. The existing `device_profile_config_t` is 5,624 bytes at the 16-channel
reference limit, comfortably under each role's 40,448-byte payload capacity
(`CONFIG_TXN_MAX_PAYLOAD_SIZE_BYTES`) — see
`drivers/include/drivers/config_transaction_backend.h` for the frozen
reasoning (v0.5.0 plan T3 scope decision 2).

Each role holds at most one physical record and follows the maintenance
journal's commit-page/CRC classification pattern
(`config_transaction_backend_classify_commit()`), not a second physical
copy for atomic-swap safety: erase the whole role, program a header page,
program the payload, read back and byte-compare the body, then program a
single dedicated commit page as the last write. The commit page's own
physical exactness — never a program call's return value — is the sole
atomicity signal (`config_txn_commit_state_t`:
`COMMITTED`/`NOT_COMMITTED`/`INDETERMINATE`/`CORRUPT`/`UNKNOWN`). A torn
write to any role classifies as `NOT_COMMITTED`/`CORRUPT` on the next
`config_transaction_backend_recover()` and is safely discardable, never
mistaken for a valid record.

`config_transaction_backend_commit()` promotes STAGED to RUNNING by first
copying the current RUNNING (if committed) into LAST_KNOWN_GOOD and
confirming that write, and only then overwriting RUNNING — an ordering that
guarantees RUNNING and LAST_KNOWN_GOOD can never both be invalid after a
power loss at any point in the sequence (`config_transaction_recovery_state_t`'s
`FALLBACK_REQUIRED` outcome self-heals via
`config_transaction_backend_recover_fallback_to_last_known_good()`).
`services/src/config_store_service.c` is the sole caller — one lazily
initialized `config_transaction_backend_t` instance
(`config_transaction_backend_init_flash()` + one `recover()` on first use).
The backend is independent of the maintenance journal and history ring:
three separate mechanisms, three separate Flash regions, no shared state.

**Migrating an existing device**: this backend's on-Flash record format
(header magic `"CTX1"` / commit-page magic `"CTXC"`,
`drivers/include/drivers/config_transaction_backend.h:76-81`) shares no
magic value and no physical offset convention with the pre-v0.5.0 two-slot
format's header (formerly `CONFIG_STORE_SLOT_MAGIC` = `"CFG1"`). A device
already running pre-v0.5.0 firmware that upgrades in place would have its
existing two-slot-format bytes reinterpreted under the new role/commit-page
layout, which does not recognize them. This is a deliberately unaddressed
gap, not an oversight: this project has no fleet of field devices ever
running pre-v0.5.0 firmware, and every device is flashed directly with the
current tagged release rather than upgraded in place from an old image — see
[docs/known_limits.md](known_limits.md#v050-accepted-residual-risks) for the
full reasoning.

Application Flash mutations are serialized by the statically allocated Flash
operation coordinator. Each lock hold performs one aligned 4 KiB erase or one
complete aligned 256-byte page program through `flash_safe_execute`. Timeouts,
nested acquisition, invalid ranges, and safe-execute failures fail closed.
These rules do not imply page-program atomicity, repeated-page-program support,
or hardware latency guarantees.

The former final-sector configuration backend (`0xfff000-0xffffff`, which
belongs to the OTA-state region) is fully retired as of v0.5.0: both its
writer and its read-only pre-config-store importer
(`flash_storage_driver_load_partial()`) were removed, for the same reason as
the two-slot migration gap above -- no device this project ships is ever
field-upgraded from that old an image.

<a id="audit-journal"></a>
## Security audit journal (v0.6.1)

Trust slot 1 (`0xfd0000`-`0xfdffff`, 16 sectors) holds the persistent security
audit journal (`drivers/src/audit_journal_backend.c`). Identity slot 1 and
trust slot 0 hold the v0.6.1 security transaction record; identity slot 0 is
the legacy record kept as migration input. No region moved.

Each record is one 256-byte page, programmed once and verified by read-back;
a page is erased, valid (magic `"AUD1"` and CRC-32) or invalid. The ring
erases the oldest sector when the head enters it, so at least 240 newest
records are kept, and it never erases the sector holding the newest record.
Factory and configuration resets do not erase it. Writes go through the Flash
operation coordinator from the low-priority `AuditTask`, never from the task
that raised the event, and stop while the OTA boot is unconfirmed. See
`docs/releases/v0.6.1-audit-journal-design.md` for the record layout, the
rate limit and the wear budget.
