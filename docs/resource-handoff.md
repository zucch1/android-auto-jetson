# Resource handoff: infotainment lends the Jetson's hardware to Android Auto (#269, #235)

This is a design. Nothing in it is implemented yet. It changes no limit and no existing contract text. Each later PR
that implements a part edits `docs/INTEGRATION-CONTRACT.md` and the D-Bus XML in the same PR.

Tags:
- **[V]** read in this repository's code or docs at the time of writing (file references given);
- **[M]** measured, with the source named;
- **[A]** assumed, not yet checked; each one has a check in §7 or a question in §8;
- **[P]** proposed by this design.

The owner's decisions in #269 are fixed and not argued here. In short: infotainment owns the Jetson and decides;
Android Auto (AA) has no policy of its own, obeys and reports; infotainment may take any resource back at any time;
the session and the sound survive a crash of the screen app; infotainment pairs phones; a separate standalone mode
stays, and the two modes never mix. From #235: infotainment owns audio end to end, and it receives the full PCM of
every AA stream, kept separate, with play-at times it can trust (lighting follows the speakers).

## 1. Current state

What AA does today with each resource, and what happens when the registered consumer goes away.

| Resource | Who holds it today | On consumer loss today |
|---|---|---|
| Wi-Fi / AP | The root helper runs the NetworkManager AP profile. The receiver asks for it when it starts a wireless admission and the AP is not already active (`tools/wireless-receiver/Runtime.hpp:250`, `admit()`); the helper raises it from a one-use grant (`src/helper/nm/Backend.cpp:178`). No production code calls `release_ap`: `Operation::teardown_access_point` is used only in tests [V]. The AP stays up across `StopProjection` [V]. Every activation gets a fresh random SSID and PSK (`docs/wireless-handoff.md`, "TCP endpoint binding") [V]. The AP needs the interface to have no active connection and to be the only `iw` interface (`docs/networkmanager-ap.md`, "Lifecycle and isolation") [V], so the AP and a Wi-Fi uplink cannot run together today. | Consumer teardown calls `BusClient::teardown`, which sends `Invalidate(generation, 0)` (`src/helper/BusClient.cpp:127`). For a matching lease the helper runs `backend_.cleanup()`, which takes the AP down (`src/helper/SystemHelper.cpp:122-147`, `src/helper/nm/Backend.cpp:202`) [V]. Receiver death: the helper's one-second sweep runs `bus_lost()` and the same cleanup (`src/helper/SystemHelper.cpp:150-171`) [V]. |
| Bluetooth | The adapter is shared (#136). Infotainment owns HFP (#160). The helper registers the AA RFCOMM profile. It also registers itself as BlueZ's **default agent** and forces the adapter non-discoverable and non-pairable outside its own windows (`src/helper/bluez_adapter/Platform.cpp:176-192`, `quiet()` at `:108`) [V]. AA opens its own 60 s pairing windows (`src/helper/bluez_adapter/Peers.cpp:134`) [V]. Observing a phone needs exactly one eligible device in BlueZ's list, which is #244 (`src/helper/bluez_adapter/Peers.cpp:100`) [V]. AA never deletes or cancels a pairing (#136) [V]. | Pending pairing requests close (`src/ipc/ControlService.cpp:25`) [V]. The profile and the agent stay registered [V]. |
| Audio output | The receiver decodes the four AAP roles, ducks and mixes them into **one** 48 kHz stereo stream, and plays it through one GStreamer `pulsesink` into the default PipeWire output (`include/aa/audio/AudioRouter.hpp:36`, `include/aa/audio/AudioMix.hpp`, `src/audio/gstreamer_adapter/GstAudioSink.cpp`) [V]. Playout is lossless with a write-lateness hold, retimes, at most 1 % rate correction and a 2 s emergency bound (#229, #243; `PlayoutPolicy`, `include/aa/audio/AudioRouter.hpp:367`) [V]. Phone audio focus is answered locally: `release` gets loss, anything else gets gain (`src/app/WiredSession.cpp:555`) [V]. | Projection stops, so audio stops. |
| Video, GPU, screen | The receiver forwards encoded access units over `video.sock`. Decoding (and later the GPU path) runs **in the consumer's process** (`docs/gpu-video.md` §2) [V]. The receiver forwards video only while the phone has projected focus (`src/channels/AvSink.cpp:234`) [V]. It already sends unsolicited native-then-projected focus to force a keyframe (`src/channels/AvSink.cpp:90-112`, `docs/video-pipeline.md`, "Video IDR recovery") [V]. The supervisor keeps the projection request when the video socket closes and accepts a replacement connection (contract §2) [V]. | Projection stops: the supervisor drops the request when the consumer changes or goes (`tools/wireless-receiver/Supervisor.hpp:203-220`) [V]. |
| Input | One same-UID sender on `input.sock` at a time (`tools/wireless-receiver/Runtime.hpp:226`) [V]. Touch reaches the phone only with projected focus (`src/channels/AvSink.cpp:79`) [V]. | Ends with the projection. |
| Microphone | The endpoint is advertised. Capture is a disabled seam (`include/aa/audio/Microphone.hpp`) [V]. | — |
| Power, sleep | No sleep handling and no inhibitor anywhere in AA [V]. | — |

The registration is the root of everything: `RegisterConsumer` binds one bus name, and the once-a-second owner check
tears everything down when that name goes (`src/ipc/ControlService.cpp:107-110`) [V]. An already active wireless
session alone keeps a 10 s grace (`src/app/HandoffEligibility.cpp:254`) [V], but the supervisor still drops the request.
So today a crash of the app that registered ends the session and the sound.

## 2. The grant model [P]

### 2.1 Words

- **Resource:** `wifi`, `bluetooth`, `audio`, `screen`, later `microphone`. GPU limits travel with `screen` (§3.4).
- **Grant:** infotainment's permission for AA to use one resource, with terms. It has a `grant_id`.
- **Hold:** AA actually using the hardware under a grant (AP up, profile registered, streams open, video flowing).

### 2.2 States

One state machine per resource, owned by the receiver's session thread.

| State | Meaning | AA holds hardware? |
|---|---|---|
| `idle` | No grant. AA does not need it. | no |
| `wanted` | No grant. AA needs it to do what infotainment asked (for example wireless projection needs `wifi`). A report only. | no |
| `refused` | Infotainment said no, with a reason. AA reports a typed wait and keeps doing what it can without it. | no |
| `granted` | Grant valid. AA does not hold it right now (for example no projection request). | no |
| `active` | Grant valid and AA holds the hardware. | yes |
| `revoking` | Infotainment took it back. AA is ending its use before the deadline. | ending |
| `released` | AA confirmed it holds nothing. Shown once with a reason, then `idle`. | no |

Transitions:

```text
idle ──need──► wanted ──Refuse──► refused ──need again / Grant──► …
idle | wanted | refused ──Grant──► granted ──AA starts using──► active
active ──AA stops using (session over)──► granted
granted | active ──Revoke(deadline)──► revoking ──AA confirms──► released ──► idle
granted | active ──AA cannot keep it (hardware lost, error)──► released(reason) ──► idle
any ──registration ends / ReleaseAll──► revoking ──► released ──► idle
```

- AA moves to `active` only from `granted`. In managed mode no code path reaches the hardware without that check (§5).
- `released` is reported only after AA has proof: for Wi-Fi, the helper reports the AP inactive after cleanup
  (`release_ap`, then `ap_status`; `docs/networkmanager-ap.md`, "Lifecycle and isolation") [V for the helper
  behaviour].
- A grant never upgrades itself. New terms mean a new `Grant`, which replaces the old one (new `grant_id`).

### 2.3 Deadlines

- `Revoke` carries `deadline_ms`, chosen by infotainment, `0..30000`. `0` means "as fast as you can".
- AA ends its use, and reports `released` as soon as it has proof. If the deadline passes first, it reports
  `ResourceChanged(…, "revoking", "deadline_missed:<cause>")` once and keeps trying. It never reports a release it has
  not proven.
- Infotainment's last resort is to stop `aa-receiver.service`. The helper then drops the AP within its one-second
  sweep (§1) [V]. So infotainment can always enforce a Wi-Fi revoke without new root powers.
- Minimum practical deadlines are not measured yet [A]. §7 PR 5 measures revoke-to-`released` for Wi-Fi on the A26.

### 2.4 Reasons

Closed sets, identifier-free, safe to log.

- **Refusal** (infotainment → AA, `Refuse`): `busy` (another app uses it), `user_declined`, `not_now` (for example the
  start-on-click setting), `sleeping`, `policy`.
- **Revocation** (infotainment → AA, `Revoke`): `user`, `other_app`, `sleep`, `shutdown`, `policy`. AA only logs it.
- **Release** (AA → infotainment, `ResourceChanged`): `revoked`, `session_ended`, `hardware_busy` (for example the
  Wi-Fi interface still has a connection), `hardware_lost` (NetworkManager or BlueZ owner change, adapter gone),
  `helper_unavailable`, `config_missing`, `error:<ErrorCode>`, `registration_ended`.

### 2.5 Generations, staleness, idempotence, ordering

- `grant_id` is a `u64` that AA issues, strictly increasing within one receiver process, never reused. It is not
  secret and not an identifier of a person or a device.
- Every grant belongs to the registration (`consumer_id`) that made it. A call naming a `grant_id` of another
  registration fails with `Error.PeerUnauthorized`. One AA does not know fails with `Error.MalformedRequest`.
- **Stale grants:** `Revoke` of a `grant_id` that is already released succeeds and changes nothing. A grant of the
  same resource with identical terms while `granted` or `active` returns the same `grant_id`. Different terms replace
  it: AA revokes the old one internally (reason `replaced`) and grants the new.
- **Ordering:** method calls are handled in order on the session thread. Every `ResourceChanged` carries the
  `grant_id`, so infotainment ignores signals for a grant it already replaced. `GetResources` is the truth after any
  doubt, after a restart, or after a missed signal.
- **AA restart:** grants live in process memory only. A new receiver starts with every resource `idle`. Infotainment
  sees the bus name vanish and treats every grant as released. For Wi-Fi the helper has already dropped the AP [V].
- **Infotainment restart:** the registration ends, and so do its grants (`registration_ended`). §4 explains why the
  registration holder is the persistent daemon, and §8 Q1 asks whether a short grace should keep the phone session
  through a daemon crash.

### 2.6 Authorization

- Only the active registered consumer, at the provisioned session UID, owning its bus name, may call the grant
  methods. This is the existing `admit()` rule (`src/ipc/ControlService.cpp:127`) [V], unchanged.
- The helper still trusts only the receiver executable. It never learns about grants. A grant is an instruction to
  the receiver, not a new privilege. A compromised receiver could raise the AP without a grant, exactly as it can
  today. The backstop in §2.3 does not depend on the receiver behaving.

### 2.7 What is persisted

- Nothing about grants. They end with either process.
- The mode (§5) is provisioned by the operator in a root-owned file.
- The trust store and the helper's bond files are unchanged in format (§3.2 adds one way to admit a bond).
- The user's settings (start on click or connect automatically, "Open Android Auto?" on USB) belong to infotainment.

### 2.8 D-Bus sketch

Backwards-compatible minor versions of `org.custom.AndroidAutoReceiver1`, all consumer-only, all feature-detected
through `GetCapabilities`. Names may change in the implementing PR; the states and rules above may not.

| Member | In → Out | Notes |
|---|---|---|
| `GetResources` | → `a{ss}` | Per resource: `<r>.state`, `<r>.grant_id`, `<r>.reason`, `<r>.since_ms`. |
| `GrantResource` | `s resource`, `a{ss} terms` → `t grant_id` | Terms per resource in §3. Unknown keys fail `InvalidArgs`. |
| `RefuseResource` | `s resource`, `s reason` | Answers a `wanted`. |
| `RevokeResource` | `t grant_id`, `u deadline_ms`, `s reason` | Idempotent. |
| `ReleaseAll` | `u deadline_ms`, `s reason` | Sleep and shutdown (§3.7). |
| `ResourceChanged` (signal) | `s resource`, `t grant_id`, `s state`, `s reason` | No identifiers. |
| `AudioFocusRequested` (signal) | `t focus_id`, `s stream`, `s request` | §3.3. |
| `RespondAudioFocus` | `t focus_id`, `s state` | §3.3. |
| `SetAudioFocus` | `s state` | Infotainment-initiated focus change to the phone. |
| `AdoptBondedPhone` | `s address`, `s adapter` → `t request_id` | §3.2. Outcome through the existing `PairingCompleted`. |
| `LookupPhone` | `s address`, `s adapter` → `t phone_id` | §3.2. `0` when not approved. |
| `SetPreferredPhone` | `t phone_id` | §3.2, #244. `0` clears it. |

New capability keys: `resources.mode` (`managed` or `standalone`), `resources.control` (`true` when the methods above
exist), `resources.<r>` (`true` per supported resource), `audio.streams` (the audio socket's protocol version),
`audio.focus.delegate`, `phones.adopt`, `phones.preferred`. A standalone receiver reports `resources.mode=standalone`
and refuses every grant method with `Error.IllegalTransition`.

## 3. Each resource [P]

### 3.1 Wi-Fi

- **Hotspot only while granted.** AA asks the helper for the AP only in `granted`, and only while infotainment has
  requested projection with wireless enabled. It then reports `active`. When the projection request ends, AA releases
  the AP (first production use of `release_ap`), waits for `ap_status` inactive, and goes back to `granted`.
- **Terms:** none in v1. Channel, country and port stay in the provisioned `ap.conf` (an operator setting, not a
  runtime one).
- **Who runs the NetworkManager connection:** the helper, as today. It owns the firewall table, the PSK buffers, the
  credential fence to the RFCOMM bootstrap, and the quarantine rules (`docs/networkmanager-ap.md`). Infotainment never
  sees the SSID or PSK. Moving the profile into infotainment would move all of that, and the PSK, into a non-root
  process for no gain.
- **Before a grant:** infotainment frees the interface (disconnects its own station profile). If the interface still
  has an active connection, the helper refuses today [V], and AA reports `released(hardware_busy)`.
- **Revoke mid-session:** AA sends `ByeByeRequest` to the phone if the link still works (new: today AA only answers
  the phone's own `ByeByeRequest`, `src/app/WiredSession.cpp:585`, and a stop closes the transport) [V], stops
  admissions, stops the session, sends `release_ap`, and reports `released` when the helper reports inactive. Deactivating the AP drops the
  phone's station [V: release deactivates the profile]. Until a new grant, AA authorizes no bootstrap and requests no
  AP, so a phone that dials RFCOMM again is denied [P].
- **Credentials on revoke:** nothing to rotate. The next activation gets a fresh SSID and PSK, so the old ones admit
  nothing [V]. `RevokeAP1` rotation stays tied to `ForgetPhone`, unchanged.
- **Uplink restore:** infotainment's job, after it sees `released`. AA never touches infotainment's profiles. On a
  receiver crash infotainment checks the device state in NetworkManager itself before reconnecting.
- **Wired** needs no Wi-Fi grant.

### 3.2 Bluetooth

What changes in managed mode, and what the helper still does.

| Today (standalone keeps it) | Managed |
|---|---|
| Helper is BlueZ's default agent and keeps the adapter quiet outside its windows | Helper registers **no** agent and never sets `Pairable` or `Discoverable`. Infotainment's agent and pairing UI own the adapter. |
| AA opens a 60 s pairing window and shows a numeric comparison through `GetPairingComparison` | Not available: `RequestAddPhone` for wireless returns `Error.IllegalTransition`. Wired enrolment (no Bluetooth) is unchanged. |
| A phone becomes AA-trusted through AA's own comparison | Infotainment pairs, asks the user "use this phone for Android Auto?", then calls `AdoptBondedPhone(address, adapter)`. |
| `PollPeerV1` needs exactly one eligible device (#244) | Infotainment names the phone: `SetPreferredPhone(phone_id)`. The helper observes that exact bonded identity and ignores every other device. |

- **What the helper keeps:** the AA RFCOMM profile (UUID `4de17a00-…`), the bootstrap and credential handoff, bond
  checks (`Paired` and `Bonded` on the exact device), `managed-bonds` and `revoked-bonds`, and the BlueZ restraint
  (never `Connect`, `Disconnect`, `CancelPairing` or `RemoveDevice`). HFP stays infotainment's (#160).
- **Adoption, two-phase like today's commit** (`docs/enrolment-ordering.md`): the receiver asks the helper to verify
  the exact identity is paired and bonded now (new helper member, sketch `AdoptBondPrepareV1(tt generation, source,
  ss address adapter)`); the receiver writes the trust store durably; the helper commits it to `managed-bonds` through
  the existing `PairingBondCommittedV1`. The outcome arrives as `PairingCompleted` with the existing outcome strings.
  Nothing is auto-approved: the human approval happened in infotainment's UI, and AA records that infotainment asked.
- **How trust and bonds move:** phones AA enrolled before stay approved and keep reconnecting. Infotainment finds
  them with `LookupPhone(address, adapter)`, which returns the `phone_id` without AA ever giving out an address.
  `ListPhones` stays redacted.
- **Forgotten and re-paired phones:** an identity in `revoked-bonds` is refused, as today (#136). In managed mode an
  explicit `AdoptBondedPhone` of a currently bonded identity moves it back to `managed-bonds`. That is the
  owner-mediated path #136 left open.
- **Removing a bond:** infotainment's. Order: `ForgetPhone(phone_id)` first (AA revokes trust), then infotainment's
  `RemoveDevice`. If infotainment removes a bond without telling AA, reconciliation reports it as unadmitted
  (`bond_reconcile_unadmitted_enrol_again`, existing) [V].
- **Grant:** `bluetooth` lets AA register its profile and run bootstraps for the preferred phone. Revoke: AA
  unregisters the profile (existing action 8), ends any bootstrap, and reports `released`. A live wireless session
  does not need RFCOMM after the handoff [V: completion survives RFCOMM close, `docs/wireless-handoff.md`], so
  revoking `bluetooth` alone leaves it running; revoking `wifi` ends it.
- **#244** is solved in managed mode by the named phone. Standalone keeps its rule unless #244 changes it there too.

### 3.3 Audio

**What reaches infotainment:** each AAP stream separately (`media` 48 kHz stereo, `guidance` and `system` 16 kHz mono,
`speech` if ever advertised), decoded to 16-bit PCM at its own rate. AA does not mix, duck, resample or rate-correct
in managed mode.

**Transport: three options compared.**

| | A: native PipeWire streams, one per role, from AA | B: timestamped PCM over a new AF_UNIX socket | C: today's `pulsesink` |
|---|---|---|---|
| Per-stream identity at infotainment's mixer | yes, if infotainment links each node to its own input | yes, by stream id | no: one mixed stream; per-role `pulsesink`s would fix only this |
| Play-at time infotainment can trust | infotainment plays the frames it captured, so yes for lighting; but AA's content time per buffer must survive PipeWire (`SPA_META_Header` PTS through links) [A, unproven] | yes: every record carries content time; infotainment plays and reports the play time | no |
| Clock | PipeWire graph driver | infotainment's output device; AA follows its reports | sink clock, guessed by AA (#236 failed to measure it) |
| Loss accounting | xruns are counted in PipeWire, not tied to AA's sequence | sequence numbers per stream; every gap is a record | partly blind (#232: up to ~50 ms lost in the sink) |
| Backpressure to the phone | indirect (stream queue) | direct: AA acks the phone as records are accepted, within its bounded queue | today's credit rules |
| Survives a screen-app crash | yes | yes (consumer is the daemon, §4) | yes |
| Risk on this image | `pipewiresink` degraded after 1.5-2.3 h on PipeWire 1.0.5 (#80) [M, #80]; a native `pw_stream` from AA is untested [A] | new ABI to build and test | known (qualified today) |
| Fits this repo's style | new dependency on libpipewire in the receiver | same as `video.sock` and `input.sock` (same-UID `SO_PEERCRED`, 0700 runtime dir) | — |

**Recommendation: B.** Reasons: it is the only option where loss and timing are explicit at the boundary, it keeps the
receiver free of a second audio stack, and it puts the clock where the speakers are, which is what #236 showed AA
cannot see from outside. Shared memory is not needed for the data rate: all streams together are under 256 KB/s, so
PCM can travel inline in `SOCK_SEQPACKET` records (10 ms of media is 1,920 bytes). A memfd ring stays an option if
the measurement shows syscall cost. C stays for standalone mode only.

**Socket sketch** (`android-auto-receiver/audio.sock`, protocol version 1, big-endian like the video socket):

- Handshake `AAA1`: each side's limits (max record bytes, max queued milliseconds per stream). Effective limits are
  the smaller of the two, as for `AAL1`.
- AA → consumer: `StreamOpen` (stream id, role, rate, channels, format); `Pcm` (stream id, `seq`, frame count,
  `content_time_ns` on the receiver's monotonic clock, the same clock as `video.sock`'s `timestamp_ns` [V: contract §3,
  `tools/wired-receiver/VideoContentClock.hpp`], phone timestamp, flags); `Gap` (stream id, `seq`, frames missing,
  cause: `phone_gap`, `receiver_overflow`, `decode_error`); `StreamClose` (stream id, cause).
- Consumer → AA: `Played` (stream id, `seq`, `play_time_ns` of that record's first frame on `CLOCK_MONOTONIC`, frames
  the consumer itself dropped since its last report). At least every 100 ms while a stream plays [P].
- One audio consumer connection at a time, from the registered consumer's process (same UID). A new connection
  replaces the old one, as on `video.sock`.

**Clock and play position.** Infotainment's output device drives playout. It chooses each record's play-at time,
plays it, and reports it in `Played`. It corrects drift between the phone and its device itself (it owns the
mixer and the resampler). This replaces AA's write-lateness hold, retime and sink-stall detection of #229 and #243
in managed mode, and answers #236 there: the play position comes from infotainment.

**Lip-sync.** AA keeps today's video hold in the receiver, but feeds it from the `Played` offset of the media stream
(`play_time_ns - content_time_ns`) instead of its own sink observation. The video consumer changes nothing. The 700 ms
hold cap and its limits stay as they are.

**Lighting.** Infotainment has every frame of every stream with its own play time, so lights can follow the speakers
by construction. Metadata (play state, track changes) needs the media playback status service, which AA does not
advertise today [V: no channel implementation]. It is a later, optional PR.

**Loss.** AA never drops silently. Every frame AA did not deliver is a `Gap` record with a cause and a count, and
appears in AA's telemetry. Phone-side loss (the A26 drops in its own capture buffer when credits are withheld, PR #243)
shows as a forward step of the phone timestamps and is reported as `phone_gap` [A: detection from timestamps is
untested]. Infotainment's own drops come back in `Played` and are logged by AA with the stream, so one log holds the
whole account.

**Backpressure and phone credits.** AA acknowledges phone chunks when they enter its bounded per-stream queue, as
the lossless worker does today (about 4.4 s on wired and 5.2 s per role on wireless; PR #243) [V]. If infotainment
stops reading, the queue fills, AA withholds credits, and the phone holds audio. If the queue stays full past the
negotiated maximum, AA sends `Gap(receiver_overflow)` for what it cannot keep and emits `audio_consumer_stalled`. This
rule is written in the contract, so it is not AA's policy.

**Focus and ducking.**
- Phone `AudioFocusRequest` → `AudioFocusRequested(focus_id, stream, request)` → infotainment answers
  `RespondAudioFocus(focus_id, state)` → AA sends `AudioFocusNotification`.
- If no answer arrives within the `focus.timeout_ms` the audio grant set, AA sends the grant's `focus.default`
  answer. Both are infotainment's terms, not AA's choice. The phone's own timeout is unknown [A].
- `SetAudioFocus(state)` lets infotainment take focus from the phone (a call, another source, sleep); AA sends an
  unsolicited notification.
- Ducking and mixing are infotainment's. AA's `AudioMix` ducking runs only in standalone mode.
- Revoking `audio`: AA sends focus loss to the phone, closes the streams with `StreamClose(revoked)`, and counts
  whatever was queued as discarded.

**What of #229 and #243 moves or goes, in managed mode only:**

| Item | Managed mode |
|---|---|
| AAP decode (AAC-LC, PCM), per-role queue, credit window, lossless queue bounds | stays in AA |
| Video hold and its 700 ms cap | stays in AA, fed by `Played` |
| `pulsesink` route, sink-stall bypass (#60), write-lateness hold, retime, rate correction, 2 s emergency bound at the sink, `AudioMix` | not used; standalone keeps all of it |
| #232 (in-sink loss), #236 (read position), #247 (catch-up policy) | standalone only; their managed equivalents are infotainment's |

**The measurement that decides.** Before the audio PR, a bench spike on the Jetson (PipeWire 1.0.5, the image in use):
a reference consumer in the test grantor (§7) reads B and plays into PipeWire with a native `pw_stream`; a second
build plays A. Both run 2.5 h (past the 1.5-2.3 h window of #80) with injected consumer stalls of 300, 600 and
1000 ms, measuring: play-at error against a hardware loopback capture of the line output, A/V skew against the
50 ms gate, every lost frame accounted for, and CPU. B is chosen unless A matches it on all four and carries AA's
content time end to end. Without a loopback cable the play-at check cannot be done, and B's timing stays [A].

**Microphone.** Out of v1. If AA voice is wanted, `microphone` becomes a resource and the same socket carries a
reverse stream from infotainment. See §8 Q4.

### 3.4 Video, GPU and screen

- **`screen` grant means AA is on screen.** Granted: AA gives the phone projected video focus. Revoked (the user went
  to another screen): AA sends unsolicited `VideoFocusNotification(native)`, stops forwarding video, and reports
  `released`. The session, the audio and the other grants stay.
- **Pause:** native focus is the protocol's way to say the head unit shows its own screen. Whether the A26 then stops
  encoding is not measured [A]. If it keeps sending, AA drops the units without forwarding (it already does in native
  focus, `src/channels/AvSink.cpp:234`) [V] and still acknowledges them. Either way nothing is decoded.
- **Resume:** a new `screen` grant sends projected focus. The native-then-projected sequence is what AA already uses to
  force a keyframe [V], so a fresh IDR is expected; the existing IDR recovery covers a phone that sends none.
- **Video consumer gone** (the screen app crashed) while `screen` is granted: AA treats it as paused (native focus) and
  keeps the grant. When a new `video.sock` connection arrives, AA restores projected focus and requests an IDR. The
  picture returns with the app.
- **Limits set by infotainment:** the `screen` grant's terms carry `video.max_profile` (for example `1920x1080@60`) and
  `video.path` (the values of `docs/gpu-video.md` §14). AA offers the phone only profiles within them. They apply at
  the next session, as §14 says for any profile change. GPU and NVDEC use happens in infotainment's own process
  (§1), so infotainment controls the GPU directly; AA's part is to offer only what fits. AA offers levels and
  recommendations through §14's `ListVideoOptions`.

### 3.5 Input

Input follows the screen. Touch and keys reach the phone only while `screen` is `active` (projected focus) [V for
touch: `src/channels/AvSink.cpp:79`]. The sender stays the screen app on `input.sock`. Steering-wheel keys reach it
through infotainment's own bus. No separate grant.

### 3.6 Microphone

Disabled, as today. See §3.3 and §8 Q4.

### 3.7 Power and sleep

- Before sleep infotainment calls `ReleaseAll(deadline_ms, "sleep")`. AA ends the session with `ByeByeRequest`,
  releases the AP (proof from the helper), unregisters the Bluetooth profile, closes the audio streams and reports
  each resource `released`.
- AA takes no sleep inhibitor in either mode. Infotainment decides when to sleep.
- After wake, AA does nothing until infotainment grants again. A wired phone's USB session will usually have ended
  during sleep [A]; AA reports what it finds.

## 4. Session survival: two consumers [P]

The infotainment repository already has two processes: `infotainmentd` (daemon, persistent) and `infotainment-ui`
(Qt screen app). The design uses that split.

| Role | Process | Holds |
|---|---|---|
| **Control consumer** | `infotainmentd` | The registration (`RegisterConsumer`), every grant, `StartProjection`, pairing and phone list, the audio socket |
| **Video consumer** | `infotainment-ui` | `video.sock` and `input.sock` only. It does not register on D-Bus. |

- **What the registration means then:** "the infotainment service that owns the hardware is present". Losing it ends
  every grant (`registration_ended`), as losing the consumer does today.
- **What the video connection means:** "the picture can be shown". Losing it pauses video (§3.4) and nothing else.
- **Who may connect `video.sock`:** any process of the session UID, as today. Same-UID is already the boundary (any
  such process can also read the control consumer's memory).
- **Migration from today's single consumer:** a consumer that registers and also connects `video.sock` (the reference
  display, an older infotainment build) keeps working: in standalone mode nothing changes; in managed mode it is the
  control consumer and must grant resources itself. Today's rule that a display connects after the `StartProjection`
  reply still holds for the first connection of a request. Replacement connections under the same request are
  already accepted [V].

## 5. Managed and standalone modes [P]

- **One mode per installation**, provisioned by the operator in a root-owned file next to `ap.conf` (same file rules),
  read by the helper at startup. The receiver gets `--resource-mode managed|standalone` in its unit, and the helper
  rejects a receiver whose mode differs, the same way it rejects a different `--ap-channel`. A mismatch fails closed
  at startup; nothing falls back.
- **Default:** `standalone`, so existing installs, tests and the reference tools behave exactly as today.
- **Managed guarantees:** the receiver never constructs a `pulsesink`; every call that raises the AP or registers the
  AA profile goes through one in-process gate that requires an `active` grant; the helper registers no agent and
  never changes `Pairable` or `Discoverable`; AA's wireless pairing window is refused.
- **Standalone guarantees:** the grant methods are refused (`Error.IllegalTransition`) and `resources.mode` says
  `standalone`. Infotainment, seeing that, grants nothing, shows "Android Auto is in standalone mode", and must not
  run its own Bluetooth agent or Wi-Fi uplink against it.
- **Switching** means stopping both services, changing the file, and starting them again. There is no runtime switch.

## 6. Failures, security, privacy

### 6.1 Failure table

| Failure | What AA does | What infotainment sees |
|---|---|---|
| Screen app crashes | Video paused, grants kept, sound continues | Picture back when the app reconnects |
| `infotainmentd` crashes | Registration lost: every grant released, session ended (§8 Q1 may add a short grace) | On restart: everything `idle` |
| Receiver crashes | Helper drops the AP within its 1 s sweep [V]; audio socket EOF | Bus name gone: all grants released |
| Helper crashes or restarts | `wifi` and `bluetooth` released (`helper_unavailable`); wireless session ends | `ResourceChanged` |
| NetworkManager or BlueZ owner change | Helper quarantines or invalidates (existing rules) [V]; AA reports `released(hardware_lost)` | Re-grant when ready |
| Revoke deadline passes | `deadline_missed:<cause>` once, keeps trying, never claims release | May stop the receiver unit (§2.3) |
| Grant while interface busy | `released(hardware_busy)` | Free the interface, grant again |
| Audio consumer stops reading | Credits withheld, then `Gap(receiver_overflow)` and `audio_consumer_stalled` | Counted loss |
| Consumer sends bad `Played` (time going backwards, unknown `seq`) | Record ignored and counted; video hold keeps the last good offset | Diagnostic event |
| Phone ignores native focus | Units dropped unforwarded and acknowledged | Nothing decoded |
| Duplicate or stale `Revoke` | Success, no change | — |
| Mode mismatch | Receiver refused at startup | AA absent |

### 6.2 Security notes

- No new privileged surface for infotainment. The helper still authenticates only the receiver binary. Grants are
  enforced inside the receiver; the hard stop is stopping the receiver unit.
- Raw Bluetooth addresses cross the session bus only as arguments of consumer-only methods (`AdoptBondedPhone`,
  `LookupPhone`), never in signals, replies or logs, like `GetPairingComparison` today.
- `audio.sock` follows the video socket: runtime directory 0700, socket 0600, same-UID `SO_PEERCRED` on both sides,
  bounded records, a handshake deadline.
- `AdoptBondedPhone` admits only a bond that is paired and bonded at that moment, and only on request of the
  registered consumer. It does not weaken "nothing is auto-approved": the human approval moves to infotainment's UI.

### 6.3 Privacy notes

- PCM can hold speech (assistant replies, guidance, later calls). AA never writes it to disk or logs. Infotainment's
  lighting analysis keeps it in memory only. `.pcm` dumps stay forbidden in evidence (`tools/qualification/check_privacy.py`).
- Track metadata, if added, is personal data: consumer-only, never logged by AA.
- `grant_id`, `focus_id` and reasons are not identifiers and may be logged.

## 7. Migration in small PRs [P]

Each PR is useful alone, carries its contract edits and tests, and keeps standalone unchanged. Version numbers are
taken in landing order: the receiver is at `1.3.0` and the helper at `1.5.0` today; #85's settings (§14 of
`docs/gpu-video.md`) may take a receiver minor first.

| # | PR | Tests | Live A26 check |
|---|---|---|---|
| 1 | This design | `tools/contract/check_integration.py` | — |
| 2 | Mode: provisioned file, receiver flag, helper check, `resources.mode` key. Receiver minor. | Mismatch refused; standalone byte-identical behaviour | Standalone smoke |
| 3 | Grant core and `screen`: state machine, `GetResources`, `Grant`/`Refuse`/`Revoke`, signal, native focus on hide, IDR on show. A test-only grantor tool (`tools/` test target, grants all, logs signals). | State-machine table tests, stale and duplicate calls, wrong registration, deadline report | Hide 60 s, show: phone video rate while hidden (does it stop?), time to first frame, IDR count |
| 4 | Two consumers: video socket loss pauses instead of ending; the grantor tool registers, the reference display only connects sockets | Kill the video consumer mid-session; audio unaffected; picture returns | Kill the display process 10 times during a 10 min session |
| 5 | `wifi` grant: AP only while granted, `release_ap`, proof before `released`, revoke mid-session | Helper double: revoke ordering, busy interface, helper loss | Revoke at 1, 5 and 30 min; revoke-to-`released` time; phone reconnect after re-grant |
| 6a | Audio spike (no product code): the §3.3 measurement | — | 2.5 h per option, loopback capture |
| 6b | `audio.sock` v1 producer, `Played` feedback, video hold from `Played`; the grantor tool gains the reference audio consumer (PipeWire playback with reports). Receiver minor plus socket ABI v1. | Codec round trip, gaps, overflow, bad reports, credit behaviour | 60 min soak under the existing gates with consumer-side stalls |
| 7 | Audio focus delegation, `SetAudioFocus`, `audio` revoke | Timeout default, ordering | Navigation prompt during media; take focus during media |
| 8 | Bluetooth managed: helper minor (no agent, no quiet, named observation, `AdoptBondPrepareV1`), `AdoptBondedPhone`, `LookupPhone`, `SetPreferredPhone` | Two bonded approved phones with one present; an unrelated paired device; revoked re-adoption | Infotainment-paired A26 adopted and reconnecting; second bonded device present |
| 9 | `ReleaseAll` and sleep | Release ordering under each deadline | Suspend and resume with a live session |

**What breaks for the reference tools.** In managed mode the reference display alone has no sound and nothing to
grant; it is paired with the test grantor tool from PR 3. Standalone, the default, keeps every tool and runbook as
it is. `aa-wired-enrol` is unaffected. The qualification checks read audio events from the receiver log; in managed
mode the play-side events come from the grantor's consumer and PR 6b extends the checks to read them.

**Infotainment's part** (its own repository): the grantor in `infotainmentd`, the audio consumer, the pairing flow
that ends in `AdoptBondedPhone`, the screen grant tied to the app's foreground, and the checklist in contract §10.

## 8. Open owner questions

Only questions the code and the decisions in #269 cannot settle.

**Q1. `infotainmentd` crashes during a session. Keep the phone session for a few seconds, or end it at once?**
- (a) End at once, release everything. Simple; the sound goes anyway, because infotainment plays it.
- (b) Keep the session up to 10 s with no new admissions, the phone told audio focus is lost for now; a restarted
  daemon that re-registers takes the grants over, or they end at 10 s.

Recommendation: (b). A daemon restart is a few seconds, and reconnecting a wireless phone takes much longer. The
10 s matches the existing grace for an active wireless session.

**Q2. Does "audio must not drop sound" (2026-11-23) bind infotainment's playout too?**
- (a) Yes: infotainment plays every frame and any loss is a counted fault.
- (b) Infotainment may resync (jump with a fade) after a long stall, counted, as #247 explores.

Recommendation: (a) as the contract rule now; a change goes through #247 with measurements.

**Q3. Wi-Fi: AA's hotspot and a Wi-Fi internet connection cannot run together on today's single interface. Accept
that?**
- (a) Accept: while AA uses Wi-Fi, infotainment has no Wi-Fi internet.
- (b) Add a second radio (USB Wi-Fi) for the uplink.
- (c) Try AP and station together on the onboard RTL8822CE (untested; its driver already restricts channels, #73).

Recommendation: (a) for v1. The product works offline; revisit if a feature needs internet while AA runs.

**Q4. Microphone for Android Auto voice (assistant, later calls) in v1?**
- (a) No: the microphone stays disabled until infotainment has its own microphone path.
- (b) Yes: add `microphone` as a resource, with infotainment sending captured PCM to AA.

Recommendation: (a). It is a separate qualification, and nothing in the handoff needs it.
