# Task36: exact-peer BlueZ pairing host reference

> **Reference scope:** This document records the Task36 BlueZ pairing host
> implementation. For current normative details, see
> [enrolment-ordering.md](enrolment-ordering.md) (durable bond/trust-store
> ordering), [system-helper.md](system-helper.md) (helper `1.9.0` API and peer
> selection), and [INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md#managed-bluetooth)
> (managed Bluetooth mode).

## Boundary and source evidence

The actual `aa-system-helper` executable instantiates `BluezBackend`. GIO is
private to `src/helper/bluez_adapter/`; the existing raw receiver/helper IPC,
action numbers 1-11 (action `11` `profile_status` added in helper `1.9.0`), unique receiver name/UID/PID/starttime/executable digest,
source-owned five-second one-use grants and consume-before-effect checks remain.
The composed executable also instantiates NM and routes by actual operation.
Cleanup and ticks reach both; NM retains its dedicated worker. The explicit
standalone BlueZ fixture keeps AP unavailable, not implicitly completed.

OAA is pinned by `third_party/provenance/inventory.json` to commit
`61eab61c5f9968154ff1a80faa8c0a427b208479`, tree
`332f633e14dc23bbe4227eb3bde6242d0878fb00`. Its vendored README links the
[Bluetooth setup guide at that exact pin](https://github.com/mrmees/open-android-auto/blob/61eab61c5f9968154ff1a80faa8c0a427b208479/docs/wireless-bluetooth-setup.md)
(the guide is outside the vendored subset). It describes the AA service UUID
`4de17a00-52cb-11e6-bdf4-0800200c9a66`, RFCOMM server channel8 and the subsequent
Wi-Fi protobuf handshake. This is reverse-engineered research, **not an official
Google interoperability guarantee**. The backend registers that AA UUID/server
on channel 8 with authentication and authorization REQUIRED. On the Jetson,
WirePlumber already owns the HFP Hands-Free unit (head-unit role) UUID
`0000111e-0000-1000-8000-00805f9b34fb` on channel 7; the phone is the Audio
Gateway (`0000111f`) and connects to it. BlueZ passes the local profile UUID to
`AuthorizeService`. The helper does not register
a competing HFP provider; it authorizes that existing service only for the exact
approved and bonded peer. No call control, SCO/audio routing, A2DP, AVRCP, SAP,
SPP, HSP, or global plugin changes are added. Real phone HFP and subsequent AA
interoperability remain **BLOCKED** pending target qualification; host tests are
not phone proof.

API references: [BlueZ Profile API](https://bluez.readthedocs.io/en/latest/profile-api/),
[Agent API](https://bluez.readthedocs.io/en/latest/agent-api/), and GLib GIO
`g_dbus_connection_register_object`, thread-default main contexts,
`g_dbus_message_get_unix_fd_list` (borrowed list) and `g_unix_fd_list_get`
(owned close-on-exec duplicate). Agent capability is `DisplayYesNo`;
`RequestDefaultAgent` must succeed to mediate unsolicited Just Works attempts.
PIN/passkey entry and display paths remain rejected. Numeric comparison is
human-mediated during explicit enrollment only, never automatically approved.

## Cross-process transaction

1. The registered consumer's authenticated `RequestAddPhone` allocates a one-time
   ID. `BusClient::prepare` polls helper-observed BlueZ objects. The host reference
   requires exactly one adapter and one unambiguous device (system-helper.md, "Peer
   selection", #244), and refuses a phone that is already approved; no random
   selection, supplied paths, addresses in `channel`, or approval booleans.
   It uses already observed BlueZ Device1 objects and does **not** start discovery.
   No candidate remains a hard rejection. Discovery/stimulation on a real phone
   is a named deployment blocker, not an implicit scan window.
2. The helper returns a random opaque handle, address and adapter MAC. Internally
   the handle captures device/adapter object paths, BlueZ unique owner and a
   monotonic60s expiry. The receiver binds it to the request source, and the
   session/store owner calls `PairingPolicy::note_candidate` through the narrow
   `note_wireless_candidate` seam before `pairing_requested` snapshots identity.
3. Only the same registered consumer may confirm. For the production wireless
   helper (`requires_comparison() == true`), `ConfirmPhonePairing` opens an
   in-memory pending enrolment and persists **nothing** to the trust store yet
   (see [enrolment-ordering.md](enrolment-ordering.md)). The bridge issues the
   separate AP/pairing grants and **executes the pairing grant**. The helper
   consumes it, revalidates process, source, handle, owner and actual identity,
   then opens Pairable/Discoverable for at most 60 s. Only an active result
   permits `PairingOpened`. A failed helper operation never persists approval.
   AP's grant is retained for the separately requested AP acquire; pending AP
   status is not active.
4. `ConfirmPhonePairing` opens enrollment without approving an unseen
   comparison number or persisting the phone. BlueZ `RequestConfirmation`
   retains one asynchronous invocation per enrollment. Only the authenticated
   registered consumer can call `GetPairingComparison(t)` for that request. Its
   string map contains `challenge_id` (decimal uint64), `comparison` (exactly
   six digits, including leading zeroes), `address` and `adapter`. The consumer
   must display that number beside the phone identity, ask a human whether both
   devices show the same number, and call `RespondPairingComparison(ttb)` with
   an explicit decision. No comparison signal is broadcast; comparison numbers
   are never persisted or included in `DiagnosticEvent`. Retrieval is not
   acceptance, and a response without prior retrieval is rejected. The one-use
   challenge is bound to the existing consumer generation/request, captured
   snapshot, exact peer and BlueZ owner/device/adapter incarnations.
   Revalidation precedes answering BlueZ. After explicit acceptance, the
   receiver polls `PairingBondConfirmedV1`, runs its checks, calls
   `PairingBondAcknowledgedV1`, persists the trust-store approval
   (`persist_pairing`), and only after a durable write calls
   `PairingBondCommittedV1` to admit the bond (see
   [enrolment-ordering.md](enrolment-ordering.md)). Rejection, cancel, original
   monotonic enrollment deadline, consumer/receiver loss, owner or peer
   continuity loss all reject the pending invocation and persist no approval
   (and never delete a bond). Reconnect cannot create or answer comparisons.
5. Every effect-bearing Agent1/Profile1 callback authenticates the CURRENT BlueZ
   owner, exact device identity, and deadline; service authorization accepts only
   the AA or scoped HFP Hands-Free unit UUID and an actual paired bond for that same peer.
   Authorizing WirePlumber's HFP service does not transfer or own its socket; the
   helper's AA profile callback and socket behavior remain unchanged. Unknown Just Works is rejected outside
   the explicit window. Approved reconnect still requires a fresh observation,
   exact full store lookup on its owner thread and actual BlueZ Paired=true AND
   Bonded=true. Missing Bonded is rejected, never treated as an implicit bond.
   It enables only incoming AA service authorization, never re-pairing and never
   generic Device1.Connect. **HFP dependency (#160, owner 2026-11-18):** a bonded
   phone's Android Auto dials the AA RFCOMM profile only over a live Bluetooth
   link (it did so every ~5 s while the enrolment's HFP link was up and never
   after it dropped; Jetson windows 2/3, 2026-11-18). That HFP link is owned by
   the infotainment system (or a future connect service). The helper and receiver
   never page, connect or disconnect the phone: no `Connect`, `ConnectProfile` or
   `DisconnectProfile`. They only report, read-only from `Device1.Connected` and
   evaluated when asked (`GetBootstrapWaitV1`), that a reconnect window is
   waiting with no link (`no_bluetooth_link`). Until
   infotainment provides the link, wireless tests bring HFP up as an explicit
   operator step (`tools/wireless-qa/aa-hfp-link-test-only.sh`). Targetless action9 is rejected.
6. NewConnection validates the real Unix-FD index, duplicates and owns one socket,
   rejects wrong/duplicate connections, and closes it on RequestDisconnection,
   cancel, idle expiry, owner change, receiver loss and teardown. Task37 now
   implements the helper-owned RFCOMM Wi-Fi credential bootstrap on this socket,
   host-tested only, plus the shared session/media path. Since #166 the head
   unit opens the socket with `WifiStartRequest` (start-first, as
   aa-proxy-rs and WirelessAndroidAutoDongle do) instead of a version request;
   any handshake failure logs one secret-free `wireless_handshake_failed` line
   and closes through the deny path; see
   [wireless-handoff.md](wireless-handoff.md). Production TCP endpoint binding
   has since landed ([TCP endpoint binding](wireless-handoff.md#tcp-endpoint-binding));
   real-phone wireless qualification is still open (#186).
7. **Aborted bootstraps free the phone (#161).** bluetoothd keeps its own reference
   to every Profile1 `NewConnection` socket (BlueZ 5.72 `create_conn`, `conn->io`),
   so the helper's `close()` alone sends no RFCOMM DISC: the phone's AA channel would
   stay open for as long as the ACL lives, which is the whole drive while
   infotainment keeps HFP up, and the phone never restarts its wireless setup. The
   AA profile is `Role=server`, so `RequestDisconnection` and
   `Device1.DisconnectProfile(AA UUID)` never reach it (BlueZ installs no
   connect/disconnect hooks; `DisconnectProfile` returns `InvalidArguments`). Every
   abort therefore calls `shutdown(SHUT_RDWR)` on the helper's own fd before closing
   it: deny (every failure, receiver denial, link or owner loss, replacement,
   revocation, cleanup), destruction of an unconfirmed bootstrap, the bootstrap
   deadline, and the pre-bootstrap `connection` fd. `shutdown(2)` acts on the shared
   socket, so the kernel sends DISC on the AA DLC only; while HFP is up its DLC
   keeps the RFCOMM session and the ACL up (with AA as the only DLC, the session
   may idle out), and no `Device1`/`Adapter1` method is called (#136,
   #160). Success is unchanged at completion: nothing is shut down and the channel
   stays as the phone left it for the whole session. The socket is kept, unread, and
   shut down only when the hand-off is retired: a hand-off that fails before the
   receiver confirms it (`AuthorizeBootstrapV1(allow=1, ready=0)` once its TCP
   session authenticated), or a confirmed session that later ends. Otherwise
   bluetoothd would keep the channel open after every session, the same zombie.
   As a backstop, a completion the receiver never confirms has its socket shut down
   after 30 s (`Bootstrap::kConfirmBudget`); its completed authority is kept (no
   TTL, contract v2.6) until the receiver retires it. The test mock also models
   bluetoothd dropping its own reference when the profile is unregistered or its
   owner exits (`remove_ext`, `ext_exited`). The `Bootstrap` object alone owns the
   socket from construction; its deadline thread holds a separate duplicate that it
   closes only after being joined, so no shutdown reaches a reused fd number.
   A `ReconnectPeerV1` for the phone whose window is still open changes nothing (the
   window opens at most once per 60 s, never per 15 s receiver attempt) and keeps a
   bootstrap in progress; a lapsed window reopens without aborting that phone's
   bootstrap, and the helper keeps its binding, pinned snapshot and lease. Any other
   phone's reconnect aborts the old bootstrap as before, now with DISC. The BlueZ
   test mock keeps the daemon's side of each socket open, as bluetoothd does, so the
   tests see the phone's EOF only after a shutdown.

8. **Unregistering the AA profile can hang Bluetooth (#535, #544).** On the Jetson's
   kernel 6.8, closing the profile's listening RFCOMM socket while a phone is
   connecting deadlocks the kernel. `bluetoothd`, and all Bluetooth with it, then
   hangs until a reboot. So never call `UnregisterProfile`, or stop or restart
   `bluetoothd`, while a phone may be connecting. The helper keeps the profile registered in
   managed mode (#536) and waits for a safe moment when it stops (#545). See
   [system-helper.md](system-helper.md#stopping-the-helper) for how, and for the
   cases that stay exposed.

Cancellation/failed trust confirmation discards the bound observation. Ordinary
Invalidate/teardown quiets the adapter and closes sockets but never RemoveDevice.
Before deletion, PairingPolicy/WiredPhoneControl captures the immutable full identity
on the store-owner thread. Only durable success or committed-not-durable703 sends
RevokeAP1 and, for wireless, RevokePeerV1. Precommit failures preserve trust and external bonds. The backend
accepts revocation only for an identity it managed and demotes it; the BlueZ bond
stays paired and refused, never removed (shared adapter, #136). External failures emit per-leg pending diagnostics and retain snapshot/progress
in ControlService alone. Since #423, `ControlService::refresh_consumer_owner`
automatically retries pending AP revocations in the background (with bounded
pacing/backoff), `ReconcileBondsV1` settles pending bond legs, and authenticated
`ForgetPhone` also retries one phone directly without deleting again or
resending acknowledged legs; original 703 wins every retry. The client owns no
separate queue.
Pending exact wireless identities cannot be reapproved. No backend opens or
even receives the user's ApprovedPhoneStore/file.

## Host verification and deployment blockers

`tests/helper/bluez_runtime.py` starts two fresh private buses, a BlueZ wire mock,
the actual production helper, and a receiver fixture composed of the REAL
ControlBusService/ControlService/PairingPolicy/ApprovedPhoneStore/BusClient. Its
recording Backend is not used in the BlueZ scenarios. The raw peer probe is a
separate authenticated executable for handle/grant adversaries. Fault-injected
fsync affects only the receiver fixture; production trust persistence is unchanged.
The suite uses a real60s monotonic wait, not a configurable production deadline.

```sh
cmake --preset host-dev -DAA_GOOGLETEST_ARCHIVE=/path/to/googletest-v1.15.2.tar.gz
cmake --build build/host-dev --parallel 2
ctest --test-dir build/host-dev -L system_helper --output-on-failure
ctest --test-dir build/host-dev -LE system_helper -R 'trust_store|dbus_contract|architecture_boundary' --output-on-failure
python3 -B tests/helper/bluez_runtime.py build/host-dev
```

The host composition tests do not establish real-phone pairing, target
custom-profile registration, installed service,
target latency/RSS, RF discovery effectiveness or Google interoperability is
claimed. No packages/services were installed and no host system bus was used.

Deployment remains BLOCKED on these explicit limitations:

**Known limitation — not production qualified:** helper restart loses process-lifetime
managed-peer knowledge. Persistent BlueZ bonds of a forgotten phone may then survive
`ForgetPhone`. Operator recovery/crash reconciliation must be defined before
production qualification; rejection of an unknown managed identity does not remove
its persistent bond.

**Update (#104, #143):** the helper now keeps its managed set in durable, root-owned state
files (`managed-bonds`, `pending-removals`, `revoked-bonds`; see
[enrolment-ordering.md](enrolment-ordering.md)), so a helper restart no longer loses it. The
list below is the original task 36 record.

- Real phone stimulation must supply an unambiguous already observed candidate
  while the helper remains non-discoverable/non-pairable by default. The host
  reference rejects multiple adapters/devices instead of inventing candidate UI.
- Real BlueZ/phone support for the authenticated WirePlumber HFP Hands-Free unit connection, AA channel8,
  default-agent permission and the Device1.Bonded property must be qualified;
  accepting a temporary non-bonded pairing is not an allowed fallback.
- The helper managed-peer set and receiver pending records are process-lifetime state.
  After helper/receiver restart, previously managed bonds cannot be blindly
  removed; an unknown managed identity is explicitly rejected. Crash-durable
  managed metadata/revocation reconciliation needs a separately reviewed fixed
  root-owned ledger, never access to the user store. Until then, operator recovery
  of a pending revocation across restart is required; no crash-safe claim.
- The reference systemd unit masks home directories (`ProtectHome=yes`), admits
  AF_UNIX plus NM command AF_NETLINK, and keeps strict system protection. No root user-store path
  is added. Actual proc/executable inspection, BlueZ/system-bus policy/default-agent
  permission and sandbox behavior must be verified on target before installation.
- Local composition integrates exact revocation with AP PSK rotation/client eviction.
  See [wireless-handoff.md](wireless-handoff.md) for the helper-owned RFCOMM
  Wi-Fi handoff, TCP admission rules, and projection qualification status.
