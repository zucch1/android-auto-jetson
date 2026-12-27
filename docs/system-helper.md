# Composed privileged system helper (tasks 34/35/36, host reference)

## Scope and trust boundary

`aa-system-helper` is a C++20 daemon using the existing POSIX control D-Bus
stack and OpenSSL Crypto. The actual executable constructs both the NM AP worker
and private GIO/gio-unix BlueZ adapter. An explicit operation router sends AP
acquire/release/status/revocation to NM and peer/profile/pairing operations to
BlueZ, without try/fallback dispatch. Cleanup and platform ticks reach both.
It handles no media, Wi-Fi credential exchange, arbitrary receiver-supplied commands
or network profiles. Bluetooth identity data is used only by the narrow
versioned observed-peer API below. USB policy and ModemManager exclusion remain
status seams, not policy writers. See [task36-bluez.md](task36-bluez.md) for
the exact source evidence, authorization contract and target blockers.
See [networkmanager-ap.md](networkmanager-ap.md) for the configured UNII-1 AP channel, explicitly
confirmed jurisdiction, root-only credentials and isolation/shutdown policy.

The receiver executable is the trust anchor, **not cryptographic attestation of
human clicks**. An attacker able to run/modify the trusted receiver's code or
inject into its process can invoke its authority. Same-user debuggability,
package integrity, process hardening and active-session provisioning remain
deployment obligations. The helper does not infer the session UID from its
first caller, a signal, an end-client boolean, or a well-known receiver name.

