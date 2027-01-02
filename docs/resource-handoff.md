# Resource handoff: infotainment lends the Jetson's hardware to Android Auto (#269, #235)

> **Stale / Historical Design Document:** This document records the pre-implementation
> design written when the receiver contract was at `1.4.0` (before rows 2–9 landed).
> Many `[V]` `file:line` citations in §1, the §2.6 D-Bus wire sketches (e.g.,
> `RevokeResource`, `ReleaseAll`, and `ResourceChanged` signatures), and the §7
> future-work wording are **stale** relative to `main`.
>
> **Implementation status:** Rows 2 (installation modes), 3 (grant core, `1.16.0`),
> 4 (managed session selection, `1.17.0`, with managed wired approval of a never-approved
> USB phone in `1.23.0`, #455), 5 (managed screen gate, `1.18.0`, plus
> `kInputKindBind` `screen.open_token` in `1.21.0`), 6 (managed Wi-Fi, `1.19.0` /
> helper `1.8.0`), 7 (managed Bluetooth, `1.20.0` / helper `1.9.0`), and 9 (managed
> sleep, `1.22.0`) have landed; row 8 has experimental host replay
> (`tests/managed_audio/main.cpp`), leaving production row 8 (audio) and row 10
> (production enablement).
>
> **Normative authorities:** [INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md),
> [docs/dbus/org.custom.AndroidAutoReceiver1.xml](dbus/org.custom.AndroidAutoReceiver1.xml),
> [docs/dbus/org.custom.AndroidAutoSystemHelper1.xml](dbus/org.custom.AndroidAutoSystemHelper1.xml),
> and [installation-modes.md](installation-modes.md).

This is a design. See [installation modes](installation-modes.md) for the row 2 implementation. Each PR that
implements a part edits `docs/INTEGRATION-CONTRACT.md`, the D-Bus XML, the validators, the reference tools and the
infotainment checklist together.

Tags:
- **[V]** read in this repository's code or docs (file references given);
- **[M]** measured, with the source named;
- **[A]** assumed, not yet checked; each has a live check in §7 or a question in §8;
- **[P]** proposed by this design.

The owner's decisions in #269 are fixed:
- infotainment owns the Jetson and decides; Android Auto (AA) has no policy of its own, obeys and reports;
- infotainment may take any resource back at any time;
- the session and the sound survive a crash of the screen app;
- infotainment pairs phones and keeps the one phone list;
- a separate standalone mode stays, and the two modes never mix;
- from #235, infotainment owns audio end to end and gets the full PCM of every AA stream, kept separate, with timing
  it can trust (lighting follows the speakers);
- no-loss playout is the rule on both transports; a change goes through #247.

## 1. Current state

What AA does today with each resource, and what happens when the registered consumer goes away.

