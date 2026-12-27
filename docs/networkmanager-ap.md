# Task35: dedicated NetworkManager AP (host reference)

## Provisioning and fixed policy

Production `aa-system-helper` constructs both the NetworkManager and BlueZ backends
behind an explicit operation router. USB policy mutations and ModemManager mutations
remain unavailable. Existing executable/UID/PID/starttime authentication, action
numbers, source ownership, one-use grants and their short RPC budgets are unchanged.

In addition to the identity files in [system-helper.md](system-helper.md), an
operator must provision `/etc/android-auto-receiver/ap.conf` as a root-owned,
single-link regular file with no group/other permissions. Every directory
component must be root-owned, non-symlink and not group/other writable. The only
accepted schema has five whitespace-delimited fields plus an optional sixth AP
channel field, with no extra fields:

```text
v1 wlan0 US jurisdiction-confirmed 5277
v1 wlan0 US jurisdiction-confirmed 5277 44
```

The channel must be a non-DFS UNII-1 channel (36, 40, 44 or 48); omitted means
36. Start the receiver with the same `--ap-channel N`; the helper rejects any
AP request for a different channel, so a mismatch fails closed rather than
falling back. The setting exists because the onboard RTL8822CE vendor driver
keeps an efuse-forced world channel plan (`alpha2 00`, chplan `0x7F`) that marks
36/40 no-IR unless a neighbour beacon lifts it, and then moves a channel-36 AP
to 44 (see `docs/capability-gate.md` and issue #73). Pick a channel the target radio
operates without relocation.

The example in `packaging/ap.conf.example` intentionally says
`jurisdiction-unconfirmed` and is **not loadable**. The installer/operator must
explicitly confirm the actual jurisdiction (or replace US with the confirmed
two-uppercase-letter jurisdiction), interface and projection port. No country
is inferred, no automatic regulatory override is made, and there is no fallback
channel. Missing/malformed/unconfirmed configuration aborts daemon startup with
an actionable diagnostic. Configure the receiver projection listener to the same
port. See [wireless-handoff.md](wireless-handoff.md) for the receiver listener,
helper-owned RFCOMM handoff and TCP admission rules.

`GetAPCredentialsV1` uses an activation snapshot that pins the
activation generation, live BSSID/IP and provisioned port, and fences the NM
owner, device and channel through credential transmission. Any change
invalidates the snapshot rather than mixing generations. Until the receiver confirms the
completed hand-off, each request collects the snapshot with two matching reads, rechecks it,
and then passes the transmission fence. After that nothing more goes to the phone, so a
request takes the pinned snapshot and makes only the fence's reads (#481): the owner, device,
activation, channel, BSSID and IP once, compared with the pinned ones. A mismatch there also
rolls the AP back. Committed ForgetPhone
or error703 revocation rotates credentials and evicts all AP access by design;
shared-AP disruption is expected even though unrelated trust and bindings
survive.

`StateDirectory=aa-system-helper`, mode0700, gives only
`/var/lib/aa-system-helper` writable state. `ap.credentials` is generated using
OpenSSL `RAND_bytes`: an 8-byte random SSID suffix (hex-encoded) and a WPA2 passphrase of 63
random lowercase hex characters (252 bits), stored as
`AA-<16 hex>\n<63 hex>\n`. The passphrase is the exact text NetworkManager's
`psk` setting and the phone's `WifiInfoResponse.password` carry. It is 63, not
64, characters on purpose: WPA2 passphrases are 8–63 characters, and
NetworkManager/hostapd read a 64-hex `psk` as a raw 256-bit PMK, which Android
refuses as a passphrase (`Invalid wifi network specifier`, then
`STATUS_WIFI_NETWORK_UNAVAILABLE`) and which PBKDF2 of the same text would never
match. AP activations use fresh in-memory credentials, so the first activation after an
upgrade already sends a valid passphrase whatever is on disk. The stored file is read only
on the rotation path (`RevokeAP1`); there, a file in the earlier 64-hex (85-byte) format is
treated as stale and replaced with a fresh 63-character credential through the same
exclusive staging below, and any other malformed file is still refused.

Version skew and rollback: a receiver built after this change refuses an older helper's
64-character password as `helper_protocol_mismatch`, so the wireless handoff is refused
rather than mis-specified; deploy the helper and receiver together. The 84-byte file is
unreadable by helpers built before this change: before rolling the helper back, delete
`/var/lib/aa-system-helper/ap.credentials` (it holds only a rotating AP credential), or the
older helper's revocation path will fail closed with `config_invalid`.

The single credential file is 0600, verified by anchored
`openat`/`O_NOFOLLOW`, owner/mode/type/link-count/size checks, exclusively staged,
fsynced, atomically renamed and directory-fsynced. Secrets are never logged or
returned by the control API. Root is the required production owner; the
non-root test mode substitutes the explicit fixture UID only. Invalid existing
credentials are refused, never overwritten as a recovery shortcut. A leftover
exclusive `ap.credentials.new` after a crash requires operator inspection and
removal of that specific root-owned staging file before retry; startup fails
closed rather than discarding unknown state.

## Lifecycle and isolation

The provisioned device must be an NM Wi-Fi device with the exact interface name,
no pre-existing active connection, and the only `iw dev` interface. This is
deliberately conservative: no simultaneous infrastructure or P2P interface is
accepted. `iw dev IFACE info` identifies the actual wiphy; `iw reg get` must
report the explicitly confirmed country for every reported regulatory domain;
that wiphy's `iw phy phyN info` must advertise the configured channel/frequency without disabled,
no-IR or radar restrictions. Unknown/missing/mixed country and unavailable
channel evidence fail closed before profile activation. Regulatory eligibility
is rechecked about once per second while active. The actual channel, the NM owner and the
activation state are rechecked 500 ms after the last complete check, on a worker sweep of at
most 100 ms (#481), so a loss starts rollback within about 0.6 s plus the time the check takes.
A credential fence is a complete check; a failed credential collection triggers one at once.
A CSA away from the configured channel is a failure, never a fallback.

Before NM activation, an atomic `nft -f -` transaction installs the exclusively
reserved `inet aa_receiver_ap` table, tagged `aa-system-helper-v1`. On the fixed
AP interface it permits only client DHCP68->67 and the fixed projection TCP
port, then drops all other host input (including DNS, SSH and IPv6 unrelated
services). Forwarding from **and to** that interface is unconditionally dropped
at priority-200, before NM's shared forwarding rules. NM shared mode supplies
the actual DHCP service; its DNS/NAT/forwarding defaults are not trusted. The
rules do not flush/replace any other table or change the host's global
forwarding sysctls. Other host firewall chains may still deny DHCP/projection;
real effectiveness, lease acquisition and deployment compatibility require
target qualification.

The private GIO adapter calls the documented
`AddAndActivateConnection2(a{sa{sv}},o,o,a{sv})->(o,o,a{sv})`. The fixed profile
has a helper-specific ID/UUID, no autoconnect, the provisioned interface,
SSID `ay`, mode`ap`, band`a`, the configured channel, WPA-PSK, RSN-only/CCMP-only,
IPv4`shared`/never-default, IPv6`disabled`, `persist=volatile` and
`bind-activation=dbus-client`. Returned settings/active paths are retained;
the NM unique owner is pinned. No arbitrary profiles, settings, command paths
or shell input arrive from the receiver.

A dedicated single worker owns all platform state; callbacks needed to open
GIO connections use its serviced local context. Commands and D-Bus calls are
bounded (500ms/300ms respectively); GIO connection establishment is cancellable
at300ms. The startup deadline is five seconds from the start of the attempt;
success is published only after NM State2 and an actual `iw` AP/configured-channel check
before that deadline. The short control RPC queues work: pending acquire returns
state0 and `Response.applied=false`; callers must poll AP status. State1 is
verified active, never simply an accepted NM request. Task35 itself added no new
wire action or state numbers (later helper contracts `1.8.0`/`1.9.0` added
read-only baseline/adoption RPCs and action `11` `profile_status`; see
[system-helper.md](system-helper.md)).

Cleanup/release increments an ownership generation and queues teardown. A
cancelled generation can never publish active. Deactivation uses only the
returned active handle; the returned settings handle is deleted when possible
(volatile NM settings also disappear on disconnect). If activation's result is
unknown, or the NM owner changes, closing the bound GIO client requests NM's
client-lifetime cancellation, but that alone is not treated as shutdown proof.
The helper retains deny-all quarantine for ambiguous activation/owner loss; a
replacement owner's initially inactive property cannot authorize rule removal
or successful revocation. Known activation teardown requires an acknowledged
DeactivateConnection under the original pinned owner followed by inactive
device verification. Explicitly rejected activation or cancellation before Add
can also clean up under that same owner. Failed known-handle cleanup is retried;
unknown activation/owner loss requires operator-supervised restart after NM and
radio state are confirmed stable. This intentionally prefers quarantine over
automatic recovery of ambiguous effects. Service stop makes one bounded final
attempt and retains protection if safe
shutdown cannot be proved. Release reports unavailable while pending, then
status becomes inactive after cleanup. Failed startup never automatically
retries exposure: release/cleanup and a fresh authorized source are required.

SIGKILL leaves protective rules in place; NM's client-bound volatile activation
ends when its helper connection disappears. On the next acquire the helper
reconciles only its reserved, correctly tagged table, only after verifying the
device is inactive, then installs fresh protection. A foreign/untagged table or
an already active device is never deleted/disconnected. The table name/comment
are an exclusive root administration contract, not a defense against a hostile
root administrator.

Recovery first successfully enumerates `nft list tables inet`; failure is not
treated as absence. An existing reserved table must then be readable and tagged.
Installation uses **create table**, not idempotent add, so a concurrently created
foreign table cannot be adopted by the install transaction.
The tag must be the table's own comment; the same text on a rule does not count.

An install or removal that reports failure or times out may still have taken
effect (#519). The helper then lists the table again: it removes a tagged one,
leaves a foreign one alone, and accepts absence. While that listing or removal
fails, the AP stays unavailable and the worker retries on each sweep. No AP of
its own is up at that point, so this cleanup does not wait for the device to be
inactive. One last attempt is made at service stop; a table left behind after
that is reconciled by the next acquire, once the device is inactive.

Production subprocesses use `posix_spawn` with absolute `/usr/sbin/iw` or
`/usr/sbin/nft`, explicit argument vectors, bounded output and a minimal fixed
environment, never a shell. Stdin uses a bounded anonymous memory file, avoiding
pipe-write/SIGPIPE races. Deployment must provide tools at those exact paths.
The sandbox admits AF_NETLINK because these two tools use netlink; GDBus itself
uses AF_UNIX. No service, rules, tools or configuration were installed by this
task.

## Revocation V1 and composition with task36

`PhoneDirectory::take_revocation_v1()` transfers a copied old phone ID and full
transport identity captured **before deletion on the store-owning thread**.
`PairingPolicy` supplies that snapshot directly; `WiredPhoneControl` captures it
in its owner queue and transfers it under its existing mutex. No helper backend
reads the approval store or its file. There is no zero-argument success fallback;
real store adapters must supply the versioned snapshot.

After success or committed-not-durable error703, and never after a pre-commit
error, `ControlService` calls `Confirmation::forgotten_v1(snapshot, progress)`. The AP
`BusClient` calls authenticated `RevokeAP1(t phone_id)->(ut error,reserved)` on
the existing interface. Existing action IDs are untouched. The phone ID is a
bounded idempotency key; AP revocation is necessarily shared-credential-wide.
The full old identity remains in the receiver snapshot for exact BlueZ revocation,
not in NM settings or logs. It is not overloaded into the channel parameter.

Revocation fences pending startup, rotates credentials durably, and evicts all
AP access by deactivating the AP. There is no automatic restart with the new
PSK. Before rotation/deactivation it tightens the owned input chain to deny all
AP input, including projection, so failed NM shutdown retains quarantine rather
than leaving the old credential able to reach the listener. Unverified shutdown
remains an external failure even if quarantine succeeded. Ordinary Invalidate,
release, consumer teardown or receiver loss do not
rotate credentials. A bounded250ms helper wait may return unavailable while
revocation is pending; the backend retains and retries it, with no duplicate
rotation on the same in-flight/completed phone ID. Distinct phone IDs start
distinct rotations. External failures are reported and retained in a bounded
ControlService queue with the exact immutable old snapshot and per-leg progress; since #423
(`69c8cb78`), `ControlService::refresh_consumer_owner` automatically retries pending AP
revocations in the background with bounded pacing and backoff (retrying only the newest
pending AP sequence and settling older pending AP legs on completion), while repeating the
authorized ForgetPhone for that ID also retries external work directly without repeating
store deletion (and `ReconcileBondsV1` settles the bond leg).
Error703 remains703 on every retry; `phone_revocation_ap_pending` and
`phone_revocation_bond_pending` separately expose unfinished work. Acknowledged AP
success is not resent when only bond removal fails, preserving credential bytes.
Do not interpret703 as trust rollback. This retry queue is
process-memory state, not a durable outbox; after a receiver crash/restart an
operator must reconcile any separately failed external operation. NM cleanup
still occurs on receiver loss; persisted credential rotation is not reversed.

The composed daemon routes exact-peer bond revocation to BlueZ using the captured
old identity, never an arbitrary target or all bonds. One1000ms client attempt
budget covers both legs, capped at500ms each with a reservation for the second.
See [system-helper.md](system-helper.md) for ownership, precedence and recovery limits.

## Executable host proof and limits

```sh
cmake --build build/host-dev -j2
ctest --test-dir build/host-dev -L system_helper --output-on-failure
ctest --test-dir build/host-dev -LE system_helper -R 'trust|control_service|wired_e2e' --output-on-failure
build/host-dev/aa_nm_ap_test --gtest_filter='NmDaemon.HappyStartProjectionIsolationAndRollback:NmDaemon.CommittedForget703ReachesRealDaemonButPrecommitDoesNot:NmDaemon.OwnerLossCannotUseReplacementInactiveAsShutdownProof'
```

`aa_nm_ap_test` starts fresh private dbus-daemon instances and the **actual
aa-system-helper binary**, serves a GDBus NM double with the official signature,
and drives the real BusClient/authorization/backend chain. Only the privileged
`iw`/`nft` boundary is replaced with a framed AF_UNIX service; private mode
**never execs** privileged tools. Private mode requires an explicit fifth command-socket argument for standalone NM,
or explicit `--combined SOCKET` for both adapters (optionally followed by `--managed`
for managed BlueZ fixture mode), and is refused for root or setuid processes.
Four-argument private mode supplies BlueZ only with AP unavailable. There is no
environment switch that enables fake commands in production.

Host tests prove RPC/profile construction, sequencing, failure
behavior and filesystem policy, not a physical DHCP lease or kernel firewall.
At the end of Task35, RTL8822CE configured-channel operation, real five-second
startup, phone join/revocation, effective kernel firewall isolation, Jetson RSS,
and installed-service/sandbox behavior were **TARGET BLOCKED**. Since then, live
runs have shown the receiver-owned AP on channel 36 with the rebuilt driver and
a phone joining it (#73, [jetson-wifi-driver.md](jetson-wifi-driver.md)), while
wireless qualification (#186, #187) and installed-system qualification (#191)
remain open.