Each call resolves the daemon-stamped **unique** system-bus sender on a separate
credential connection with `GetConnectionUnixUser` and
`GetConnectionUnixProcessID`. It verifies all four proc status UIDs, anchored
proc-directory ownership, live process state/starttime, and SHA256 of an opened
`/proc/PID/exe` FD. That leaf is deliberately followed (it is a kernel symlink).
The executable inode and process state/starttime are rechecked after hashing.
The helper binds one verified receiver at a time by unique name, UID, PID,
starttime and digest. The binding can transfer under the rules in
[Loss handling and bounds](#loss-handling-and-bounds). Executable content is
rehashed on subsequent calls because `exec` preserves starttime.
Effects get a second identity validation immediately before backend dispatch.
This narrows races; it is not a kernel atomic exec-and-effect transaction.

### Bus socket authentication (#89 L12)

Those daemon answers are only as trustworthy as the bus itself, so every bus
socket is authenticated before a single byte is sent. Right after `connect()`
the client reads the kernel-reported owner of the listening end
(`SO_PEERCRED`, fixed when the listener was created, not forgeable by the
peer) and refuses any owner it does not admit with
`transport_unauthorized_peer`; no AUTH, Hello or helper RPC reaches a spoofed
endpoint. The production system bus (`/run/dbus/system_bus_socket`) must be
**root-owned**: both the receiver's `BusClient::system()` and the helper's
`BusService::system()` admit only UID 0, and the helper's GIO NetworkManager and
BlueZ connections apply the same check (`GioBusOwner.hpp`) before GDBus
authenticates (production runs as root, so only root is admitted). The
explicit `--private-bus` host-verification mode and session buses admit a
listener owned by the caller's own UID or root, so a private `dbus-daemon`
started by the verifying user keeps working; another user's socket is refused.
The SASL `OK` reply must carry a well-formed 32-hex server GUID, and when the
address has a `guid=` key (as `dbus-run-session`/`dbus-daemon --print-address`
addresses do) the server's GUID must equal it, or `BEGIN` is never sent. A
malformed or repeated `guid=` key is refused, never ignored. The session
address itself still comes from `DBUS_SESSION_BUS_ADDRESS`; pin it (with its
`guid=`) in deployment if the session bus is in the threat model.

## Explicit fail-closed provisioning (not installed by this task)

Package/operator provisioning must create these root-owned regular files:

* `/etc/android-auto-receiver/session.uid`: decimal numeric expected session UID
  and optional single LF. No sign, whitespace, comments or trailing fields.
* `/etc/android-auto-receiver/receiver.sha256`: exactly 64 lowercase hex SHA256
  digits and optional single LF, calculated from the installed receiver binary.
  This is **not** `sha256sum`'s digest-plus-filename format.

Every path component must be root-owned, free of group/other write permission,
and not a symlink; final files must be regular and at most 128 bytes. Suggested
directory mode 0755, file mode 0600. Missing/invalid provisioning aborts startup.
An executable update requires an intentional digest update and receiver/helper
restart; live session-user changes likewise require explicit reprovisioning.
There is no first-caller enrollment, ambient environment bus override, automatic
configuration generation or installation/activation in this implementation.

`packaging/systemd/aa-system-helper.service` is a reference root service;
`packaging/dbus/org.custom.AndroidAutoSystemHelper.conf` reserves bus ownership
for root and denies helper method delivery by default. Installation must add a
root-owned, non-writable policy fragment granting delivery only to the explicitly
provisioned receiver account, whose numeric UID must match `session.uid`. For
example, substitute that actual numeric UID for `RECEIVER_UID` before installing
this fragment; never install the unresolved placeholder or a default-context
allow rule:

```xml
<busconfig>
  <policy user="RECEIVER_UID">
    <allow send_destination="org.custom.AndroidAutoSystemHelper"
           send_interface="org.custom.AndroidAutoSystemHelper1"
           send_type="method_call"/>
  </policy>
</busconfig>
```

Without this explicit per-user provisioning the receiver is denied access.
Delivery permission is **not** authorization: every helper method still
authenticates the receiver. Review sandbox/ptrace/proc access against the deployed
receiver and system-bus policy before installation. No systemd D-Bus activation file is
provided. No unit/policy was installed or activated during host verification.

Production takes no arguments and always connects to
`unix:path=/run/dbus/system_bus_socket`. For explicit **non-root, non-setuid**
host verification only, the same binary accepts
`--private-bus ADDRESS POLICY_DIRECTORY`; it uses current-UID policy ownership,
still protects the immediate policy directory and files, and allows
current-UID-owned group-writable checkout ancestors (never world-writable).
This four-argument mode cannot be selected by root and uses the real BlueZ adapter
with AP explicitly unavailable. Adding a command-socket argument selects standalone
NM with BlueZ unavailable. `--private-bus ADDRESS POLICY_DIRECTORY --combined SOCKET`
selects both real adapters with the non-executing private command boundary.
Appending `--managed` to the BlueZ-only (`--private-bus ADDRESS POLICY_DIRECTORY --managed`)
or combined (`--private-bus ADDRESS POLICY_DIRECTORY --combined SOCKET --managed`)
non-root fixture invocations enables managed BlueZ fixture mode (no default
`Agent1`, no unsolicited AA profile registration, `PollPeerV1` and pairing
windows refused). The single command-socket form constructs only NetworkManager
and leaves BlueZ unavailable even if `--managed` is passed.
Production always requires valid `ap.conf` and constructs both adapters; no ambient
environment switch changes capabilities or the privileged command boundary.
The recording backend exists only in the separate test fixture executable.

## Receiver integration and partial effects

Inject `helper::BusClient` through the optional `ControlBusService::Deps`
`confirmation` pointer (and use that same instance as `HelperClient`). One internal
transaction lock serializes all confirmation, cancellation, status, reconnect and
effect calls, including grant-state changes and the entire socket RPC/reply.
Both Issue calls for a confirmation hold the same lock. Private failure cleanup
uses the existing lock rather than acquiring it recursively.

This lock does not make `ApprovedPhoneStore` thread-safe. All trust-store reads
and mutations, including `reconnect()` lookup and control/trust dispatch, must
remain on the store-owning session thread as required by its existing contract.
The helper-only operations can share the client from another thread; destruction
requires callers to have finished. Wired clients without this dependency do not
gain helper authority: committed forget now reports required AP work as pending,
not implicit cleanup success. The actual `ControlService::confirm_phone_pairing`
path invokes the helper after registered-consumer UID/name authorization,
`PairingGate::confirm`, and policy validation of the live bound request and
deadline (`PairingPolicy::expired()`, the one predicate), before any phone
approval is persisted. Policy rechecks the same predicate after the helper RPC;
expiry retires helper authority through the tracked cancellation path and
persists nothing. For numeric comparison this only opens a pending in-memory
enrolment. The consumer must retrieve and explicitly accept the one-time
comparison; the comparison-confirm path applies the same pre- and post-helper
liveness checks before and after activating the helper. The helper must verify
the exact bond through `PairingBondConfirmedV1` (which records nothing); the
receiver then runs its own checks and marks it provisional with `PairingBondAcknowledgedV1`
(no write), the shared approval routine writes the trust store, and only a durable write is
committed with `PairingBondCommittedV1`, which admits the bond. The trust store is the single
bond authority: `ReconcileBondsV1` (at receiver start, on every helper incarnation change and
after an enrolment ends without a commit) makes the helper's bond files match it, so a failed
commit keeps a durable approval and reconciliation admits the bond (docs/enrolment-ordering.md).
A failing reconciliation emits `bond_reconcile_pending` once (retried every second); approved
identities the helper cannot admit are reported as `bond_reconcile_unadmitted_enrol_again` with
their count: the recovery is to enrol each such phone again (or ForgetPhone it). The Jetson's
Bluetooth adapter is shared (#136): Android Auto never deletes or cancels a Bluetooth pairing
(no `RemoveDevice`, `CancelPairing` or `Disconnect`), including after a cancelled, failed or
timed-out enrolment window and after a restart. A pending pairing comparison is rejected through
the helper agent's reply. A phone forgotten in Android Auto keeps its pairing, as does one paired
again outside it and one an unfinished enrolment left behind; all are refused on every Android
Auto path (admission, RFCOMM bootstrap, HFP, `ReconnectPeerV1`) and logged with the redacted
address: `bond_kept_revoked_identity` at each reconciliation for a forgotten phone, and
`bond_kept_unowned_enrolment` when an unfinished enrolment's entry is released (also any entry an
older helper journalled as a removal). Only the owner, or infotainment under its future system
contract, removes such a pairing; to use such a phone again, the owner unpairs it in Bluetooth
settings first and then enrols it again in Android Auto (docs/enrolment-ordering.md). `PairingOpened`
describes admission and follows a durable approval only. After error 703 (rename
committed, directory durability uncertain) the receiver emits
`pairing_approval_not_durable`, withdraws the approval and retires the helper
source. Listening for or forging that signal never mints grants. No session D-Bus
method proxies Issue. A helper error never persists approval.

If persistence fails before commit or any pairing cancellation/expiry fails
helper invalidation, cancellation must be acknowledged. A failed cancellation
emits `phone_revocation_retirement_pending` and retains the source and captured
identity in the existing revocation progress queue, blocking new pairing for
that identity until acknowledged `Invalidate` retirement. A bond the helper may
already manage (acknowledged, then a failed store write) uses the same queue with a
bond leg. All of these phone-less records retry through one bounded loop: a
per-invocation budget (4 attempts or 500 ms), a round-robin cursor and exponential
backoff of 1-30 s measured from the end of each attempt, during owner
reconciliation (including idle calls). Since #423 (#371), `ControlService::refresh_consumer_owner`
also automatically retries pending `ForgetPhone` AP revocation records in that
same bounded loop (retrying only the newest pending AP revocation and settling
older pending AP legs once it succeeds), while explicit `ForgetPhone` retries
continue to resume the record directly. Cancel, consumer teardown/owner loss,
successful or committed-not-durable forget, and control-service shutdown
invalidate helper authority. Committed forget invalidates
only the retired phone's sources locally and remotely, then sends narrow revocation
requests. `RevokeAP1` rotates/evicts AP access without clearing unrelated grants or
bound observations: it has no phone-to-source map. Failed remote invalidation also
discards matching local grants; the helper independently expires grants and detects receiver loss.
Control-service owner refresh runs at least once per second even under traffic.
Typed effect requests may carry explicit consumer-generation/confirmation IDs;
the zero/default selects only the bridge's current active
source. Grants are selected by source and action together, never action alone.
A source-scoped lease cannot be replaced by another confirmation's effect
until cleaned; cancelling an unrelated source does not clean the owning lease.

`BusClient::reconnect(TransportIdentity)` performs the actual receiver-side
`ApprovedPhoneStore::lookup` of the validated **full exact identity** before
calling the helper. Unknown, mismatched, unusable-store and forgotten identities
fail closed. There is no public approved boolean. The helper returns an opaque,
expiring peer observation plus exact address/adapter identity. The receiver
compares that observation to the full approved identity and sends only its handle
to `ReconnectPeerV1`; the helper independently requires Paired AND Bonded from
the current BlueZ Device1 (temporary pairing is not a persisted bond).
The helper trusts the store decision only because of the receiver
executable/process binding, not because it independently has the user store.

### Receiver-owned revocation V1

`PairingPolicy` and `WiredPhoneControl` capture an immutable
`RevocationV1{PhoneId, TransportIdentity}` on the store owner before deletion;
`StorePhones` forwards the owner-queue snapshot. Only successful deletion or
committed-not-durable 703 permits external effects. Missing committed snapshots
are contract errors, never ordinary-cleanup success. Precommit failure preserves
trust and external state.

`ControlService` alone owns up to 256 pending records: snapshot, AP completion,
optional bond completion and original durability result. AP revocation is required
for wired, wireless and migrated opaque identities. Wireless additionally requires
the captured exact address+adapter bond. `forgotten_v1(snapshot, progress)` reports
both independent results; AP is attempted first, bond even if AP fails. Acknowledged
success is monotonic and never resent. The client has no revocation retry queue.
Each attempt shares at most 1000 ms starting before timed mutex acquisition, including
associated local authority cleanup; each leg has at most 500 ms, with time reserved
for the second. Unavailable capabilities remain pending.

Repeated authenticated `ForgetPhone` for a pending ID retries that one record,
without store deletion or duplicate PairingClosed. New deletion is rejected before
mutation if all 256 slots are occupied. Matching open/pending pairing IDs close
once after commit; unrelated requests/history are preserved. The captured wireless
identity cannot be reapproved until its pending record completes. Consumer teardown
and helper-owner change do not erase committed progress. Fixtures observe count
and per-phone progress from ControlService.

Original 703 wins every external result on the initial attempt and every retry.
For durable deletion an incomplete AP error precedes an incomplete bond error;
fully completed external work returns success. Diagnostics reference PhoneId:
`phone_revocation_ap_pending`, `phone_revocation_bond_pending`, and
`phone_revocation_external_complete`. Only fully completed records are erased;
later missing-ID calls use normal store semantics, not indefinite success history.
Lost replies remain unknown outcomes: this is neither globally exactly-once nor
crash-durable revocation. NM retains its in-flight rotation latch. BlueZ managed
identities are durably recorded in `/var/lib/aa-system-helper/managed-bonds`
(versioned exact address/adapter pairs, at most 256). The helper commits the
allow-list only when the receiver calls `PairingBondCommittedV1`, after explicit
comparison acceptance, exact bond verification, every receiver-side check and the
receiver's durable trust write. Pending admission and acknowledgement never write `managed-bonds`;
admission records the identity in `pending-removals` (the enrolment journal; same file rules, not
revocation authority, never a removal) so a restarted helper still lets the receiver's
reconciliation decide an unaccepted or provisional bond. Revocation moves an
entry from `managed-bonds` to `revoked-bonds` (same file rules, at most 256, oldest evicted):
revocation authority only, never admission.
A trusted reconnect is admitted only for an
identity already on the list whose directory entry is durable (loaded after a confirmed
directory fsync at startup, or committed by a successful one; a pending sync is retried on
reconnect) and never adds one. Revocation depends only on presence, never on durability. It loads
only an owner-only regular file in a private, owner-validated directory, using
no-follow path traversal. Writes use an exclusive, randomly named 0600 staging file (EINTR retried), file
fsync, atomic rename and directory fsync. A write failure refuses the new bond acknowledgement; revocation of every entry already stored, or already renamed into
place when only the directory fsync failed, keeps working. After a failed
directory fsync a new bond acknowledgement for that entry requires a later successful fsync.
Stored state that is invalid at startup makes the helper log the reason and
exit, so bonds are never forgotten silently; global BlueZ inventory never grants
revocation authority. Revoked entries are retained in `revoked-bonds` for idempotent revocation
retries; `managed-bonds` holds only currently admitted bonds, and an identity on it
cannot open a new enrolment until it is revoked. Bonds managed before this state format was deployed
cannot be inferred safely and need explicit operator removal; they must be
re-paired before they can reconnect. A staging file left by a power cut has a
random name, blocks nothing and may be deleted by an operator.

## System bus API 1.10.0

`1.10.0` (#535) updates managed Bluetooth retirement to keep the AA RFCOMM
profile registered after its first grant and refuse per connection while no
`bluetooth` grant is live, avoiding the kernel 6.8 `rfcomm` deadlock when a
phone connects while `UnregisterProfile` closes the listening socket:
- `Execute(12, 0, 0)` (`retire_bluetooth`) in managed mode closes any active
  RFCOMM connection, bootstrap, reconnect window or adoption and enters the
  refusing state without calling `UnregisterProfile`. `Execute(8, 0, 0)`
  (`unregister_profile`) is rejected in managed mode (`helper_rejected`) and
  kept unchanged for standalone mode. `cleanup()` in managed mode (receiver
  exit, registration loss) likewise closes active state and enters refusing
  without calling `UnregisterProfile`.
- `GetBluetoothBaselineV1() → ut` adds state `3` (`refusing`): authenticated,
  read-only proof on the current BlueZ owner that no `bluetooth` grant is
  active, no active connection/bootstrap/window/adoption is held, and incoming
  `Profile1.NewConnection` attempts are refused per connection (taken silently
  and closed after 5 s — or earlier on hangup, when a phone becomes welcome, or
  once a helper stop has unregistered the profile; bounded to 4 held sockets
  total and 1 per device, with `org.bluez.Error.Rejected` beyond that; held sockets do not delay proof).
  When a refusing period ends (a phone becomes welcome or the helper stops) and
  at least one connection was refused, the helper logs one address-free line to
  stderr: `system-helper: wireless_refused count=<n>`.
  Managed `1.31.0` receivers accept only `(0, 3)` as proof, so an older `1.9.0`
  helper returning `(0, 1)` (`clean`) is never mistaken for refusing proof.
- Ambiguous `RegisterProfile` timeouts in managed mode do not call
  `UnregisterProfile` for rollback; instead, while `profile_unknown` is set,
  the helper retries `RegisterProfile` with the same path (on BlueZ 5.72 both
  success and `org.bluez.Error.AlreadyExists` prove the profile is registered),
  resolving `profile_unknown` without restarting BlueZ or the helper.
- **Remaining gaps:** a crash of `aa-system-helper`, a stop that reaches its
  limit (below), stopping or restarting `bluetoothd`, and removal of the
  Bluetooth adapter still close the listening socket and retain the kernel 6.8
  `rfcomm` exposure.

### Stopping the helper

Unregistering the AA profile closes its listening RFCOMM socket, and kernel 6.8
deadlocks if a phone's connection is waiting on that socket (#535, #544). So on
an ordinary stop, and when it exits because its service connection to the bus
failed while the one to BlueZ still works, the helper unregisters only at a safe
moment, in standalone and in managed mode:

1. It leaves the bus and ends any pairing, hand-off or adoption. The AP worker
   takes the hotspot, its credentials and its firewall table down meanwhile;
   none of that waits for the phone.
2. It takes each new connection to the AA profile and holds it silently, with no
   byte sent. In standalone mode its agent allows the AA service for this, and
   still rejects hands-free and pairing.
3. It unregisters once every device that BlueZ lists as connected has such a
   connection open, which includes the case of no connected device. RFCOMM
   allows one connection per channel on a link, so a held phone cannot have
   another one waiting. Then it closes the held connections and exits.

A stop with no device connected takes no extra time. A phone that retries is
usually held within about 5 s. After 6 s the helper logs `system-helper: stop
limit reached with a Bluetooth device still linked; ...`, unregisters anyway and
exits. That happens on every stop while a device that does not use Android Auto,
such as a second phone, is connected. The limit is below the unit's
`TimeoutStopSec=15`, which also covers the AP worker's last cleanup when
NetworkManager or the firewall tool is slow. The unit is
ordered after `bluetooth.service`, so that at shutdown the helper stops before
`bluetoothd`.

In managed mode (`1.9.0` / `1.10.0`) the BlueZ backend registers no `Agent1`,
never writes `Discoverable`/`Pairable` (`quiet()` is a no-op), starts without
requesting the AA profile, never re-registers the profile on BlueZ owner
restart, refuses `PollPeerV1` and AA pairing windows, and exposes
`PrepareAdoptPeerV1`, `ProvisionalAdoptPeerV1`, `CommitAdoptPeerV1`,
`AbortAdoptPeerV1` and `AdoptCommittedV1` backed by the `provisional-adoptions`
v2 intent journal (`P`/`C` phase + prior revocation flag; same 0600 atomic write
+ directory fsync rules as `managed-bonds`). Action `11` (`profile_status`,
channel 0, grant 0) is a read-only status query for the AA RFCOMM profile
(active in managed mode only while both registered and a grant is active).

`GetBaselineV1() → ut` uses the authenticated receiver binding and returns
the usual error followed by Wi-Fi state (0 pending, 1 clean, 2 quarantine,
3 unavailable, 4 interface busy during acquisition). Only a successful clean result proves retirement. The query
issues no grant and never takes down a connection or removes a leftover
table. It serializes inspection behind the AP worker's activation, credential
fence and cleanup. Clean requires no pending acquire or credential handoff,
no AA firewall table, and a stable device with no AA activation under the
pinned NetworkManager owner. A foreign station connection may remain.
An inherited table blocks managed startup until independently reconciled.
The receiver treats errors, unknown replies and helper replacement as lost
proof and retries against the current owner. Standalone needs no such call.

1.7.0 adds the [installation check](installation-modes.md) before reading identity or starting BlueZ or NetworkManager. The wire members are unchanged. The unit launcher checks the installed set offline. No new caller takes the receiver binding.

Name `org.custom.AndroidAutoSystemHelper`, path
`/org/custom/AndroidAutoSystemHelper`, interface
`org.custom.AndroidAutoSystemHelper1`. XML is in `docs/dbus/` (reference schema;
the helper does not expose Introspectable). Methods:

| Member | In | Out | Meaning |
|---|---|---|---|
| PollBootstrapV1 | `tt` generation, source | `utssu` error, handle, peer address, adapter identity, local failure | Polls active RFCOMM bootstrap handoff handle, peer identity, and `local_failure` (`0..14`) |
| GetBaselineV1 | empty | `ut` error, Wi-Fi baseline state | 1.8.0 (#269): authenticated read-only Wi-Fi retirement proof (`0` pending, `1` clean, `2` quarantine, `3` unavailable, `4` interface busy) |
| GetBluetoothBaselineV1 | empty | `ut` error, Bluetooth baseline state | 1.9.0 / 1.10.0 (#269, #535): authenticated read-only Bluetooth retirement proof (`0` pending, `1` clean, `2` unavailable, `3` refusing) |
| PrepareAdoptPeerV1 | `ttss` generation, source, bond address, adapter identity | `ut` error, adoption token | 1.9.0 (#269): verify exact `Paired` and `Bonded` device under current BlueZ incarnation; returns single-use 60 s `adoption_token` |
| ProvisionalAdoptPeerV1 | `ttt` generation, source, adoption token | `ut` error, reserved zero | 1.9.0 (#269): durably record provisional adoption in `provisional-adoptions` without admitting to `managed-bonds` or clearing `revoked-bonds` |
| CommitAdoptPeerV1 | `tttt` generation, source, adoption token, stored marker | `ut` error, reserved zero | 1.9.0 (#269): admit provisional bond to `managed-bonds` and clear revocation iff `stored_marker` matches `adoption_token` |
| AbortAdoptPeerV1 | `ttt` generation, source, adoption token | `ut` error, reserved zero | 1.9.0 (#269): cancel an open provisional adoption and roll back its `provisional-adoptions` entry; revocation history stays |
| AdoptCommittedV1 | `ss` bond address, adapter identity | `ut` error, committed flag | 1.9.0 (#269): recover any adoption intent for `(bond_address, adapter_identity)` and report whether commit landed (`0` no, `1` yes) |
| GetBootstrapWaitV1 | `tt` generation, source | `ut` error, wait code | 1.5.0 (#160): read-only wait diagnostic (`0` none, `1` `no_bluetooth_link`); grants nothing |
| AuthorizeBootstrapV1 | `tttuu` generation, source, handle, allow, listener ready | `ut` error, reserved zero | Authorizes or denies an observed RFCOMM bootstrap handoff |
| GetAPCredentialsV1 | `ttt` generation, source, handle | `utssssut` error, generation, ssid, password, bssid, receiver IP, port, activation generation | Returns pinned AP activation snapshot for an authorized RFCOMM handoff |
| Issue | `ttuu` generation, confirmed source, action, channel | `ut` error, grant | Trusted receiver bridge only |
| Execute | `uut` action, channel, grant | `ut` error, state | Strict typed action dispatch (`1..12`) |
| Invalidate | `tt` generation, source | `ut` error, reserved zero | Zero selects all generations/sources |
| RevokeAP1 | `t` committed forgotten phone ID | `ut` error, reserved zero | Shared AP rotation/eviction, same authenticated receiver binding |
| PollPeerV1 | empty | `utss` error, handle, address, adapter identity | One helper-observed public BR/EDR device chosen by the unnamed rule (Peer selection below), otherwise reject |
| PollNamedPeerV1 | `ss` bond address, adapter identity | `utss` error, handle, address, adapter identity | 1.6.0 (#244): the named phone only; handle 0 and empty strings: not admitted (Peer selection below) |
| BindPeerV1 | `ttt` generation, request source, observed handle | `ut` error, zero | Snapshot binding before confirmation, no radio exposure |
| ReconnectPeerV1 | `t` observed handle | `ut` error, state | Store-owner exact lookup followed by helper actual-bond check |
| RevokePeerV1 | `ss` immutable removed address, adapter identity | `ut` error, zero | Only an admitted, revoked or journalled (`pending-removals`) exact identity; demotes an admitted bond to `revoked-bonds` and releases a journal entry, reporting success only once both are durable; never removes, cancels or disconnects a pairing: the bond stays paired and refused (#136). The fast path of ForgetPhone: reconciliation resolves a bond leg it could not complete |
| PairingBondConfirmedV1 | `tt` generation, request source | `ut` error, bonded boolean | Verification only: accepted comparison and exact bonded snapshot; records nothing |
| PairingBondAcknowledgedV1 | `tt` generation, request source | `ut` error, reserved zero | Marks the verified bond provisional after every receiver-side check passed; writes nothing, admits nothing |
| PairingBondCommittedV1 | `tt` generation, request source | `ut` error, reserved zero | After the receiver's durable trust write: admits the provisional bond (confirmed `managed-bonds` sync, then durable `pending-removals` removal); any failure closes the window and parks the bond, unadmitted, for reconciliation |
| ReconcileBondsV1 | `a(ss)` the receiver's approved wireless identities (at most 256, exact addresses, no duplicates) | `ut` error, unadmitted count (low 32 bits) and open-window flag (bit 32) | Same sender/UID/process authentication; no lease (it precedes any source) and never touches the live enrolment window's bond. Durable and idempotent; success only once every state change is confirmed (rename + directory fsync). Until the first success of a helper run nothing is admitted, no enrolment opens and no journal entry is released; no bond is ever removed |
| GetPairingComparisonV1 | `tt` generation, request source | `utuss` error, challenge ID, comparison, address, adapter | Authenticated consumer-only retrieval during explicit enrollment |
| RespondPairingComparisonV1 | `tttu` generation, request source, challenge ID, accept | `ut` error, reserved zero | Explicit human decision after retrieval; one use, same enrollment/peer/deadline |

1.6.0 (#244) adds `PollNamedPeerV1`. A 1.5 helper answers an unknown member with a `ut` method
return of exactly `(1002, 0)`; only on that reply does `BusClient::reconnect` (`--phone-id`) fall
back to `PollPeerV1` and compare its answer with the named phone, the 1.5 behaviour. Any other
failure, a malformed 1.6 reply or a D-Bus error included, fails closed.

### Peer selection

Naming the phone is the path that matters: infotainment pairs phones and names the one to use
([resource-handoff.md](resource-handoff.md) §4.2). The unnamed rule (`PollPeerV1`) is for
standalone use only. This table is the whole rule (`select()` in
`src/helper/bluez_adapter/Peers.cpp`, #244); other documents point here.

An *eligible* device is a public-address `Device1` on the single adapter. BlueZ lists every bond,
in range or not, and the adapter is shared (#136), so each eligible device is sorted first:

- *approved*: bonded and admitted by this helper (reconciled, durably on `managed-bonds`, not
  journalled, not revoked); *connected* when `Device1.Connected` is also true;
- *unadmitted*: neither on `managed-bonds` nor journalled in `pending-removals`: a new phone, an
  unrelated or stale device, or a revoked bond, which the helper cannot tell apart;
- anything else (unreconciled, journalled, or managed but not bonded) counts for neither.

| `PollPeerV1`, first row that applies | Result |
|---|---|
| exactly one connected approved phone | that phone |
| two or more connected approved phones | refused: a guess could give the Wi-Fi credentials to the wrong phone |
| exactly one unadmitted device | that device (an enrolment candidate; a reconnect of it is refused) |
| two or more unadmitted devices | refused |
| exactly one approved phone (not connected) | that phone (a reconnect window that waits for HFP, #160) |
| no approved phone, and exactly one eligible device | that device (the 1.5 rule; later checks refuse it while unreconciled or journalled) |
| otherwise | refused |

`PollNamedPeerV1` observes the named phone, connected or not, while it is listed, bonded and
admitted; other devices never matter. For any other phone it answers error 0 with handle 0 and
empty strings (not admitted); a `1000` (`helper_unavailable`, #448) indicates the helper is
unreconciled, bond state is invalid, or `managed-bonds` durability is unconfirmed (so the receiver
retries rather than treating the phone as absent); a `1001` (`helper_rejected`) is a refusal that
says nothing about the phone, such as a receiver that did not authenticate or no free observation
slot. Neither lets a reconnect through,
and no log line carries an identifier. Observation never relaxes a later check: `exact()` compares
the device's object path, adapter, identity and generations at every use, and admission rechecks
revocation.
A newer observation of a device replaces an older one that nobody bound or used, so a receiver that
polls again after refusing an answer holds one of the 16 observation slots, not all of them.

Enrolment (`RequestAddPhone`) observes with `PollPeerV1`. Known standalone limits, which go away
when infotainment pairs phones (resource-handoff.md §4.2, row 7):

- While an approved phone is connected, or is the only candidate, it is what gets observed. The
  receiver then refuses `RequestAddPhone` at once, with no `PairingRequest` and no grant, so a
  second phone cannot be added until the first one's Bluetooth link is down. (An approval the
  helper does not admit can still be enrolled again; beside one, the receiver asks the helper about
  the observed phone with `PollNamedPeerV1`, and any failure, 1001 included, fails the request.
  A 1.5 helper cannot say, so there that phone is refused only at `ConfirmPhonePairing`.)
- A new phone must be the only unadmitted device listed. A phone whose earlier enrolment is still
  journalled is not counted, so an unrelated device can be observed beside it; that device still
  needs `ConfirmPhonePairing` and an accepted comparison.

1.5.0 (#160) adds `GetBootstrapWaitV1` (`tt` generation, source → `ut` error, wait: 0
none, 1 no_bluetooth_link), a read-only diagnostic behind `PollBootstrapV1`'s source checks;
see [wireless-handoff.md](wireless-handoff.md). `PollBootstrapV1` is unchanged: its
`local_failure` stays within the 1.4 range (0–14).

Errors: 0 success, 1000 unavailable, 1001 rejected, 1002 protocol mismatch.
Nonzero errors carry value zero. States: 0 inactive, 1 active, 2 unavailable.
Unknown interfaces/paths/members/signatures fail closed. Non-method traffic is
dropped. Method replies are matched by serial, daemon-stamped helper unique
sender and destination; name handover cannot redirect an in-flight call.

Actions (wire numbers are append-only):

| Number | Action | Authorization argument |
|---|---|---|
| 1 | AP acquire | channel 36/40/44/48 and equal to ap.conf (default 36); one-use AP grant |
| 2 | Open pairing (fixed backend 60-second-window contract) | channel 0; distinct one-use pairing grant and captured peer binding |
| 3 | AP release | channel 0, grant 0, same receiver binding |
| 4 | AP status | channel 0, grant 0, same binding; the startup probe from a newly verified receiver may take over the binding once the previous unique name is confirmed unowned (see Receiver identity) |
| 5 | USB policy status | channel 0, grant 0, same binding |
| 6 | ModemManager exclusion status | channel 0, grant 0, same binding |
| 7/8 | BlueZ register/unregister fixed AA profile | channel 0, grant 0, same binding |
| 9 | Reserved targetless reconnect | Rejected; use ReconnectPeerV1, no renumbering |
| 10 | Close pairing | channel 0, grant 0, same binding |
| 11 | BlueZ AA profile status (read-only) | channel 0, grant 0, same binding |

Issue grants are random server-side IDs distinct from confirmation IDs and
bound to the pinned receiver, consumer generation, confirmed source, action,
channel and steady-clock expiry (5 seconds). AP and pairing cannot share a
grant. Duplicate source/action issuance fails even after consume, cancel,
expiry or loss. Pending grants are capped at 16; lifetime replay history at
4096. Exhaustion fails closed, never evicts history, and requires operator
restart. All grants are consumed before revalidation/backend effects; backend
errors and ambiguous timeouts do not permit retries with the same grant.
An AP acquire returning inactive/pending is **not applied**. Subsequent ensure
calls for the same source poll AP status without renewing or resending a consumed
grant; only verified active state maps to `Response.applied=true`.

## Wi-Fi PSK copies in the helper (#89 L9)

The NetworkManager adapter keeps the AP PSK in `nm::Psk`, a fixed 64-byte
in-object buffer (a 63-character hex WPA2 passphrase and NUL; see
[the AP credential format](networkmanager-ap.md)) that is cleansed with `explicit_bzero`
on destruction; copies are bounded value copies that cleanse themselves. It
is never built in, or passed through, a growable `std::string`. Random digits
are drawn straight into that buffer (`crypto_adapter::random_hex`, whose raw
random bytes are cleansed). A persisted `ap.credentials` file is read into, and a
rotated one composed in, a fixed stack buffer cleansed on every exit. The
settings sent to `AddAndActivateConnection2` carry the PSK as a string GVariant
backed by one private buffer that GLib reads in place and cleanses when the
last reference is released (`nm::psk_variant`), instead of
`g_variant_new_string`'s unwiped copy. The released `ApSnapshot.password`
remains the wiped string documented for the handoff path. Residual copies
outside the helper's control: GDBus's serialized message buffer, kernel socket
buffers and NetworkManager's own copy. `LimitCORE=0` in the unit keeps all of
them out of core dumps. `G_DBUS_DEBUG=message` or `payload` would make GDBus print
every sent body, the PSK included, so the unit sets `UnsetEnvironment=G_DBUS_DEBUG`
and `main()` also drops the variable before any GLib or GDBus use, logging one
line (never the value) when it was set.

## Loss handling and bounds

One receiver owns helper authority at a time. A steady-clock sweep scheduled
every second runs regardless of incoming traffic. Receiver unique-name loss,
death, UID/starttime/digest change and system-bus failure invalidate pending
grants and clean the stored owning backend lease internally (no attempt to
authenticate a dead process). Graceful helper destruction also cleans leases.

While a receiver is still bound, only a newly verified receiver’s
`Execute(ap_status, 0, 0)` startup probe can transfer the binding. The helper
checks the previous unique name with `org.freedesktop.DBus.NameHasOwner` on
the credential connection. If the daemon confirms the name is unowned, the
helper runs full `bus_lost()` cleanup before binding the verified replacement
and serving its probe. If the name still has an owner or the check fails, the
helper preserves the existing binding and authority and returns retryable
`helper_unavailable` (1000). Unverified calls and any other calls from a
different receiver while bound return `helper_rejected` (1001). Denial logs
use fixed reasons without identifiers. The receiver retries only 1000 within
its startup budget and stops if its bus connection closes.

The helper polls its export bus for up to 20 ms at a time and checks receiver
identity once a second. The GIO adapter processes callbacks and deadlines on
its own context. The BlueZ owner lookup (`GetNameOwner` for `org.bluez`) has a
100 ms timeout. Calls to the resolved unique owner have a 150 ms timeout.
Both disable auto-start. BlueZ daemon owner changes invalidate observations
and close FDs. Adapter BlueZ timeouts are also set to 60 s. Cleanup retries
failed quiet-property writes. See the task36 document for crash and restart
reconciliation limits.

The `NameHasOwner` check for the previous receiver runs on the credential connection with a 200 ms deadline; an error or timeout keeps the old binding and answers `helper_unavailable`.

Credential RPCs share an absolute 500 ms deadline and helper export read/reply
steps 500 ms. Typed client calls use the caller's timeout capped at one second;
confirmation's two Issue RPCs plus pairing Execute, status, preparation and
reconnect each use a one-second budget.
These budgets begin before transaction-lock acquisition and include waiting.
Confirmation failure cleanup uses only the original budget's remaining time.
Void invalidation first waits for transaction ownership so local authority is
always erased, then allows 500 ms for its remote attempt; that is not a total
500 ms bound including lock waiting. The raw transport does not reset a timeout
for each byte or skipped message.

A call cancelled while waiting for ownership returns without consuming a grant
or touching the socket. Once it owns the transaction, cancellation shuts down
the client's dedicated connection; recreate it to resume. The cancellation
callback is destroyed before transaction ownership is released, so it cannot
interrupt a later caller. A cancelled/failed RPC may already have consumed a
grant or applied an effect; cancellation is not transactional rollback.

## Host verification and deferred qualification

From this worktree, without installing dependencies or touching hardware:

```sh
cmake --build build/host-dev --target aa-system-helper aa_system_helper_test aa_system_helper_fixture aa_system_helper_bus_test -j2
ctest --test-dir build/host-dev -L system_helper --output-on-failure
```

Tests use two fresh private `dbus-daemon` instances, actual receiver/helper
processes, real consumer request/confirm/trust persistence, wrong-executable
and unauthorized-consumer/forged-signal rejection, replay/expiry/budget and
identity adversaries, recorded receiver-crash cleanup under directed traffic,
bus-loss cleanup, and `/proc/PID/status` RSS measurement of the actual production
daemon under bounded status activity (ceiling 32 MiB). Writable fixtures are
under this worktree's build directory. Unit clock/identity seams cover process
reuse/starttime changes that cannot be reliably forced on a host kernel.
The directed-traffic fixture sends continuously at up to one message per
millisecond for four seconds. Cleanup's 10-second absolute deadline starts
before killing the receiver or terminating the private bus, including process
wait time, not after the disconnect has already completed.

The shared-client contention cases hold a recording backend RPC open using an
entered/release handshake, then exercise queued cancellation, queued timeout,
and real control confirmation/cancellation on the same client. Queued calls must
leave the active RPC, socket health and unused grant intact. Duplicate-confirm
failure also exercises cleanup without recursive locking. The delivery-policy
test loads the packaged policy into private buses: default access is denied;
an explicit fixture-UID delivery grant still requires executable authentication.

The task36 runtime suite additionally exercises the actual daemon and real
GIO adapter against a private-bus BlueZ mock, including Unix-FD transfer,
exact-peer callbacks, revocation 703 and a real 60s idle window. Real AP,
USB-policy verification, ModemManager exclusion, target/phone BlueZ behavior,
installed sandbox and Jetson RSS/timing qualification remain **BLOCKED**.
Host fixture success is not wireless or target acceptance.

`system_helper_composed_runtime` drives the actual compiled daemon with BOTH NM
and BlueZ wire doubles, the fake privileged command socket, and a separate
receiver/control session bus. It covers confirmed pairing+AP, both asymmetric
revocation failures, credential stability on repeated bond retries, repeated 703
failure precedence, precommit preservation, wired AP-only deletion, persistent
unregister and cleanup of both backends after receiver loss. This is a local
buildable handoff, not hardware qualification or final parent acceptance.

The synthetic cross-smoke sysroot does not contain OpenSSL development inputs.
Like the TLS qualification targets, the helper is explicitly unavailable in
that configuration; native host helper tests remain mandatory. The cross-smoke
configuration regression verifies that no target OpenSSL lookup is attempted,
not that the helper has been cross-built or qualified on ARM64.

Wireless trust-store upgrade recovery quarantines formerly accepted printable
non-MAC bond addresses and all records in groups differing only by bond-address
case. None of those records remains trusted or is merged. Before rewriting the
remaining approvals through the durable store writer, load saves the original
bytes next to the store as `<store>.legacy-backup`, owner-only, through the
verified descriptor path walk and exclusive creation. An existing private,
regular backup is retained unchanged; a symlink or unsafe backup aborts recovery.
A diagnostic reports the quarantined counts and reasons without identifiers.
Quarantined phones require explicit pairing again. Other corruption still fails
closed for the whole store; stop the receiver and preserve the original before
manual recovery. The backup is for inspection, not automatic trust restoration.