| Resource | Who holds it today | On consumer loss today |
|---|---|---|
| Wi-Fi / AP | The root helper runs the NetworkManager AP. The receiver asks for it when a wireless admission starts and the AP is inactive (`tools/wireless-receiver/Runtime.hpp:250`); the acquire consumes a one-use helper grant before any effect (`src/helper/SystemHelper.cpp:89`) [V]. No production code calls `release_ap` [V]. The AP stays up across an ordinary `StopProjection` [V]. Each activation gets a fresh SSID and PSK (`src/helper/nm/Backend.cpp:102`) [V]. The AP needs an idle NetworkManager device and must be the only `iw` interface (`src/helper/nm/Backend.cpp:63`, `src/helper/nm/Commands.cpp:96`) [V]. | Teardown sends `Invalidate(generation, 0)` (`src/helper/BusClient.cpp:127`), which starts AP cleanup (`src/helper/SystemHelper.cpp:122`) [V]. Receiver death: the one-second sweep starts the same cleanup (`src/helper/SystemHelper.cpp:150`) [V]. Deactivation, device check and firewall removal then run asynchronously, and ambiguous activation or a NetworkManager owner change leaves a deny-all quarantine (`docs/networkmanager-ap.md`, "Lifecycle and isolation") [V]. |
| Bluetooth | The adapter is shared (#136); infotainment owns HFP (#160). The helper requests its AA RFCOMM profile from startup (`profile_requested{true}`, `src/helper/bluez_adapter/Platform.hpp:39`), registers as BlueZ's default agent (`src/helper/bluez_adapter/Platform.cpp:176`) and keeps the adapter non-discoverable and non-pairable outside its 60 s windows (`quiet()`, `:108`; `src/helper/bluez_adapter/Peers.cpp:128`) [V]. Observing a phone follows the table in `system-helper.md`, "Peer selection": the named phone (`PollNamedPeerV1`), or standalone without a name, the unnamed rule (#244, `src/helper/bluez_adapter/Peers.cpp`) [V]. AA never deletes or cancels a pairing [V]. | Pairing requests close (`src/ipc/ControlService.cpp:25`). The profile stays requested and the agent registered; a later pump registers them again (`src/helper/bluez_adapter/Platform.cpp:153`) [V]. |
| Audio output | Three playback roles are advertised (media 48 kHz stereo, guidance and system 16 kHz mono; `tools/wireless-receiver/ServiceDescription.hpp:19`); the router has four role slots [V]. AA ducks and mixes them into one stereo stream through one `pulsesink` (`include/aa/audio/AudioMix.hpp:18`, `src/audio/gstreamer_adapter/GstAudioSink.cpp:311`) [V]. Playout is lossless upstream of the sink; a recoverable sink stall can still lose the write in progress (#232) [V]. Phone focus is answered locally: `release` gets loss, anything else gain (`src/app/WiredSession.cpp:555`) [V]. | Projection stops, so audio stops. |
| Video, GPU, screen | The receiver forwards encoded units over `video.sock`; decode and the future GPU path run in the consumer's process (`docs/gpu-video.md` §2) [V]. Video is forwarded only in projected focus, and discarded units are still acknowledged (`src/channels/AvSink.cpp:234`) [V]. The sink resets to projected focus and sends it at setup, then adopts whatever focus the phone requests (`src/channels/AvSink.cpp:74`, `:139`, `:272`) [V]. Default IDR recovery first nudges projected focus, then escalates to a native-then-projected toggle; a failed restore ends the session (`docs/video-pipeline.md`, "Video IDR recovery"; `src/app/WiredSession.cpp:991`) [V]. The supervised wired child waits for a video attachment before its version request (`tools/wired-receiver/main.cpp:1318`) [V]. A lost video socket can be replaced within the same request (`tools/wireless-receiver/ManagedVideo.hpp:40`) [V]. | Projection stops (`tools/wireless-receiver/Supervisor.hpp:203`) [V]. |
| Start and selection | The supervisor picks a transport: an approved wired phone goes first and ends a waiting wireless attempt (`tools/wireless-receiver/Supervisor.hpp:240`, `:293`) [V]. Standalone wired with a consumer that never called `StartProjection` projects while the phone is attached (contract §7) [V]. | — |
| Input | One same-UID sender on `input.sock` (`tools/wireless-receiver/Runtime.hpp:225`); touch reaches the phone only in projected focus (`src/channels/AvSink.cpp:79`) [V]. | Ends with the projection. |
| Microphone | Endpoint advertised, capture a disabled seam (`include/aa/audio/Microphone.hpp:46`) [V]. | — |
| Power | No sleep handling or inhibitor in AA [V]. | — |

The 1.4.0 video settings let the active consumer choose a decoder route and picture profile. Follow the [video handoff checklist](INTEGRATION-CONTRACT.md#10-infotainment-handoff-checklist) for how to apply the route and report its result. Display description and resource-grant changes are later work.

The registration is the root of everything. The receiver checks its owner about once a second and tears down when the
name is gone (`src/ipc/ControlService.cpp:108`, `src/ipc/dbus_adapter/ControlBusService.cpp:151`); the helper's
cleanup then runs asynchronously [V]. A completed wireless eligibility path has a 10 s grace
(`src/app/HandoffEligibility.cpp:250`), but the supervisor drops the request anyway [V].

## 2. The grant model [P]

### 2.1 Core rules

- **G1 Identity.** A grant id is the tuple (receiver incarnation, registration, resource, number).
  - The *incarnation* is a random 64-bit value drawn at receiver start. It is reported by `GetCapabilities`.
  - The *registration* is the `consumer_id`.
  - The *number* is per resource and strictly increasing.
  - Every grant call names the incarnation it expects. A call for another incarnation fails `Error.StaleIncarnation`
    and changes nothing.
- **G2 Revoke closes admission at once.** Acquiring and using a resource need a live grant. After a revoke, the only
  work allowed is retirement of the closing hold: AP teardown, Bluetooth retirement (closing connections and refusing,
  #535), focus loss, stream close. Every
  in-flight operation stays fenced by (incarnation, registration, grant, operation number) until it is quiescent. A
  late completion changes no state, and starts its own effect's cleanup.
- **G3 Proof.** A resource is `released` only on proof of backend cleanup for this incarnation (§2.3). Until then it
  is `revoking`. When the deadline passes, or the proof source is lost, it is `unproven`. No new grant of a resource
  is accepted while it is `revoking` or `unproven`.
- **G4 Process death is never proof.** Not of the receiver, the helper, the daemon or the screen app. Stopping
  `aa-receiver.service` (a user unit, so infotainment's user can stop it) ends the receiver's work. It proves
  nothing. Proof comes only from the proof owner named in §2.3.
- **G5 Deadline.** The deadline is absolute on the monotonic clock, fixed when the revoke is accepted. A second
  revoke of the same grant can only shorten it. A repeated identical revoke returns the current state and extends
  nothing.
- **G6 Barrier.** `ReleaseAll` revokes everything and raises a barrier with its own increasing generation, which it
  returns. Until `ResumeGrants` for exactly that generation, new grants, new starts and transport retries are refused
  on every transport, wired included.
  - `ReleaseAll` under a raised barrier returns the same generation and can only shorten the deadline.
    `ResumeGrants` for a lowered generation changes nothing; for any other it fails `Error.StaleState`.
  - A managed receiver starts with a barrier raised, so a restart during sleep never opens it. Infotainment reads the
    generation from `GetResources` and lowers it.
  - One aggregate result is reported: all `released`, or the list still `revoking` or `unproven`.
- **G7 Conditional decisions.** `Grant` names the `want_id` it answers (0 for an unsolicited grant) and the grant it
  replaces (0 for none). `Refuse` names the `want_id`. If either no longer matches, the call fails `Error.StaleState`.
  Replacement terms take effect only after the old hold is proven released.
- **G8 Outcomes.** These cases are kept apart:
  - old incarnation: `StaleIncarnation`;
  - another registration's grant: `PeerUnauthorized`;
  - unknown: `MalformedRequest`.
  A retired grant's final state and reason stay queryable (`GetGrant`), with the last 64 per registration kept in
  memory.

### 2.2 States

| State | Meaning | AA holds hardware |
|---|---|---|
| `idle` | No grant, no need. | no |
| `wanted` | No grant; AA needs it for what infotainment asked. Carries a `want_id`. | no |
| `refused` | Infotainment said no (reason). AA reports a typed wait. | no |
| `granted` | Valid grant, not in use (for example no session). | no |
| `acquiring` | Valid grant, effect issued, not yet confirmed. | maybe |
| `active` | Valid grant, effect confirmed. | yes |
| `revoking` | Admission closed, cleanup running, deadline not passed. | maybe |
| `unproven` | Deadline passed or proof source lost, without proof. Visible to infotainment. | unknown |
| `released` | Proof received; reported once with a reason, then `idle`. | no |

```text
idle ─need─► wanted ─Refuse─► refused
idle|wanted|refused ─Grant─► granted ─use─► acquiring ─confirmed─► active ─done─► (cleanup) granted
granted|acquiring|active ─Revoke / registration ends / ReleaseAll / hardware lost─► revoking
granted|active ─Grant(replaces)─► revoking (old hold) ─proof─► granted (new terms)
revoking ─proof─► released ─► idle          revoking ─deadline or proof source lost─► unproven
unproven ─proof (late)─► released ─► idle
```

Going from `active` back to `granted` (the session ended) also waits for proof before the next `acquiring`.

### 2.3 What counts as proof

Each part has one proof owner. Anything ambiguous stays `unproven` until resolved.

| Resource | Owner | Proof of cleanup, for this incarnation |
|---|---|---|
| `wifi` | helper | No acquire pending, the AA AP profile inactive under the pinned NetworkManager owner, no credential release outstanding, firewall table removed. A known quarantine is `unproven:quarantine` and blocks the uplink restore (§4.1). |
| `bluetooth` | helper | No bootstrap authority, active connection, reconnect window or adoption open, and the helper confirms it is refusing connections on the current BlueZ owner (`GetBluetoothBaselineV1` = `refusing`, #535). In managed mode the AA profile stays registered after its first grant and connections are refused per connection instead of calling `UnregisterProfile`. |
| `audio` | infotainment, receiver | Infotainment reports its output drained or cancelled. The receiver proves its own fences: streams closed, every queued frame accounted for (§4.3), focus loss sent if the phone link is up. A link already gone needs no focus message. |
| `screen` | infotainment, receiver | The receiver: gate closed (§4.4), queued units and input dropped and counted, no unit forwarded since. Infotainment: decoder and GPU released in its own process. |

After the receiver restarts, every resource begins `unproven` until its proof owners report a clean baseline for the
new binding. The supervisor polls both helper baselines (`GetBaselineV1`, `GetBluetoothBaselineV1`) even
before selection and during USB use. A change of helper owner invalidates both samples.

For `screen`, the startup report covers the receiver side. Before opening listeners, the receiver checks
its gate and attachment state and binds a per-UID abstract Unix socket. Every managed wired media worker
inherits that socket alongside the input listener and holds it even if its parent is killed. Until the bind
succeeds, the new receiver keeps dispatching control calls with `screen` unproven and leaves media closed.
An old socket pathname alone proves nothing. The receiver cannot inspect decoder or GPU work in infotainment.
Infotainment must retire any such work before granting `screen` in the new incarnation. Attachment numbers
and `ConfirmScreenRetired` apply only within their original incarnation (§4.4).

### 2.4 Authorization

- Grant calls follow the existing `admit()` rule: session UID, owner of the registered name, active registration
  (`src/ipc/ControlService.cpp:127`) [V].
- In managed mode the registration must also own the bus name provisioned in the mode file (§3.3). Otherwise any
  same-UID process that registers first would hold the hardware.
- The audio attachment must be bound to the registration: a file descriptor handed to the registered consumer, or a
  handshake that names the registration. Socket credentials alone are not enough. The audio document (§4.3) fixes the
  mechanism.
- `video.sock` and `input.sock` stay an explicit same-UID boundary. That is the product choice, because any
  same-UID process can already read the daemon's memory.
- The helper still trusts only the receiver executable and never learns about grants. A grant instructs the
  receiver. It adds no privilege.

### 2.5 Crash and restart

Nothing about grants is persisted. Cached desired settings may drive a fresh request; they never restore authority.

| Lost first | Required outcome |
|---|---|
| Screen app | Same phone session and speaker timeline. Gate closed; old video and input fenced until a new attachment. |
| Daemon (receiver and helper live) | Registration retired at once, all grants revoking. A returning daemon gets fresh authority and no re-grant is accepted until old effects are proven clean (G3). |
| Receiver | The phone loses its transport. A new receiver starts every resource `unproven` and requires each helper baseline before granting that radio. Restarting the receiver before the helper's sweep cannot skip cleanup. |
| Helper | New privileged operations are refused. Old helper results are invalid. `wifi` and `bluetooth` stay `unproven` until a returning helper reports its baseline. Wired and unrelated grants keep going. A returning helper starts without a managed profile request (§3.3). |
| Daemon and receiver | In either restart order: fresh registration, plus a barrier on the old helper cleanup. |
| Helper plus either peer, or all three | Every pending effect stays `unproven` until the new backend owner reports a safe baseline. No saved grant, comparison, stream report or result restores authority. A known quarantine blocks the uplink restore and is visible to infotainment. |

### 2.6 D-Bus sketch

These are consumer-only additions to `org.custom.AndroidAutoReceiver1` (at `1.4.0` today), feature-detected through
`GetCapabilities`. Names may change; the rules above may not.

| Member | In → Out |
|---|---|
| `GetResources` | → `a{ss}`: per resource `state`, `grant`, `want_id`, `reason`, `deadline_ms_left`; the raised `barrier`; the `screen` attachment generation |
| `GrantResource` | `t incarnation`, `s resource`, `t want_id`, `t replaces`, `a{ss} terms` → `t number` |
| `RefuseResource` | `t incarnation`, `s resource`, `t want_id`, `s reason` |
| `RevokeResource` | `t incarnation`, `s resource`, `t number`, `u deadline_ms`, `s reason` |
| `GetGrant` | `t incarnation`, `s resource`, `t number` → `a{ss}` final state and reason |
| `ReleaseAll` / `ResumeGrants` | `t incarnation`, `u deadline_ms`, `s reason` → `t barrier` / `t incarnation`, `t barrier` |
| `ConfirmScreenRetired` | `t incarnation`, `t number`, `t attachment` (§4.4) |
| `StartSession` | `t incarnation`, `s transport`, `t phone_id` (§3.1) |
| `ListAttachedPhones` | → `aa{ss}`: approved phones AA can see now, with transport |
| `ResourceChanged`, `PhonesChanged` (signals) | `s resource`, `t number`, `s state`, `s reason` / none. No identifiers. |

Reasons are closed, identifier-free sets:
- refusal: `busy`, `user_declined`, `not_now`, `sleeping`, `policy`;
- revocation: `user`, `other_app`, `sleep`, `shutdown`, `policy`;
- release or unproven: `revoked`, `session_ended`, `hardware_busy`, `hardware_lost`, `helper_unavailable`,
  `deadline_missed`, `quarantine`, `registration_ended`.

Keys: `resources.mode`, `resources.incarnation`, `resources.control`, `resources.<r>`. A standalone receiver reports
`resources.mode=standalone` and refuses every grant method with `Error.IllegalTransition`.

## 3. Start, selection and modes [P]

### 3.1 Infotainment authorizes every start

- `StartSession(transport, phone_id)` is the only way a managed session starts. It needs the grants that transport
  uses (`wifi` and `bluetooth` for wireless).
- Device detection never starts anything. A USB attach or an observed Bluetooth peer only updates
  `ListAttachedPhones` and emits `PhonesChanged`.
- A never-approved USB phone gets one probe-only wired worker (accessory switch and store check, no session, picture
  or sound). When the store refuses it, the receiver sends the registered consumer a `PairingRequest`, and
  infotainment asks its owner before any projection. A yes is the usual durable `ConfirmPhonePairing`; the phone then
  appears in `ListAttachedPhones` with an approved `phone_id` for `StartSession`; an approval whose save is not
  confirmed authorizes nothing until a later directory sync confirms it. A no, or no answer, means no further prompt
  until the phone is unplugged. No probe runs between `ReleaseAll` and `ResumeGrants`; a running one is stopped and
  reaped and counts as `transport` until then. No probe starts while a wireless session is selected or running, and a
  wireless start waits until a probed phone is back in phone mode (#539). See
  [managed wired approval](INTEGRATION-CONTRACT.md#managed-wired-approval) (#455).
- The supervisor's transport arbitration, wired-first takeover and the legacy wired auto-project path are
  standalone only. In managed mode a running session is replaced only by a new `StartSession` from infotainment.
- With no phone named, AA waits. It never falls back to the first or the only phone observed.
- Changing, clearing or forgetting the named phone while work is pending fences that work, as a revoke does (G2).
- Infotainment's defaults implement owner decisions:
  - start on click, with connect-automatically as a user setting;
  - for a known USB phone, "Open Android Auto?", and nothing starts until the user accepts. The user can change this
    default.
  "In use", "use the cable" and "connect anyway" are infotainment's decisions too.
- Infotainment's phone list is the product authority. AA's approval and bond records are an admission cache under it
  (§4.2).

### 3.2 Two consumers

The infotainment repository already runs two processes [V]: `infotainmentd` (persistent) and `infotainment-ui`
(screen).

| Role | Process | Holds |
|---|---|---|
| Control consumer | `infotainmentd` | Registration, grants, `StartSession`, phones, audio |
| Video consumer | `infotainment-ui` | `video.sock` and `input.sock` only; no D-Bus registration |

- Losing the registration ends every grant.
- Losing the video connection only closes the screen gate (§4.4). The next attachment waits until the old one is
  proven retired.
- Today's single consumer (the reference display, older infotainment builds) keeps working in standalone mode,
  unchanged.

### 3.3 Managed and standalone never mix

- **One mode per installation.** It is set in a root-owned, world-readable file next to `ap.conf`, with the same path
  rules. The file also names the managed consumer's bus name.
- **Checked before any side effect.** The helper checks before it requests a profile, registers an agent or touches
  the adapter. `aa-wireless-receiver`, `aa-wired-receiver` and the supervised wired child check before any helper
  call, sink or listener. On a mismatch each refuses to start, and nothing falls back.
- **Mixed versions fail closed.** A query is not the guard, because an old helper or an old wired binary acts before
  any query.
  - Managed mode is a deployment boundary at unit level, checked before any AA binary runs, so a binary without
    managed support cannot start in managed mode. That also holds after a rollback or a partial upgrade.
  - Compatibility queries are allowed before operational calls.
  - Row 2 picks the mechanism.
  - Standalone with old and new versions in any mix behaves as today.
- **Default:** `standalone`. **Switching is a serialized handoff**, in both directions:
  1. The mode file is durably set to `switching`. In that state, also after a rollback or power loss, AA may only
     clean up and prove: it acquires nothing, requests no profile and registers no agent.
  2. The outgoing owner fences its operations and proves cleanup (§2.3): AA for what it holds, infotainment for the
     adapter, agent, uplink, output and GPU work that overlap. Stopping units is not proof (G4).
  3. Only with every proof in hand is the new mode written and startup allowed. A missing or ambiguous proof leaves
     `switching`, visible to the operator.
- **Managed guarantees:**
  - no `pulsesink`;
  - no agent, `Pairable` or `Discoverable` change ever; the AA profile is registered only on a live `bluetooth` grant
    (and kept registered thereafter, refusing per connection without a live grant, #535), never registered on startup
    or BlueZ owner restart, and never unregistered on revoke, session end, receiver end or registration loss;
  - no AA pairing window;
  - every hardware effect goes through one gate: acquire and use need a live grant; retirement is the only other
    effect allowed (G2).
- **Standalone:** today's behaviour. Infotainment, seeing `standalone`, grants nothing and runs no Bluetooth agent
  or Wi-Fi uplink against it.

## 4. Each resource [P]

### 4.1 Wi-Fi

- The helper keeps the NetworkManager AP, the firewall table, the PSK and the credential fence. Infotainment never
  sees the SSID or PSK.
- AA moves to `acquiring` only under a live grant, during a session that infotainment started for wireless. When the
  session ends, AA calls `release_ap` (its first production caller) and waits for proof (§2.3).
- **Revoke mid-session:**
  - stop admission;
  - send `ByeByeRequest` with a bounded wait (new: today AA only answers the phone's own request,
    `src/app/WiredSession.cpp:585`);
  - close the transport;
  - tear the AP down, which deauthenticates the station whatever the phone replied.
  A re-grant means a fresh wireless bootstrap. No credentials need rotating, because the next activation is fresh [V].
- **Uplink handoff** (infotainment's side):
  - hold station autoconnect off from before the grant until the uplink is restored, and restore it after a refusal,
    a failure or a recovery;
  - never restore the uplink while `wifi` is `revoking` or `unproven`, because a quarantine denies traffic;
  - check association, address, route and DNS separately from AA's release.
- **Measured** on the A26 (#73 retest, window 18) [M]: the helper raised the AP on channel 36 13 s after the uplink
  dropped. After AP teardown the Jetson re-associated at once, but DHCP failed 8 times and the uplink took about
  3.5 min to return. [#338](https://github.com/zucch1/android-auto-jetson/issues/338)
  tracks the recovery delay.
- **One radio.** AP and station together are unsupported by this deployment and unproven on this module (the helper
  rejects any second `iw` interface [V]). See §8 Q3.

### 4.2 Bluetooth

| Standalone (today) | Managed |
|---|---|
| Helper is the default agent and keeps the adapter quiet | No AA agent and no quiet path anywhere. Infotainment's agent owns pairing. It also authorizes the AA service UUID for adopted phones. The helper keeps its exact-identity check on every RFCOMM connection to its profile. |
| AA pairing window and comparison | Refused, and so is `RequestAddPhone`. Wired approval needs no Bluetooth: the receiver opens the request itself for a refused never-approved USB phone ([managed wired approval](INTEGRATION-CONTRACT.md#managed-wired-approval), #455). The supervised worker runs with `--no-bus`, so its probe mode hands the refused identity to the supervisor over the private worker channel. |
| `PollPeerV1` (unnamed, standalone only) or `PollNamedPeerV1` (the phone the receiver names) (#244) | The helper observes only the phone named in `StartSession` (as `PollNamedPeerV1` does) and ignores every other device. |

**These prohibitions stay literal (#136, #160).** AA never calls `Connect`, `ConnectProfile`, `Disconnect`,
`DisconnectProfile`, `CancelPairing` or `RemoveDevice`. HFP, calls and Bluetooth media belong to infotainment and work
whatever AA trusts or revokes.

**Adoption of a phone infotainment paired.** Infotainment calls `AdoptBondedPhone(address, adapter)` after its own
user prompt. The transaction:

| Step | Change | If it stops here |
|---|---|---|
| `prepared` | The helper verified that the exact device is `Paired` and `Bonded` under its current BlueZ object incarnation. Single use, 60 s, bound to sender, registration, request, device, adapter and incarnation. | Nothing kept; outcome `failed`. |
| `provisional` | The helper records the identity as provisional for this adoption. It is not in `managed-bonds`, a `revoked-bonds` entry stays, and nothing can authorize a reconnect. | Reconciliation drops the provisional entry; revoked history stays. |
| `stored` | The receiver durably writes the trust row with a marker tied to this adoption. | Not admitted. An older approved row without this marker never satisfies the commit. |
| `committed` | The helper admits the identity to `managed-bonds` and clears any revocation, but only if the stored marker matches this adoption. | Done. |

- A crash at any step before `committed` falls back to "not adopted". A stale approved row, or a revocation cleared
  by an earlier run, never admits. Row 7 fixes the journal layout.
- `ForgetPhone` or a `bluetooth` revoke before `committed` wins. The transaction ends, the provisional entry is
  dropped, and any row already written is retracted. After `committed`, the same calls are an ordinary forget or
  revoke of an admitted phone.
- Removing a bond stays infotainment's. Order: `ForgetPhone` first, then infotainment's `RemoveDevice`.
- `LookupPhone(address, adapter)` returns the `phone_id` of a phone AA already approved, so infotainment can attach
  its list to AA's cache without AA giving out addresses.
- Revoking `bluetooth`, ending a session, ending the receiver and registration loss do not unregister the AA profile
  in managed mode (#535): closing the RFCOMM listening socket while a phone is connecting deadlocks kernel 6.8
  `rfcomm` and hangs `bluetoothd` until reboot. Instead, the helper registers the profile on the first live grant
  (and again only if BlueZ drops it), closes any active RFCOMM connection and bootstrap window on revoke or cleanup,
  and refuses every subsequent `Profile1.NewConnection` slowly per connection (taking the socket silently with no
  credentials sent, no session started and no presence reported, closing it after 5 s — or earlier on hangup, when
  `StartSession` makes a phone welcome, or once a helper stop has unregistered the profile; bounded to 4 held sockets total and 1 per device,
  with `org.bluez.Error.Rejected` beyond that) while no `bluetooth` grant is live or for any phone other than the
  one named in `StartSession`. Release proof (`GetBluetoothBaselineV1` = `3`, `refusing`) confirms the helper holds no
  active session connection and is refusing (and does not wait for held refused sockets); an older `1.9.0` helper
  (`1`, `clean`) is never mistaken for that, and after a helper restart the first check reports `unproven`
  (`helper_unavailable`) before a later check accepts the returning helper's `refusing` baseline.
  Stopping the helper unregisters the profile, but only while no phone can be connecting: when no Bluetooth device is
  linked, or when every linked one has a connection held silently as above. It waits at most 6 s for that, while the
  hotspot retires in parallel (#544, [Stopping the helper](system-helper.md#stopping-the-helper)).
  **Remaining gaps:** a crash of `aa-system-helper`, a stop that reaches those 6 s, stopping or restarting `bluetoothd`,
  and removal of the Bluetooth adapter still close the listening socket and retain the kernel 6.8 `rfcomm` exposure.

### 4.3 Audio

This document fixes ownership, the grant and the requirements. The audio protocol gets its own document under #235
after the bench tests below. Shared memory, track metadata and the microphone stay out.

**Ownership.** Infotainment owns mixing, ducking, focus decisions, routing, volume, output and clock. In managed mode
AA does not mix, duck, resample or rate-correct. Its `pulsesink` path, the sink-side hold, retime and rate correction
of #229 and #243, and #232, #236 and #247 stay with standalone.

**Grant.** `audio` lets AA deliver PCM and accept phone focus requests. Revoking it means AA sends focus loss (if the
phone link is up), stops delivery and accounts for every queued frame. The AAP session stays.

**What AA must deliver:**
- every advertised stream separately, decoded to 16-bit PCM at its own rate (three today, 256,000 bytes/s in total
  before framing), with a stable stream identity;
- a content time per frame from one AAP content-clock mapping shared with video;
- no silent loss: every frame AA does not deliver is accounted for, with a cause;
- an explicit `unknown` state when AA cannot know.

**Requirements the protocol must meet** (from review P1-7 and P1-8):
1. **One content clock.** Audio and video use one mapping from phone time to content time, defined for warm-up,
   discontinuities and rate changes. A shared unit alone is not enough.
2. **Schedule and observation kept apart.** The consumer gives a forward-looking presentation schedule (when each
   frame will leave the output, device latency included), which lighting and video use. Separately it gives the
   observed output position, used for checking. Both are per output route, with epochs, validity bounds and explicit
   `unknown` on stall, route change, suspend or restart. The consumer defines how frames map through its resampling
   and mixing.
3. **Video follows the schedule**, not a stale media-only report. The existing A/V gates stay. Going past the 700 ms
   hold cap counts as a measured failure until the owner approves a recovery envelope (#247).
4. **One credit per AAP delivery**, with its owner defined at each stage: decode, queue, kernel, consumer, output.
   Space is reserved for deliveries already credited. Packets bigger than the bound have a defined behaviour.
   A socket send proves only that the kernel took the data.
5. **Loss accounting survives EOF.**
   - AA's counters are kept across a socket EOF.
   - Each stream instance has an epoch.
   - Cumulative accepted, presented and dropped watermarks are kept, with gap ranges.
   - A terminal summary reconciles submitted with presented, discarded and unknown.
   - A range lost with a process is recorded as `unknown`.
   - A jump in phone timestamps is a *suspected* gap until a calibration tells capture loss from pause or reset.
6. **No-loss binds the grant terms.** While a grant is live, no term may allow a discard in steady state or in stall
   recovery: that needs #247 and the owner. Accounting for a discard does not make it lossless. Cancelling what is
   queued is allowed only on an explicit revoke or at session end, and is accounted for. Within that, queue bounds
   and timeouts are infotainment's terms, and AA picks none. The protocol document keeps this rule.
   **Exception (2027-01-02):** sound beyond the granted capacity is dropped and counted as `overflow`, because the phone
   doesn't wait for a withheld credit and the session would end ([audio-handoff.md](audio-handoff.md) §5, after #60).
7. **Focus is scoped.** Requests and replies are scoped to the live session and the `audio` grant, so a late gain
   cannot undo a revoke. The phone's request names only a focus type (`include/aa/protocol/Messages.hpp:110`) [V],
   so the stream is `unknown` unless a source for it is defined.

**Leading candidate.** Timestamped PCM inline on a new same-style `AF_UNIX` `SOCK_SEQPACKET` socket, bound to the
registration, with one presentation clock. A cumulative position snapshot with explicit discontinuities is preferred
over a reply per record, if it meets the timing requirements. Native PipeWire streams from AA are the alternative.
Today's `pulsesink` fails the per-stream and timing requirements and stays standalone only.

**Order of the bench tests** (owner decision, 2026-12-31):
1. **Choose the transport on a loopback bench**, on one machine and without external hardware. It captures the
   monitor of the sink. `tests/audio_bench/bench.py` runs it and judges the limits below that a loopback can judge.
   On the Jetson the socket runs first. PipeWire runs only if the socket fails, because it needs the socket anyway and
   loses audio silently when one of [its three rules](#pipewire-gate) is broken.
2. **Capture the line output externally, once, on the chosen transport.** This stays required. It comes before the
   contract is frozen and before production.

A sink's monitor shows what the mixer handed to the sink. It cannot show what the HDMI device or the screen adds
after that: their delay, their own clock, or sound they lose. Only the external run judges that part.

- **Same conditions for every option that runs:** native playback, mixer and lighting inputs, sink, source blocks, buffering
  matrix and stall points.
- **What the PipeWire option must show first:** distinguishable PCM, timestamps, discontinuities and bounded pressure
  reach infotainment before its mixer. [Shown for one configuration](#pipewire-gate).
- **Measurement method:**
  - correlated audio markers, captured at the sink's monitor on the loopback bench, and at the line output in the
    external run;
  - video paint and lighting timing synchronized to the external capture;
  - steady drift and CPU;
  - at least 2.5 h, past the 1.5-2.3 h degradation window of #80, in both tests.
- **Conditions covered:** a route change, producer and consumer stall, disconnect, guidance without media, and
  recovery beyond 700 ms.
- **Pass criteria, fixed before the run** [P]:
  - the existing A/V clauses unchanged (A/V ≤ 50 ms, the window-mean clause, and steady audio latency
    ≤ 200 ms on USB or ≤ 300 ms on Wi-Fi under [#186](https://github.com/zucch1/android-auto-jetson/issues/186));
  - schedule against captured output within 5 ms at p99 and 10 ms at worst in steady state;
  - `unknown` reported within 100 ms of a stall or route change;
  - submitted = presented + discarded + unknown, exactly, in every run;
  - receiver CPU within its existing gate.
- **Allowed results:** the socket option passes, the PipeWire option passes, or **neither passes**. If neither
  passes, the audio document records what failed and the owner decides.
- **No evidence is never a pass.** A limit needs evidence for the whole time it applies to. Missing or expired
  evidence fails it, and a condition that was left out keeps the run from passing.
- Raw captures stay out of evidence exports (`tools/qualification/check_privacy.py`).

| Limit | Loopback bench | External run |
|---|---|---|
| Schedule error p99 and worst | against the sink's monitor | against the line output |
| Observed output position | against the sink's monitor | against the line output |
| `unknown` after a stall or route change | yes | yes |
| Exact accounting, per stream and channel | every sample | markers |
| Audio latency | from delivery in AA to the sink | to the line output |
| Steady drift | without a device clock | with the device clock |
| CPU | the bench's AA side only | the real receiver |
| A/V, paint and lighting | no | yes |

#### Reading a loopback result

The two profiles use the same r4 arrival pattern after removing slow wander over five seconds. Select one with
`--profile`. Each uses four credits per role and a 256-frame graph cycle (5.33 ms) by default.

| Profile | Peak replay lateness | Mixer depth | Steady latency limit |
|---|---:|---:|---:|
| `wifi` (default) | 201.66 ms from r4 | 210 ms | 300 ms |
| `usb` | 45 ms assumed, scaled from r4 | 60 ms | 200 ms |

The USB profile models a link. The [wired measurements](qualification/wired-perf-runbook.md) found 43.3 ms at p99
with the sink on time. The Wi-Fi buffer covers the recorded droughts plus a graph cycle and the source tick.
Running dry in steady playback fails either profile.

The locator correlates long markers, then splits them at the exact sample where the monitor stops, restarts or
changes sink. The judge streams one table in output order, with at most 1 ms of sound per row. Each row identifies
the stream and source positions, both channels, the original packet arrival, the sink, and the schedule and observed
position AA held then. Consecutive silent rows are stored as intervals. The three output repeats of each 16 kHz
sample count separately. A lost channel, an unexplained sample or a hole in a presented prefix fails accounting.

- Replay accepted changes on the selected route only. A barrier clears the old schedule immediately. Compare
  observations retrospectively with the captured content they describe, using the same 5/10 ms checks. Require
  a comparable observation for every playing role before and after a fault. Allow the first observation to arrive
  within 100 ms of starting sound, then require continuous validity. Errors are weighted by channel samples.
- Measure steady delay against phone time independently for each role. More than 5 ms of change or a silent
  interruption outside a declared fault fails the drift check. A new anchor does not restart the measurement.
  Each steady segment starts a new measurement, because its starting delay depends on its first arrivals. So in a
  long run also compare the steady values in `latency.segments`: a delay that grows from one to the next is a finding.
- Suspend schedule and position checks only from the declared fault to the first resumed sample. Both states must
  previously be known, become unknown within 100 ms (from running dry for a producer stall), and stay unknown
  until fresh evidence exists. A new forward schedule may precede sound. A position requires captured sound.
- Measure latency from packet arrival through the last sample. Apply the profile limit before each fault and in
  every segment without a fault, including the one after disconnect. From a fault until that segment ends,
  `recovery_latency` allows only the profile limit plus the captured interruption. Report the number of rows,
  duration, limit and worst latency for each recovery. This mixer keeps every sample and plays at a fixed rate,
  so that interruption shifts the remaining sound. A disconnect has no resumed sound in its segment.
- A credit older than `stall_ms` indicates pressure. It does not invalidate a fresh speaker schedule.
- The `beyond_cap` challenge must exceed 700 ms and resume. Record that hold as `counted_failure` without
  failing the carrier verdict. Every other hold above 700 ms fails. This does not approve a recovery envelope
  under #247.
- After an output stall the mixer waits 20 ms more before sound resumes, so that AA has the new schedule first.
- `not_run` with a missing `segment_end` counts against the carrier until explained. A carrier that loses records
  stops playback that way.

With the bench built, recheck a directory saved by `--keep` without starting a sound server or changing the files:

```sh
python3 -B tests/audio_bench/bench.py build/host-dev/aa-audio-bench --judge DIR
```

This rebuilds the table from `capture.idx`, `capture.pcm`, `packets.csv`, `timeline.csv`, `states.csv` and
`run.json`. Runs saved before profiles retain the earlier 200 ms limit. Early captures lack command settings
and sampled combined route flags every 4 ms. The accepted
timeline and captured sink still identify the active route. State changes between polls cannot be proven.

#### PipeWire gate

Checked with small experiments on PipeWire 1.0.5 and WirePlumber 0.4.17 (x86-64 host, private session), sending 300
records through one 16 kHz role stream. The bench then runs all three roles with the working configuration:

| Set-up | Result |
|---|---|
| Ordinary audio stream | **Fails.** The link carries 32-bit float at the graph rate, so guidance is resampled, and no metadata is negotiated: no timestamp, no discontinuity. |
| Stream in `passthrough` port mode (`adapter.auto-port-config`) | Samples bit-exact at each role's own rate. Timestamp, sequence number, discontinuity flag and a private 96-byte record header arrive with every buffer. |
| The same, consumer stopped for 1 s | **Loses about 100 records without an error**, as the next cycle overwrites the last. |
| The same, but AA starts a cycle only after `trigger_done` for the one before | No loss, and AA is held after one record. |
| The same, buffers taken in the consumer's main thread while that is blocked | **Loses about 100 records.** The consumer must copy them in PipeWire's data thread. |

So the gate is met by one configuration only, and it depends on three rules that PipeWire does not enforce. PipeWire
also has no path back for schedules, positions and credits, so this option still needs the socket for those, and any
client of the same user can open or link to its streams, while the socket belongs to one registration.

#### Still open for the audio document

The prototype returns a credit once the delivery has been heard. With the wired default of one credit, the next
delivery then arrives only after the last one has ended, so playback cannot keep up on either transport. Wired needs
more credits or an earlier return.

### 4.4 Screen, video and GPU

- **A local screen gate in the receiver, independent of phone focus, on both transports.**
  - The gate is open only while `screen` is `active` and a video consumer is attached.
  - **When it closes:**
    - no unit is forwarded and no input is sent;
    - queued units and input are dropped and counted;
    - pending IDR requests and reconnect events from before the close are fenced;
    - AA sends native focus;
    - a phone request for projected focus is answered with native.
  - **When it opens:**
    - AA sends projected focus and requests an IDR;
    - forwarding starts at the first IDR after the open.
  - **Attachments are serialized.** Each video attachment has an increasing generation. After one ends (EOF, a UI
    crash, or a UI that is disconnected but alive), the next stays inactive and the gate closed until `infotainmentd`
    calls `ConfirmScreenRetired` for the old generation: its decoder and GPU work is finished or released. Process
    death alone is not enough (G4). The AAP session and the audio go on meanwhile.
  - Toggle escalation runs only while the gate is open. A failed restore while it is closed does not end the session.
- **Media listeners belong to the managed selection** (#269). On either transport the supervisor opens
  `video.sock` and `input.sock` before starting the transport, even when waiting for the named USB phone.
  An open failure ends that request and closes any partial listener. On cancellation, replacement or run end,
  the supervisor closes both after the transport stops using them. A controlled restart keeps the selection
  and its listeners. Screen revoke alone closes the gate, leaving the phone session and listeners available.
  Attachment numbers and pending retirement survive listener replacement.
- **The supervised wired child** gets explicit pause and resume from the supervisor. A managed session starts with
  the gate closed and no video consumer, on either transport. That is the start path a connect-automatically setting
  and a retried transport both need.
- **Limits and precedence** (#85, #221):
  - in managed mode, infotainment's persisted path and profile choices and its limits in the `screen` terms govern;
  - a lower requested profile applies at the next negotiation;
  - a `screen` revoke removes use at once;
  - an explicit decoder choice never silently falls back (`docs/gpu-video.md` §14).
  - Available today from #221: `ListPhones`, `GetPairingOutcome`, `SetProjectionMode`, `SetTransportEnabled`, and
    the 1.4.0 video settings (`ListVideoOptions`, `GetVideoSettings`, `SetVideoPath`, `SetVideoProfile`,
    `ReportVideoPath`). The display description remains separate #221 work.
- Live assumptions [A]:
  - the phone's video rate in native focus;
  - any audio reaction to native focus;
  - time to a usable IDR after the gate opens.

### 4.5 Input and power

- **Input** follows the screen gate. The sender stays the screen app. Steering-wheel keys reach it through
  infotainment's own bus.
- **Sleep:**
  - infotainment calls `ReleaseAll(deadline, "sleep")`;
  - AA ends the session (bounded `ByeByeRequest`, then the transport), revokes every resource under G2-G5, and fences
    new starts and retries on every transport until `ResumeGrants` (G6);
  - infotainment sleeps only on all `released`. On a partial result it waits, recovers, or aborts sleep.
  AA takes no inhibitor. A wired USB session will usually not survive sleep [A].

## 5. Failures beyond §2.5

| Failure | Behaviour |
|---|---|
| Interface busy at acquire | `hardware_busy`; resource back to `granted` after proof |
| NetworkManager or BlueZ owner change | Existing helper quarantine or invalidation [V]; resource `unproven` until baseline |
| Revoke deadline passes | `unproven(deadline_missed)`; cleanup keeps going; no new grant of it |
| Phone ignores native focus | Units dropped by the gate, acknowledged, counted |
| Consumer stops reading audio | AA queues up to the granted capacity, then drops and counts what follows. The phone session goes on; infotainment may revoke on its timeout |
| Stale, duplicate or foreign call | G1, G5, G7, G8 errors; no state change |
| Mode or version mismatch | Refused at startup, before side effects (§3.3) |

## 6. Security and privacy

- Infotainment owns GNSS and sharing consent. The receiver only accepts
  short-lived fixes after the registered consumer [declares a provider](INTEGRATION-CONTRACT.md#gnss-sharing).
  It never acquires a GNSS device or logs a position. No new hardware grant is needed.

- Infotainment gets no new privileged surface. Proof of cleanup comes from the helper, never from process death.
- In managed mode, raw Bluetooth addresses cross the session bus only as arguments of the consumer-only
  `AdoptBondedPhone` and `LookupPhone`, never in signals or logs. Standalone keeps today's `GetPairingComparison`,
  which returns raw `address` and `adapter` to the registered consumer [V]. `ListPhones` stays redacted.
- Adoption admits only a bond that is paired and bonded at that moment, and only within a live prepare. The human
  approval moves to infotainment's UI. Nothing is auto-approved.
- PCM can hold speech. AA never writes or logs it. Infotainment's lighting keeps it in memory only. `.pcm` dumps stay
  out of evidence.
- Grant numbers, want ids and reasons are not identifiers.

## 7. Migration in small PRs [P]

**Managed mode cannot be switched on in production** until rows 2-9 have landed. Before that, the helper accepts
`managed` only together with a test flag, and projection checks use the test grantor from row 3 onward. Row 2 runs offline without grants. Each row that adds
receiver methods takes the next receiver minor when it lands. Rows marked "helper" also take the next helper minor
(after `1.6.0`, which #244 took). #85's settings (`docs/gpu-video.md` §14) took receiver minor `1.4.0` first (#334).

| # | PR | Minor | Live A26 check |
|---|---|---|---|
| 1 | This design | — | — |
| 2 | Mode file, unit-level managed boundary, serialized mode switch, startup checks in all binaries, mixed-version refusal | receiver, helper | Standalone smoke. Install, restart and rollback. Switch both ways with delayed and ambiguous cleanup, and power loss while `switching`. An old client pairs and projects in standalone. |
| 3 | Grant core (G1-G8, states, proof hooks) and a test-only grantor tool | receiver | — (host tests: tables, stale, foreign and duplicate calls, deadline shortening, barrier) |
| 4 | `StartSession`, `ListAttachedPhones`, `PhonesChanged`; no arbitration or auto-start in managed | receiver | A known USB phone plugged in during a wireless wait does not start |
| 5 | Screen gate on both transports; start without a video consumer; two consumers | receiver | Hide and show, and kill the UI 10 times: same AAP session, no transport or audio reset, no decode or input while hidden, fresh frames on return. A disconnected but live UI, and a crash with GPU work pending: the new attachment waits for the confirmation |
| 6 | `wifi` grant, `release_ap`, proof, `GetBaselineV1` | receiver, helper | Revoke at 1, 5 and 30 min: time to proof; uplink return; re-grant bootstrap |
| 7 | Bluetooth managed: no agent or quiet, named observation, adoption, `LookupPhone` | receiver, helper | An infotainment-paired A26 adopted; a second bonded device present; `bluetooth` revoke during a session (profile stays registered and refuses the phone, #535) |
| 8 | Loopback bench to choose the transport, then the [audio document](audio-handoff.md) (draft), then the audio implementation, then the external line capture before the contract is frozen | receiver, audio ABI | The bench criteria of §4.3 |
| 9 | `ReleaseAll`, `ResumeGrants`, sleep | receiver | Suspend and resume with a live session; consecutive sleep and abort cycles; a delayed old `ResumeGrants`; a receiver restart under the barrier |
| 10 | Allow managed in production | — | Full managed run with infotainment |

**Test-only managed start.** Until row 10 the live checks use separate programs, `aa-qa-receiver`, `aa-qa-worker`,
`aa-qa-helper` and `aa-qa-display`, built from the shipped sources with `-DAA_MANAGED_QA=ON` (`cmake/ManagedQA.cmake`).
They have no install rule, a package build refuses the option, and the shipped programs keep refusing managed mode.
They run only while their launcher holds the exclusive lock on `/etc/android-auto-receiver`. Every installed program
holds that lock shared, so the two never run together, and `mode.conf` is not changed. The bench uses the shared `StartSession` listener path (§4.4).
It uses the shared screen and audio startup proofs. In a USB run it reports both radio baselines
clean because there is no radio backend. There a `wifi` or `bluetooth` grant touches nothing and its release
needs no proof. A radio run gets those proofs from the helper.

`tools/managed-qa/managed_qa.py` drives rows 2, 4-7 and 9 of the table, #455 and #496 with these programs and judges
them; [the runbook](qualification/managed-live-qa.md) says how.

**Reference tools.** Standalone, the default, keeps every tool and runbook as it is. In managed mode the reference
display runs only together with the test grantor, as `aa-qa-display`, which attaches only its screen and makes no
consumer-only call. So it cannot ask for a keyframe when a picture breaks mid-session, as only the consumer may call
`RequestIdrRecovery`. The receiver still asks at every screen open, and the grantor has an `idr` command. `aa-wired-enrol` is for standalone `aa-wired-receiver --wired-enrolment`
only: in managed mode the receiver opens the wired request itself (#455), and `RequestAddPhone` is refused. The qualification checks get
managed-mode inputs in row 8.

## 8. Settled owner questions

Q2 of the first draft is settled: no-loss is the rule, and a change goes through #247.

**Q1, settled 2026-12-22: if `infotainmentd` crashes during a session, the session ends at once and everything is
released.** This follows rules G2-G4 directly, and a restarted daemon registers fresh (§2.5). There is no grace period:
under G3 it would add a second kind of authority, and how long the daemon takes to recover is not known. A screen-app
crash is different and keeps the session.

**Q3, settled 2026-12-22 for v1: there is no Wi-Fi internet while Android Auto uses Wi-Fi.** Running both is
unsupported by this deployment and unproven on this module. On the A26 retest the AP came up 13 s after the uplink
dropped, and the uplink once took about 3.5 min to come back (#73).
[#338](https://github.com/zucch1/android-auto-jetson/issues/338) tracks that slow return. A second Wi-Fi adapter for
the internet connection stays possible later; the helper would need a check limited to the AP's radio.

**Q4, settled 2026-12-22: the microphone stays off in v1.** Talking to the phone's assistant through the car needs
capture ownership, focus and privacy rules, and its own qualification, so it comes after v1. The phone's spoken replies
and guidance still play. HFP call audio stays with infotainment either way.
