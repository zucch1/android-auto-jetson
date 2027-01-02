# Audio handoff: Android Auto's separate streams to infotainment's `audiod` (#235, #269)

> **Status: draft. Nothing here is implemented or frozen.** The transport, our registration-bound `AF_UNIX`
> `SOCK_SEQPACKET` socket, is **provisional until the loopback bench verdict**
> ([#557](https://github.com/zucch1/android-auto-jetson/pull/557)). The contract is **frozen only after one external
> line capture** passes on it (§12). Until then a receiver offers it only under a draft key (§2).

In managed mode infotainment lends Android Auto (AA) the sound. AA hands over media, guidance and system sound
separately and unmixed, and `audiod` plays them. This document is meant to be enough to build either side without
asking the other. [resource-handoff.md](resource-handoff.md) §2 (grants) and §4.3 (requirements) are the rules it
implements. Below, **RH** means that document; a plain § means this one.

**Wire layouts are in §3. Everything in §§2–10 is normative once frozen.** "Must" binds the named side. Notes marked
*Prototype* say where `tests/managed_audio/` differs. They are for the implementer of the receiver, not for `audiod`.

| Words | Meaning |
|---|---|
| AA | The receiver: the supervisor process, and for USB also its worker process |
| Controller | `infotainmentd`, the registered consumer |
| Role | 1 media (48 kHz stereo), 2 guidance (16 kHz mono), 3 system (16 kHz mono). All S16LE, interleaved |
| Delivery | One audio message from the phone. The A26 sends media in 2048 frames, 42.7 ms |
| Stream | One unbroken run of sound in one role, with its own id. Frames count from 0 |
| Content time | When a sound or picture belongs on the phone's timeline (§4) |
| Speaker time | When it leaves the output, device delay included |

All times in the protocol are `CLOCK_MONOTONIC` nanoseconds on the one machine, except `phone_us`.

## 1. Who does what

| AA | Infotainment |
|---|---|
| Receives, decodes and separates the three roles | Mixing, ducking, volume, mute, left/right placement |
| Stamps each block with content time | Which navigation speaks. Mute the other at zero gain and keep reading it |
| Returns the phone's credits, within infotainment's capacity | Buffer depth, output device, route, output clock and rate correction |
| Relays the phone's focus requests, sends the answers | Every focus decision |
| Counts every frame until it is presented, cancelled or unknown | Reports what was received, presented and cancelled |
| Holds video to the speaker timeline | Publishes that timeline. Drives the lighting from it, inside its own process |

- AA must not open any sound output in managed mode, whatever fails. There is no fallback to `pulsesink`.
- Guidance is muted by gain, never with `SetNavigationFocus("head_unit")`: that ends the Maps route on the A26
  ([navigation focus](INTEGRATION-CONTRACT.md#navigation-focus)).
- Calls (HFP) and the microphone are not part of this (RH §8 Q4).

**Standalone stays exactly as it is:** the router, `pulsesink`, ducking, playout depths, local focus answers, credit
windows, flags and defaults. The managed path is a separate class, chosen only when the receiver is in managed mode.

## 2. Getting the socket

### 2.1 D-Bus

Additions to `org.custom.AndroidAutoReceiver1`, in the next free minor. Only the active registration may call them
(the existing `admit()` rule). Standalone refuses all of them with `Error.IllegalTransition`.

| Member | In → Out | Use |
|---|---|---|
| `OpenAudio` | `t incarnation, t grant, t session, u version, u max_payload` → `h fd, u version, u max_payload` | One endpoint for this grant and session |
| `ConfirmAudioRetired` | `t incarnation, t grant, t session, s proof` | `proof` is `drained` or `cancelled` (§7) |
| `ReplyAudioFocus` | `t incarnation, t registration, t session, t grant, t request, u state` | Answer one request (§8) |
| `SetAudioFocus` | `t incarnation, t grant, t session, u state` | Focus change without a request (§8) |
| `AudioFocusRequested` (signal, to the controller only) | `t incarnation, t registration, t session, t grant, t request, u type, s stream` | `stream` is always `unknown`: the phone names none |
| `AudioStateChanged` (signal, to the controller only) | `t incarnation, t registration, t session, t grant, s state, s cause` | `state`: `unattached`, `flowing`, `pressure`, `eof`, `fault` |

`GetExtendedCapabilities` carries the version. The base `GetCapabilities` map stays frozen.

| Key | Value | When |
|---|---|---|
| `audio.handoff.draft` | Draft revision, `1` first. Any incompatible change raises it. Match it exactly | Until the freeze, and only in uninstalled test programs |
| `audio.handoff` | Wire version, `3` | From the freeze on. It replaces the draft key |

The existing `resources.audio=true` says only that grants exist. It does not mean this protocol is there. Wire
versions 1 and 2 are the prototypes' layouts, so a prototype tool can't be mistaken for version 3.

`GetResources` gains `audio.session` (0 without one), `audio.stream_state` (the signal's state),
`audio.retiring_grant` and `audio.retiring_session`.

### 2.2 Grant terms

`GrantResource(..., "audio", ...)` takes exactly these decimal keys. A missing, unknown or out-of-range one fails
`Error.MalformedRequest`.

| Term | Range | Recommended | Meaning |
|---|---|---|---|
| `capacity_ms` | 2000–10000 | 4000 | Sound per role that may be in flight (§5). Both sides reserve memory for it |
| `stall_ms` | 100–5000 | 500 | Age of the oldest unpresented frame, beyond its schedule, at which AA reports `pressure`. Only a report |
| `idle_hold_ms` | 0–300 | 60 on USB, 120 on Wi-Fi | How long video is held when no sound is scheduled (§4.4) |

These are infotainment's terms, as RH §4.3 point 6 requires. The time to retire is the `deadline_ms` of the revoke
that ends the grant, not a term.

### 2.3 The normal sequence

1. Register, read `GetResources`, `ResumeGrants`. Grant `audio` **before** `StartSession`, so the first sound has a
   home. Without a pending `want_id`, use 0.
2. When AA has an authenticated phone session it raises `audio.session`, a number that never repeats within an
   incarnation, and emits `AudioStateChanged(unattached)`. A reconnect is a new session.
3. The controller calls `OpenAudio` with 3 and a `max_payload` of 1024–8192 bytes (a multiple of 4). The grant goes to
   `acquiring`. One successful call per (grant, session).
4. The controller passes the fd to `audiod` over its own private channel **and closes its own copy**. A copy left open
   hides `audiod`'s death from AA.
5. `audiod` sends ATTACH as its first record within 2 s. AA checks it and the grant is `active`. PCM sent before that
   waits in the socket; nothing is lost. If ATTACH is late AA stays `unattached` and the controller decides.

The fd is connected, non-blocking and close-on-exec. AA makes the pair in the supervisor. On Wi-Fi the supervisor
keeps AA's end. For USB it passes that end to the worker over the existing handoff channel and closes its own copy, so
a dead worker is an EOF too.

There is no path to connect to, no second registration and no same-UID attach. Holding the fd is the authority.

### 2.4 Fencing

- Every call names the incarnation. A mismatch is `Error.StaleIncarnation`.
- `OpenAudio` with another grant, an old session, a raised barrier or an endpoint already given is `Error.StaleState`.
  A bad version or size is `Error.MalformedRequest`.
- An endpoint never outlives its (grant, session). Nothing read from an old one can change a newer one.
- A live endpoint is never replaced in place. Revoke, prove (§7), then grant again. `GrantResource` with `replaces`
  does the same through the grant core's pending replacement.

### 2.5 Sound without a grant

A phone can send sound while no grant is live, for example a system sound after a revoke: AA can ask it to stop only
through focus. AA then acknowledges it, throws it away and counts it per role as `ungranted`. The no-loss rule binds a
live grant (RH §4.3 point 6), and withholding credits here would stall the session that a revoke must keep.
*Prototype:* its fake phone stops on command (`Replay::stop()`), which a real one doesn't.

## 3. Records

One `SOCK_SEQPACKET` packet is one record. **All integers are little-endian and unsigned.** Reserved fields are zero.
The sizes are exact. No record is empty, so a zero-length read is always EOF.

`sequence` starts at 1 per direction and endpoint and rises by 1 with each record. A wrong version, type, size, value
or sequence, a truncated packet or a broken limit is a **protocol fault**: that side stops using the endpoint and
nothing more is accepted from it. AA reports `fault`, returns no more credits for what this endpoint holds and waits
for a revoke. `audiod` tells its controller, which revokes.

There is no field negotiation. A new layout is a new version, chosen in `OpenAudio`. AA offers the version asked for
or refuses.

### 3.1 AA → `audiod`: 80-byte header, then PCM

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `version` | 3 |
| 1 | 1 | `type` | 1 START, 2 PCM, 3 END |
| 2 | 1 | `role` | 1, 2, 3 |
| 3 | 1 | `flags` | Bit 0: content time valid. Bit 1: last block of its delivery |
| 4 | 4 | `rate` | 48000 or 16000 |
| 8 | 2 | `channels` | 2 or 1 |
| 10 | 2 | `bits` | 16 |
| 12 | 4 | `frames` | In this record. Above 0 only for PCM |
| 16 | 8 | `sequence` | |
| 24 | 8 | `stream` | Never 0, rises across all roles, never reused within a grant |
| 32 | 8 | `delivery` | The phone's message. Never 0, rises across all roles |
| 40 | 8 | `first` | Stream frame number of the first frame. For END: the number of frames sent |
| 48 | 8 | `content_epoch` | 0 when unknown |
| 56 | 8 | `content_ns` | Content time of `first`, 0 when unknown |
| 64 | 8 | `phone_us` | The phone's own stamp of the delivery, 0 when it had none. For diagnosis only |
| 72 | 4 | `reason` | END only (below) |
| 76 | 4 | reserved | 0 |

- PCM follows the header: `frames × channels × 2` bytes, at most `max_payload`. Largest record: 8272 bytes.
- A stream is START, PCM…, END, and its PCM ranges touch. START repeats the first delivery's times. Streams of
  different roles interleave; one role has one open stream.
- END reasons: 1 the phone stopped the channel, 2 revoked, 3 session ended, 4 the phone's clock jumped, 5 suspected
  gap in the sound (§6.3). After 4 and 5 a new START follows at once. Process death and faults give EOF without END.

### 3.2 `audiod` → AA

**ATTACH**, 48 bytes, first and once:

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | `version` = 3 |
| 1 | 1 | `type` = 16 |
| 2 | 2 | reserved |
| 4 | 4 | `max_payload`, as `OpenAudio` returned it |
| 8 | 8 | `sequence` = 1 |
| 16, 24, 32 | 8 each | `incarnation`, `grant`, `session` |
| 40 | 8 | reserved |

**POSITION**, 80 bytes: one stream's cumulative counts, and the observed output position.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `version` | 3 |
| 1 | 1 | `type` | 17 |
| 2 | 1 | `role` | |
| 3 | 1 | `flags` | Bit 0: observed (`at_ns`, `until_ns` valid). Bit 1: final for this stream |
| 4 | 4 | `route` | Not 0 if observed |
| 8 | 8 | `sequence` | |
| 16 | 8 | `stream` | |
| 24 | 8 | `received` | Frames read from the socket |
| 32 | 8 | `presented` | Frames that have left the output, zero gain included |
| 40 | 8 | `cancelled` | Frames thrown away: always the range from `presented` on |
| 48 | 8 | `generation` | As in SCHEDULE |
| 56 | 8 | `at_ns` | When the frame before `presented` finished leaving the output |
| 64 | 8 | `until_ns` | Observation void from here, at most 100 ms after `at_ns` |
| 72 | 8 | reserved | |

- Counts never fall. `presented + cancelled ≤ received ≤` frames sent. `cancelled` above 0 is legal only after END
  with reason 2 or 3, after EOF, or once AA has started to retire the endpoint. Otherwise it is a fault.
- Send one per playing role at least every 50 ms, and one with the final bit when a stream is finished.

**SCHEDULE**, 64 bytes plus 32 per segment: one role's complete future on one route.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `version` | 3 |
| 1 | 1 | `type` | 18 |
| 2 | 1 | `role` | |
| 3 | 1 | `count` | 0–8 segments. **0 means unknown** |
| 4 | 4 | `route` | `audiod`'s number for the output. 0 only with `count` 0 |
| 8 | 8 | `sequence` | |
| 16 | 8 | `generation` | Rises on every route change, suspend, output restart or jump. Shared by all roles |
| 24 | 8 | `content_epoch` | |
| 32 | 8 | `sampled_ns` | When it was worked out |
| 40 | 8 | `until_ns` | Void from here, at most 100 ms after `sampled_ns` |
| 48 | 4 | `reason` | With `count` 0: 1 nothing to play, 2 ran dry, 3 output stalled, 4 route change, 5 suspended, 6 restarting. Else 0 |
| 52 | 4 | reserved | |
| 56 | 8 | `device_delay_ns` | Already inside the speaker times. For the budget in §9 |

| Segment offset | Size | Field |
|---|---|---|
| 0, 8 | 8 each | `content_from`, `content_to` (ns, half-open) |
| 16, 24 | 8 each | `speaker_from`, `speaker_to` (ns, device delay included) |

Segments are in order and don't overlap, each at most 5 s long, with a slope (speaker ÷ content) of 0.9–1.1.

### 3.3 Limits

| Limit | Value |
|---|---|
| Largest delivery | Media 4800 frames (100 ms), guidance and system 3200 frames (200 ms) |
| AA's `SO_SNDBUF`, `audiod`'s `SO_SNDBUF` | 64 KiB requested |
| Open plus unsettled streams | 64 per role. At the limit AA waits for older ones to finish |
| Reverse records AA handles per turn | 64, then it serves the phone again |

Neither side blocks on a full socket. AA queues. `audiod` keeps only the newest unsent SCHEDULE per role and POSITION
per stream, and numbers a record when it sends it.

The delivery limits are what standalone accepts (`AudioRenderWorker::envelope()`). A larger one is a protocol error of
the phone and ends the session, as in standalone. *Prototype:* 2048 frames for every role, so a guidance packet that
standalone plays would be a fault.

### 3.4 Test vectors

PCM header, sequence 2, media stream 7, delivery 31, 2048 frames from 0, content epoch 4, content 5,000,000,000,000
ns, `phone_us` 123,456,789, last block:

```text
03 02 01 03 80 bb 00 00 02 00 10 00 00 08 00 00
02 00 00 00 00 00 00 00 07 00 00 00 00 00 00 00
1f 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
04 00 00 00 00 00 00 00 00 50 39 27 8c 04 00 00
15 cd 5b 07 00 00 00 00 00 00 00 00 00 00 00 00
```

SCHEDULE for that block, sequence 3, route 1, generation 2, sampled at 5,000,060,000,000, valid 100 ms, device delay
20 ms, one segment that puts it 120 ms after its content time:

```text
03 12 01 01 01 00 00 00 03 00 00 00 00 00 00 00
02 00 00 00 00 00 00 00 04 00 00 00 00 00 00 00
00 d7 cc 2a 8c 04 00 00 00 b8 c2 30 8c 04 00 00
00 00 00 00 00 00 00 00 00 2d 31 01 00 00 00 00
00 50 39 27 8c 04 00 00 ab 5a c4 29 8c 04 00 00
00 5e 60 2e 8c 04 00 00 ab 68 eb 30 8c 04 00 00
```

## 4. One clock for sound and picture

### 4.1 Content time

**Content time is the phone's time plus a constant.** The first message with a phone stamp, on any of the three audio
channels or video, fixes the constant so that its content time equals its arrival. All four channels use it. One
constant for one *content epoch* means there is no rate change inside the clock: the difference between the phone's
clock and the output's shows up only in the slope of SCHEDULE, which its owner measures.

- Content time drifts away from `CLOCK_MONOTONIC`. Never compare it with the time of day or with now.
- **A stream's sound is contiguous.** `audiod` plays its blocks back to back whatever `content_ns` says, and uses it
  to place a stream's start and to write SCHEDULE. The A26's audio stamps jitter by up to 19 ms
  (`AudioRenderWorker.hpp`), so AA counts frames from the stream's start and pulls the count toward the stamps by at
  most 0.5 % of each delivery.
- **Jumps.** A stamp more than 40 ms off the count ends the stream. Forward it is END 5, same epoch. Backward it is
  END 4 on all roles and a new content epoch. A channel whose next stamp still belongs to the old clock sends unknown
  times until it fits the new one. 40 ms is standalone's own limit (`kMappedPhoneJumpNs`).
- **Unknown.** A delivery without a stamp continues the count. A stream that starts without one has `content_epoch` 0:
  `audiod` plays it as soon as its depth allows and sends SCHEDULE with `count` 0.

*Prototype, unproven:* its clock is set by a test command (`TestStep` role 5). No code derives it from a phone. Any
backward stamp, even 1 µs, resets all channels, and any deviation above 1 µs is a suspected gap. On an A26 both would
fire all the time.

*Assumed:* the phone stamps audio and video on one clock. The two-hour Wi-Fi soak supports it (the difference between
the two mappings stayed at 26–31 ms), but only the external capture can show that no fixed offset is left.

### 4.2 Schedule

- SCHEDULE is a **snapshot**. The newest one for a role replaces the one before completely. AA keeps nothing else.
- Send it when anything changes, and at least every 30 ms while it is known.
- It covers all content `audiod` holds for that role that has not left the output. Sound already handed to the device
  keeps its real time in its own segment when what follows moves.
- Each role has its own schedule, because guidance can start late without moving the music. **An open role with
  nothing to play must never hold up the others.** The bench's mixer does hold them (`Consumer::mix`), to keep its
  judging simple. Don't copy that.

### 4.3 Observed position, and unknown

POSITION says where the output really was. AA uses it for the counts and to check the schedule. It never moves a
picture or a light.

SCHEDULE is unknown from the first of: `count` 0, `until_ns`, a newer content epoch or generation, EOF, a fault, a
revoke. Nothing else makes it unknown. `audiod` must send `count` 0 at once when it knows, and the 100 ms lifetime
covers the cases where it can't. That meets "unknown within 100 ms". After an output jump it must not publish from the
old position. A new generation voids the schedules of all roles, so resend each.

There is one active route. A change is `count` 0 with reason 4 and a new generation, then a schedule with the new
`route`. Two outputs at once would need a later version; nothing on AA's side could use the second.

### 4.4 Video

AA holds video, as in standalone, and `video.sock` doesn't change. The screen app needs no new code.

| Situation | Hold |
|---|---|
| Media schedule covers the picture's content time | Its speaker time |
| Only guidance has a schedule | Guidance's. System sound never moves video |
| The picture is up to 250 ms newer than the schedule's end | Extend the last segment, and look again until it is due |
| Unknown | Keep the hold in use for up to 1 s, then move to `idle_hold_ms` after the picture's undelayed arrival. Count `video.unscheduled` |
| More than 700 ms after arrival | Send it at 700 ms. Count each one. It is a failure, as RH §4.3 point 3 says |

The hold never falls faster than half the time that passes (today's `VideoOutlet` rule). A picture is never dropped
for lack of a schedule. *Prototype:* it retires such a picture unpainted. In the real receiver that would leave the
map black whenever no sound plays, and a dropped picture breaks the ones that refer to it.

## 5. Credits and memory

**Decision: USB keeps one credit, Wi-Fi keeps four, and each is returned when AA has taken the delivery in and there
is room for the next, not when it was heard.** That is what standalone does today ("the credit is then granted on
receipt", `AudioRenderWorker.hpp`) and what the soaks qualified.

*Prototype:* `replenish()` waits for `presented`. With one credit the next delivery can't arrive until the last has
been heard, so every delivery is followed by a gap. More credits don't repair it:

- At 200 ms of latency five deliveries of 42.7 ms are in flight, at 300 ms eight, which is the most
  `AudioCreditPolicy` allows.
- Even with eight, an output stall of 1.2 s would hold the phone back for about a second. Its capture buffer is 341
  ms. What doesn't fit is lost in the phone, where nobody can count it.

**The rule.** For each role, `held` is the sound taken in and not yet presented or cancelled, in ms, wherever it is:
AA's queue, the kernel, `audiod`, the device. A delivery counts as at least 1 ms. AA returns a role's oldest owed
credit when

```text
held + window × largest delivery ≤ capacity_ms
```

so everything the phone may still send already has room. The rest stays owed until a POSITION makes room.

| | USB | Wi-Fi |
|---|---|---|
| Credits per role | 1 | 4 |
| Reserved for them: media, voice | 100, 200 ms | 400, 800 ms |
| `held` at which credits stop, at 4000 ms: media, voice | 3900, 3800 ms | 3600, 3200 ms |

| Stage | What is owned there | Ends with |
|---|---|---|
| Phone | A credit | Delivery received |
| AA queue | PCM and the owed credit | Credit: the rule above. PCM: accepted by the socket |
| Kernel, `audiod`, device | PCM, charged to `held` | `presented` or `cancelled` |

- **A returned credit says there is room. It never says the sound was heard.** Only POSITION says that.
- **Memory.** At 4000 ms the PCM is at most 768,000 bytes of media and 128,000 each of guidance and system: 1,024,000
  bytes. If `audiod` doesn't read, all of it is in AA. If it reads at once, all of it is in `audiod`. Both reserve it
  at `OpenAudio`, and `audiod` must always accept that much.
- **No loss.** While the grant lives, neither side discards, whatever the stall. When `held` is full AA stops
  crediting, reports `pressure`, and the phone waits. If that lasts longer than the phone's own buffer, sound is lost
  in the phone. AA shows it as `withheld_ms` and, when sound resumes, as a suspected gap (§6.3).

This reads RH §4.3 point 4 ("one credit per AAP delivery, its owner defined at each stage") as: the credit ends in AA,
and the space it stands for is tracked to the speaker.

## 6. Counting

### 6.1 The equation

AA counts a frame as `submitted` before it returns any credit for it. For every stream, role and grant:

```text
live:     submitted = presented + held
retired:  submitted = presented + discarded + unknown
```

| Cause | Frames |
|---|---|
| `aa_cancel` (discarded) | Never sent, dropped at revoke or session end |
| `output_cancel` (discarded) | `cancelled` in the last POSITION |
| `unreported` (unknown) | Sent, and neither presented nor cancelled in the last POSITION |

Each is one range per stream. `unknown` is never turned into `discarded` afterwards: a `cancelled` proof shows the
output is quiet, not what was heard.

### 6.2 What survives what

`GetGrant(incarnation, "audio", grant)` has the totals per role, `withheld_ms`, `latency_max_ms`, the focus counts,
each open or unsettled stream and the last 32 settled ones. It answers during and after the grant, for the last 64
grants.

| Event | Effect on the count |
|---|---|
| EOF from `audiod` | Kept. AA reads the remaining reports first |
| Focus request, answer or loss | None. Focus is not an accounting event. What the phone sends after a loss is played or counted like any other sound |
| Screen hidden, `screen` revoked | None. The audio path doesn't read the gate or the attachment |
| Screen app crash | None. The fd is between AA and `audiod`, and the controller holds the registration |
| Session end, reconnect | The session's streams are settled. A new session has new streams |
| USB worker dies | The worker keeps its counts in a shared page the supervisor made, like the video `state_fd`. The supervisor settles them |
| Receiver dies | AA's counts are gone. `audiod`'s last received and presented counts are all there is. The rest of that incarnation is unknown, and the controller records it so |

*Prototype:* every START uses one of 64 epochs per grant and none is ever freed. Each guidance prompt that the phone
starts and stops takes one, and at the limit credits stop for good. Settled streams must fold into the role totals.

### 6.3 Suspected gaps

A forward jump of the phone's stamps (§4.1) can be lost capture, a pause or a clock step. AA reports the count and
length as `suspected` and never adds them to the equation. It can't tell them apart, so it must not claim either.

## 7. Ending

### 7.1 Revoke

`RevokeResource(incarnation, "audio", grant, deadline_ms, reason)`. The phone session stays.

1. AA closes admission. New sound is `ungranted`. Open focus requests are void.
2. AA sends the phone an unsolicited focus `loss`, if the link is up.
3. AA drops what it has not sent, sends END 2 for each open stream if the socket takes it, and shuts down its write
   side.
4. `audiod` reads to EOF, plays out or cancels what it holds, sends a final POSITION for each stream and **closes the
   fd**.
5. The controller calls `ConfirmAudioRetired` with `drained` or `cancelled`. AA answers `Error.Busy` (a new error
   name) until it has read `audiod`'s EOF; retry. `drained` with frames missing is `Error.StaleState`.
6. With both proofs the grant is `released`. After the deadline it is `unproven`, and a late proof still releases it.

Credits, schedules and focus are fenced from step 1 on. Reports read after it change only the counts.

### 7.2 Other endings

| What happens | AA | Infotainment |
|---|---|---|
| Phone session ends, or a managed restart | As above with END 3. After the proof the grant is back at `granted` and waits for `OpenAudio` with the next session | Drain or cancel, close, confirm. Then open again |
| `ReleaseAll` (sleep) | A revoke of `audio` with the barrier up. `released` is required before sleep | Confirm like any revoke. After `ResumeGrants`, grant again |
| `audiod` dies | State `eof`. Keeps what it holds and owes credits once full. No discard until the revoke | The controller checks that the process and its output streams are gone, revokes, confirms `cancelled`, grants again with the new `audiod` |
| Controller dies or unregisters | The session ends at once and everything is revoked (RH §8 Q1). END 3, EOF | `audiod` fades out and closes within 1 s without being told. The next registration confirms |
| USB worker dies | The session ends. EOF without END | As for a session end |
| Receiver dies | EOF without END | Retire the old endpoint before granting `audio` in the new incarnation |

**One exception to the ownership rule.** After a controller crash the old registration can't confirm any more. So
`ConfirmAudioRetired` accepts the **current** registration for the `audio.retiring_grant` shown by `GetResources`.
This is safe because in managed mode only the provisioned bus name can register (RH §2.4), and it only ends authority.
*Prototype:* it stays blocked. `ConfirmScreenRetired` has the same hole today:
`ResourceGrantCore::confirm_screen_retired` refuses any other registration.

### 7.3 After a receiver restart: the startup proof

Every resource starts `unproven`. For `screen`, `tools/wireless-receiver/ScreenBaseline.hpp` (#558) proves that no
older media process lives: each one holds the same bound abstract socket. For `audio` no such report exists.
`main.cpp` reports it clean without looking, and only in the `AA_MANAGED_QA` build, so in any other managed build
`audio` could never be granted.

**Use the same lease.** The processes that can hold an audio endpoint are exactly those that hold this socket, the
supervisor and its worker, so a second socket would prove nothing more. `AudioBaseline::poll()` reports clean when all
of this holds:

- this process holds the lease (`ScreenBaseline::descriptor() >= 0`);
- `pending_retire_fence(audio)` exists and names grant 0;
- this process has no audio endpoint and no `AudioRenderWorker`, abandoned ones included;
- no wired worker or probe is running or exiting.

It runs in the main loop right after the screen proof, and the assumption in `main.cpp` goes. An orphan worker then
blocks both, and `screen_baseline_blocked` already says so. This proves AA's side. `audiod`'s old endpoint is the
controller's to retire, as with the decoder.

## 8. Focus

- The phone asks with gain (1), transient (2), transient may duck (3) or release (4). AA sends `AudioFocusRequested`.
- **Release** is answered by AA with `loss` at once, and the signal is information. Nothing is left to decide.
- **Gain** needs `ReplyAudioFocus` with an AAP focus state, 1–7. A new request replaces the open one, and a reply to
  an older one is `Error.StaleState`. Every id must match, so a late gain can't undo a revoke.
- No answer within 2 s: AA answers `loss` and counts `focus.timeouts`. Infotainment's rule today is to allow every
  request, so answer at once.
- `SetAudioFocus` is for infotainment's own reasons: a call, its own music, or a grant that came after the phone had
  asked. *Prototype:* it has no such call, so infotainment could not pause the phone's music.
- Without a live grant AA answers every gain with `loss`.
- Focus doesn't touch streams, credits or counts, and is separate from navigation focus.

## 9. Latency

**Definition.** From AA having the whole delivery until its **last** frame leaves the output, device delay included.
The limit is the maximum over a run without injected faults: **200 ms on USB, 300 ms on Wi-Fi** (owner decision of
2026-12-12, #186, with no lost audio and at most 2 underruns per 2 h). Both fit the same protocol, because only the
depth differs and `audiod` owns it. The controller knows the transport: it named it in `StartSession`.

| Stage | Owner | USB | Wi-Fi |
|---|---|---|---|
| Receive to socket | AA | 5 ms | 5 ms |
| Socket to mixer | `audiod` | 5 ms | 5 ms |
| Buffer depth, for a delivery that is on time | `audiod` | 60 ms | 120–180 ms, adaptive |
| Excess from a late start or clock drift, before rate correction removes it | `audiod` | 30 ms | 20 ms |
| Length of one delivery | phone | 42.7 ms | 42.7 ms |
| Output period and device delay | `audiod`, hardware | 45 ms | 40 ms |
| **Sum** | | **187.7 ms** | **232.7–292.7 ms** |
| Left | | 12.3 ms | 7.3 ms at the deepest |

The depths are standalone's measured ones: on USB the delay within 2 s was at most 43.3 ms on the later builds
(`docs/qualification/wired-perf-runbook.md`), and the Wi-Fi depth was tuned in #433. `audiod` may choose others within
the sum.

**About the 196.8 ms.** The 2.5 h bench run on the Jetson peaked there with a depth of 120 ms. It passes, but read it
with care:

- **120 ms is not a USB depth.** With one delivery and the socket it already costs 173 ms and leaves 27 ms for drift
  and the device. The bench played a Wi-Fi arrival pattern (default `r4`) against the USB limit.
- **The excess was never removed.** That mixer has no rate correction, so a late first delivery stays in the delay for
  good. That would explain the 34 ms above 120 + 42.7, but the result doesn't break it down. `audiod` must correct its
  rate.
- **It leaves time out.** The bench stamps arrival when AA takes the delivery, after any wait for a credit
  (`Source::deliver`). And its sink is a null sink, with no device delay.

## 10. Recovery after a stall

*Prototype:* when a credit is older than `stall_ms` (500 ms) it clears all schedules and ignores new ones until the
old deliveries have played. Afterwards it takes a range only if it is newer than the last one or matches one it still
has, so a dropped range never comes back. That is why the schedule returned 60–230 ms after the sound.

**What must happen:** the age of a credit or of a delivery says nothing about a schedule. AA never clears or refuses
one because of it (§4.3 lists what does). Snapshots make a lost range impossible, as each contains everything.

| Stall | `audiod` | AA |
|---|---|---|
| Phone or link late | Runs dry: `count` 0, reason 2. When sound is back, choose the new time and publish it **before** playing | Keeps the last hold, then idle |
| `audiod` stopped | Its schedule expires. When it runs again: new generation, `count` 0, then the real position | Queues and credits up to capacity |
| Output stopped | `count` 0, reason 3, new generation. Then as above | Same |

- **The new schedule must be at AA at least 20 ms before the first resumed frame leaves the output.** `audiod` can
  always do that: it chooses the time.
- Sound goes on where it stopped. The extra delay drains by rate correction, at standalone's rates of at most 0.5 %,
  or 1 % above 100 ms. Nothing is skipped.
- Video follows up to 700 ms. Beyond that it leads, and each picture counts as a failure until #247 settles otherwise.
- A 1.2 s stall therefore leaves over a second of extra delay that takes minutes to drain. Infotainment can end it by
  revoking and granting again: a short silence, and every dropped frame counted as discarded. See the question in §13.

## 11. Implementation in the receiver

Four PRs. All offer `audio.handoff.draft`, and only from uninstalled programs: `aa-scripted-phone` and the `aa-qa-*`
set. Installed programs keep refusing managed mode until row 10. Each PR updates the XML, the integration contract and
its checker together. The prototype's tests stay until PR 4 removes the prototype.

### PR 1. Wire format, counting and clock

- **Code:** `include/aa/ipc/AudioChannel.hpp` and `src/ipc/audio/` with the records, the credit rule, the ledger with
  folding, and the content clock. No D-Bus and no process uses it yet. Also `tools/audio-consumer/`, a small reference
  `audiod` that checks, counts and schedules without sound.
- **Tests:** the vectors in §3.4; every malformed field; credits at each boundary for windows 1 and 4; `held` never
  above capacity with largest and 1-frame deliveries; 10,000 short prompts in one grant; the recorded arrivals `r1`,
  `r4`, `r6`; stamps with 19 ms jitter, a 40 ms jump each way, a missing stamp.
- **Infotainment can start:** its codec and mixer input, against the vectors and `audio-consumer`.

### PR 2. Control, proof and the scripted phone

- **Code:** the D-Bus members, the audio hooks in the grant core (`begin_acquire` at `OpenAudio`, `confirm_acquired`
  at ATTACH, `end_use` at session end), `AudioBaseline`, focus relay. `aa-scripted-phone` in managed mode sends three
  different tones with prompts that start and stop, and takes commands for a stall, a focus request and a clock jump.
  `aa-test-grantor` gets `audio-open`, `audio-confirm` and `audio-focus`.
- **Tests:** every row of §2.4, §7 and §8 over a private bus; the barrier; replacement; `audiod` killed before ATTACH,
  mid-delivery and before its final report; a controller that crashes and returns; an orphan process that holds the
  lease keeps `audio` unproven; exact totals each time; standalone refuses each member.
- **Infotainment can start:** all of `audiod` and `infotainmentd` against `aa-scripted-phone`, key
  `audio.handoff.draft=1`. This is its end-to-end seam.

### PR 3. The real transports

- **Code:** the managed path in `aa-wireless-receiver` and, with the fd and the shared count page over the handoff
  channel, in the wired worker. Managed code no longer opens an `AudioRenderWorker`. Today both do, so a managed test
  run plays through `pulsesink`. Sound without a grant is acknowledged and counted.
- **Tests:** the real supervisor and worker with a scripted link; worker killed at each step; `audiod` stalled 0.3,
  1.2 and 6 s, and the control bus still answering within its bounds; a check that no `aa-*` client appears in
  PipeWire in managed mode; the whole standalone audio suite and the wired worker's argument list unchanged.
- **Infotainment can start:** the same `audiod` with a real phone on the bench through `aa-qa-receiver`.

### PR 4. Video on the speaker timeline, and the judges

- **Code:** the shared clock and schedule feed `VideoOutlet`'s hold in managed mode. `VideoContentClock` stays for
  standalone. The loopback bench drives this library instead of the prototype, which is removed. `managed_qa.py` gets
  the audio rows below.
- **Tests:** each row of §4.4, above all video with no sound at all; schedule back 20 ms or more before the sound
  after 0.3, 0.6 and 1.2 s stalls; pictures over the cap counted once; the signed A/V contract on replays.
- **Infotainment can start:** lighting and A/V checks against final timing.

The bench must pass again on this code. Its verdict so far is about the socket and the prototype, and §§4, 5 and 10
change the prototype's timing.

## 12. Live checks, in order

1. **Loopback on the Jetson**, 2.5 h, with PR 4's code. Limits of RH §4.3.
2. **A26 over USB, then Wi-Fi**, with infotainment's `audiod`:
   - music, a prompt and a system sound reach the right roles, and which role Maps uses;
   - latency, A/V, no loss, underruns, 30 minutes each, then 2 h on Wi-Fi;
   - screen hidden 10 min and the screen app killed 10 times: sound and counts go on;
   - `audiod` killed, `infotainmentd` killed, revoke and grant again, sleep and wake;
   - focus: what the phone does after `loss`, after a gain that comes late, and whether native video focus changes its
     sound.
3. **External line capture**, once, 2.5 h, on the chosen transport: schedule against the real output (p99 5 ms, worst
   10 ms), A/V with picture and lighting, latency with the device, the fixed audio/video offset of §4.1.
4. Then **freeze**: `audio.handoff=3`, the draft key goes, this document moves into the integration contract. Row 10
   follows.

If the loopback verdict goes against the socket, §§1, 4 and 6–10 stand. PCM then moves to PipeWire, under the rules
found in #557, and the socket still carries the reverse records. Step 3 needs a USB sound card with a stereo line
input and a cable from the monitor's audio output (or an HDMI audio extractor) from the owner.

## 13. Decided here, and open

Already settled elsewhere: no loss under a live grant, and only a revoke or the session's end cancels (RH §4.3 point
6, #247). A controller crash ends the session (RH §8 Q1). Wi-Fi has 300 ms (#186). Infotainment owns mix, focus and
route (2026-11-30, #269). The microphone is off in v1 (RH §8 Q4). The transport is chosen on the loopback and captured
externally before the freeze (2026-12-31).

**One question for the owner, not urgent.** After a stall of more than 2 s, may infotainment restart the sound on its
own, with a short silence and the late part dropped and counted?

- Yes: the music is live again at once. This is a policy of dropping sound, so it needs your word, even though the
  revoke itself is allowed.
- No: nothing is dropped, and the sound and picture stay late for minutes.
- **Recommendation: yes, above 2 s only.** Standalone already cuts sound at 2 s. Until you answer, infotainment does
  not do it. The protocol is the same either way.
