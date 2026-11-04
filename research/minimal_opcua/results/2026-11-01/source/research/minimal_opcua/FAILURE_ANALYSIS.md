# Incomplete hardware campaigns: observed failure chain

Status: the matrix-stop mechanism and preceding TCP receive-progress stall are
established. The physical cause of missing host-to-board data is not localized.
These campaigns are incomplete,
not evidence that the unexecuted cases failed their load tests.

## Evidence from the second campaign

Local evidence directory: `build/minimal-opcua/campaign-20261101-170029/`.
The firmware BIN SHA-256 was
`7e7fee25ffb685a91c7e819f5724891ae1d046d29e456e6829feda3d959de0dd`.

1. Case 47 (`open-loop-hz100-c4-r2`) completed its measurement window. Client
   index 3 stopped receiving successful responses at monotonic 695891.5178.
   Its final 16 attempted Reads were dispatched at 695891.4619–695891.6115.
   Nine were classified as outer operation timeouts and seven as exceptions
   around the same 15-second deadline. The other three clients continued
   receiving responses through the measurement window end, 695901.5233.
2. The server console closed sessions/channels 101–103, but did not show
   CloseSession or CloseSecureChannel for TCP 6 / SC 104.
3. Case 48 opened three additional channels. Its fourth connection was
   rejected with `BadOutOfMemory`. In this path the status means the configured
   four-channel limit was reached; it does not establish allocator exhaustion.
   The matrix correctly stopped rather than silently retrying a failed setup.
4. SC 104 timed out at 15:08:26 UTC, approximately 600 seconds after opening.
   This released its channel slot, but not its activated session slot.
5. A subsequent four-client diagnostic at 15:14:07 UTC reached CreateSession
   on its fourth connection and received `BadTooManySessions`. Its first three
   clients disconnected normally. This independently confirms retained session
   capacity after the old channel had expired.

## Why the old session remains

The minimal target sets `maxSessions=4` and `maxSecureChannels=4`, while retaining
open62541's default maximum session timeout of one hour. asyncua 2.0.1 requests
one hour and the server accepts it. An activated session deliberately survives
loss of its SecureChannel, allowing a client to reconnect and reactivate it.
Session cleanup expires it one hour after its last accepted service request.
Channel expiry is separate and defaults to 600 seconds. Both use monotonic
time; the unavailable UTC clock displayed as 1601 is not the expiry cause.

Code evidence in `port/open62541/open62541.c`:

- 309214–309220: channel and session timeout defaults.
- 59039–59051: session timeout selection and initial lifetime.
- 56467–56478: lifetime refresh on accepted requests.
- 46429–46440: channel deletion detaches the session.
- 58751–58761: expired-session cleanup.
- 46922–46930: channel capacity rejection.

## Excluded explanations and unresolved cause

The second campaign's DHCP log records a renewal ACK at 14:31:33 UTC, and the
console shows no intervening address loss. DHCP lease expiry therefore does
not explain that failure. A later single-client probe succeeded without a
firmware reset, so the board/server was not globally deadlocked.

The seven generic `Exception` records do not prove a reset: asyncua wraps its
own request timeout as a generic Exception while its socket remains open;
the outer benchmark deadline races with that timeout. The original log did
not retain the exception cause or per-socket packet traffic. It cannot show
whether Reads stopped being processed, responses stopped being delivered, or
the host stopped receiving on that connection.

A cancellation mock demonstrates a possible incomplete-disconnect path in
asyncua, but the actual case has no disconnect timeout/error. That mock is
not proof of the observed stall or missing CloseSession.

After a controlled restart, three targeted repetitions at four clients ×
100 Reads/s, with the original 10-second warmup and 60-second measurement,
completed with zero Read failures/timeouts (10,435; 10,773; 11,115 successful
in-window Reads). Evidence: `build/minimal-opcua/disconnect-diagnostic-20261101-181806/`.
These do not replace the full matrix. A longer targeted diagnostic records
bounded receive tails and actual disconnect states to catch the original stall.

No firmware capacities, production services, or performance settings were
changed to hide the failure. Windows PktMon returns `Access denied`, but the
existing Npcap installation permits capture. A bounded capture on the physical
Realtek Ethernet interface was started at 15:24:28 UTC, filtering only
`host 169.254.34.100 and tcp port 4840`, with a 256 MiB / 30-minute limit.
Evidence: `build/minimal-opcua/tcp-diagnostic-20261101-182428.pcap`.

## Physical reproduction with packet capture

The extended diagnostic reproduced the same pattern in repetition 6, at four
clients × 100 Reads/s. Its first five repetitions had no Read errors/timeouts.
Repetition 6 recorded 10 wrapped request timeouts and 6 outer operation
timeouts, all on client index 3. The other clients continued successfully.
Evidence: `build/minimal-opcua/disconnect-diagnostic-20261101-182215/r6/`.

The failed connection used host TCP port 62349 / server SC 36. On this stream:

- The board's cumulative acknowledgement stopped at host sequence 1926236791.
- The host capture contains the original 126-byte segment beginning at that
  sequence, followed by an overlapping 504-byte segment and five 1460-byte
  retransmissions. The preceding segment ends exactly at 1926236791.
- The board continued returning duplicate acknowledgements with a nonzero
  receive window of 4832 bytes, without acknowledging the missing range.
- The host eventually sent RST, which did not close the server's stream: its
  sequence was beyond the board's expected receive sequence. The board again
  acknowledged its unchanged expected sequence.

This is a TCP delivery/receive-progress failure below OPC UA. It is not evidence
that computing the RAM value requires 15 seconds, nor a global server lockup.

### Recovery probe, separate from benchmark measurements

While that server-side stream was still present, a diagnostic raw Ethernet
probe replayed the exact captured 1460-byte request range with IPv4/TCP
checksums recomputed. No firmware restart or capacity change was performed.
The board acknowledged 1926238251 after 6.744 ms and produced eleven valid
74-byte OPC UA response messages within 34.996 ms. A later duplicate small
segment did not advance that acknowledgement further.

Evidence: `build/minimal-opcua/tcp-diagnostic-20261101-183356.pcap`, with
`build/replay_read_frame.py` and the extracted original request bytes.
This probe is an intervention on a failed, no-longer-host-owned stream and
must not enter RTT benchmark statistics.

The recovery proves that the same connection could process the missing bytes
without a reset, and contradicts a permanent per-connection deadlock or a
deterministic full-MTU receive-size rejection. Effective pool payload capacity
is 1516 bytes and the driver accepts 1514-byte Ethernet frames.

All 75,834 captured board-to-host packets in the first capture, including all
1,486 on the failed stream, have valid IPv4/TCP checksums; all 46 board packets
in the recovery capture are also valid. Host-side captures contain incomplete
checksums from transmit offload, so they cannot establish the checksum or
delivery of the original packets on the physical wire. Remaining possibilities
include host/NIC transmit behavior and transient receive drops in W5500/lwIP
(for example pool pressure). These must not be presented as a proven specific
driver, checksum-offload, or CPU fault without further evidence.
