# Audio handoff: Android Auto's separate streams to infotainment's `audiod` (#235, #269)

> **Status: draft. PR 1 to PR 3 of §11 exist.** [aa-scripted-phone](scripted-phone.md#managed-sound) and the
> uninstalled `aa-qa-*` programs offer it in managed mode, over Wi-Fi and USB. **The transport is settled** (2027-01-01): our registration-bound `AF_UNIX` `SOCK_SEQPACKET` socket passed
> the 2.5 h loopback bench on the Jetson (§9). The contract is **frozen only after one external line capture** passes
> on it (§12). Until then a receiver offers it only under a draft key (§2).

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
| Acknowledges every delivery at once, and counts what doesn't fit infotainment's capacity (§5) | Buffer depth, output device, route, output clock and rate correction |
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

Additions to `org.custom.AndroidAutoReceiver1` in `1.32.0`. Only the active registration may call them
(the existing `admit()` rule). Standalone refuses all of them with `Error.IllegalTransition`, and so does a managed
receiver without the draft key. Such a receiver still takes any terms for an `audio` grant.

| Member | In → Out | Use |
|---|---|---|
| `OpenAudio` | `t incarnation, t grant, t session, u version, u max_payload` → `h fd, u version, u max_payload` | One endpoint for this grant and session |
| `ConfirmAudioRetired` | `t incarnation, t grant, t session, s proof` | Infotainment's proof: `drained` or `cancelled` (§7) |
| `ReplyAudioFocus` | `t incarnation, t registration, t session, t grant, t request, u state` | Answer one request (§8) |
| `SetAudioFocus` | `t incarnation, t grant, t session, u state` | Focus change without a request (§8) |
| `AudioFocusRequested` (signal, to the controller only) | `t incarnation, t registration, t session, t grant, t request, u type, s stream` | `stream` is always `unknown`: the phone names none |
| `AudioStateChanged` (signal, to the controller only) | `t incarnation, t registration, t session, t grant, s state, s cause` | `state`: `unattached`, `flowing`, `pressure`, `eof`, `fault` |

`GetExtendedCapabilities` carries the version. The base `GetCapabilities` map stays frozen.

| Key | Value | When |
|---|---|---|
| `audio.handoff.draft` | Draft revision, now `2`. Any incompatible change raises it. Match it exactly | Until the freeze, and only in uninstalled test programs |
| `audio.handoff.video` | `idle`: video does not follow the schedule yet. `follows`: it does | Beside the draft key |
| `audio.handoff` | Wire version, `3` | From the freeze on. It replaces both draft keys |

**Draft 2** (2027-01-02) against draft 1, after the first run with a real phone: AA never withholds a credit. What doesn't
fit is `<role>.overflow`, `withheld_ms` and `phone_loss` are gone (§§5, 6), END has reason 6 (§3.1), and a revoke tells
the phone 5 instead of 3 (§8).

The existing `resources.audio=true` says only that grants exist. It does not mean this protocol is there. Wire
versions 1 and 2 are the prototypes' layouts, so a prototype tool can't be mistaken for version 3.

The caller must connect with D-Bus file descriptor passing (`NEGOTIATE_UNIX_FD`), which the usual client libraries do by
themselves. Without it the bus daemon drops the answer: **the call gets no reply**, not even an error, until the
client's own timeout. The attempt ends as `attach_eof` and the grant is `granted` again.

`GetResources` gains `audio.session` (0 without one), `audio.stream_state` (the signal's state),
`audio.retiring_grant` and `audio.retiring_session` (0 when nothing retires), and `audio.ungranted.media`, `.guidance`
and `.system` (§2.5).

**Causes of `AudioStateChanged`.** `grant` is 0 when none is live.

| `state` | `cause` |
|---|---|
| `unattached` | `session_started`, `session_ended`, `revoked`, or a failed attempt: `attach_timeout`, `attach_eof`, `attach_protocol`, `attach_io`, `attach_fenced` |
| `flowing` | `attached`, or `relieved`: no role was under pressure for 500 ms |
| `pressure` | The role that got there first: `media`, `guidance` or `system`. Only once attached |
| `eof` | `eof` |
| `fault` | `protocol` (a broken record) or `io` |

### 2.2 Grant terms

`GrantResource(..., "audio", ...)` takes exactly these decimal keys. A missing, unknown or out-of-range one fails
`Error.MalformedRequest`. If AA can't reserve the memory, the grant fails `Error.QueueFull`.

| Term | Range | Recommended | Meaning |
|---|---|---|---|
| `capacity_ms` | 2000–10000 | 4000 | Sound per role that may be in flight (§5). Both sides reserve memory for it. More is dropped and counted |
| `idle_hold_ms` | 0–300 | 60 on USB, 120 on Wi-Fi | How long video is held when no sound is scheduled (§4.4) |

These are infotainment's terms, as RH §4.3 point 6 requires. The time to retire is the `deadline_ms` of the revoke
that ends the grant, not a term.

### 2.3 The normal sequence

1. Register, read `GetResources`, `ResumeGrants`. Grant `audio` **before** `StartSession`, so the first sound has a
   home. Without a pending `want_id`, use 0. AA reserves the queue for `capacity_ms` now, or refuses the grant.
2. When AA has an authenticated phone session it raises `audio.session`, a number that never repeats within an
   incarnation, and emits `AudioStateChanged(unattached)`. A reconnect is a new session. From here the phone may send.
   **Until ATTACH the sound waits in AA's own queue**, within the same capacity as later (§5). Open at once, because
   this wait becomes latency.
3. The controller calls `OpenAudio` with 3 and a `max_payload` of 1024–8192 bytes (a multiple of 4). The grant goes to
   `acquiring`. A grant has one endpoint at a time.
4. The controller passes the fd to `audiod` over its own private channel **and closes its own copy**. A copy left open
   hides `audiod`'s death from AA.
5. `audiod` sends ATTACH as its first record within 2 s. AA writes nothing to the socket before it has accepted it.
   Then the grant is `active` and the queue follows in order.

**ATTACH missed.** AA reads the socket once more, and a valid ATTACH found there wins. Otherwise only this attempt is
retired: AA closes the endpoint, the grant is `granted` again (cause `attach_timeout`), and the session's queue stays.
An EOF or a bad first record ends the attempt the same way at once (`attach_eof`, `attach_protocol`), without waiting
for the 2 s. `ResourceChanged(granted)` carries the same word as its reason.
`OpenAudio` may be called again for the same grant and session. Each attempt has its own operation number, so a late
answer can't touch the next one.

**ATTACH too late.** One that AA reads after a revoke, a session end or a raised barrier changes nothing. The grant
core already refuses it: `confirm_acquired` needs the live operation, which each of these ends.

The fd is connected, non-blocking and close-on-exec. AA makes the pair in the supervisor and **keeps its own end there,
on Wi-Fi and on USB**. No other AA process ever holds it, so a dead supervisor is an EOF for `audiod` at once.

**On USB a worker process talks to the phone**, and its sound crosses one more hop inside AA: the *relay*, a private
`SOCK_SEQPACKET` pair that the supervisor makes for each worker (`tools/audio_relay.hpp`). Deliveries, channel stops and
focus requests go up. Focus answers come down. Queue, counts, clock and schedule stay in the supervisor.
`audiod` and the controller see none of this. Its rules:

- **The worker acknowledges a delivery once it is in the relay.** The supervisor has no part in that.
- **The supervisor wakes on the relay and on the endpoint**, not on its next tick.
- **Neither side blocks on it.** What the socket doesn't take waits in the sender in order, and the worker goes on
  serving the link, video and control.
- **Bound up:** what the socket holds and 64 waiting messages in the worker. Together that is at least 1 s of sound in all
  roles. With the scripted phone it was 4.1 s on a laptop. A supervisor that stands still for longer costs the phone
  session: the worker ends it with `ipc_queue_full`.
- **Down** at most two messages can wait: the newest focus answer and the newest refusal.
- A message of the wrong size closes the relay: only a delivery has sound behind its header.
- The time of a delivery is when the worker had all of it.
- If either end dies, the other reads EOF. The worker then ends its session, as it does without its supervisor today.

There is no path to connect to, no second registration and no same-UID attach. Holding the fd is the authority.

### 2.4 Fencing

- Every call names the incarnation. A mismatch is `Error.StaleIncarnation`.
- `OpenAudio` with another grant, an old session, a raised barrier or an endpoint still open or retiring is
  `Error.StaleState`. A bad version or size is `Error.MalformedRequest`.
- An endpoint never outlives its (grant, session). Nothing read from an old one can change a newer one.
- A live endpoint is never replaced in place. Revoke, prove (§7), then grant again. `GrantResource` with `replaces`
  does the same through the grant core's pending replacement. The old grant then has the default deadline of 5000 ms.

### 2.5 Sound without a grant

A phone can send sound while no grant is live, for example a system sound after a revoke: AA can ask it to stop only
through focus. AA then acknowledges it, throws it away and counts its frames per role as `ungranted`, since the
receiver started (`GetResources`).
*Prototype:* its fake phone stops on command (`Replay::stop()`), which a real one doesn't.

## 3. Records

One `SOCK_SEQPACKET` packet is one record. **All integers are little-endian and unsigned.** Reserved fields are zero.
The sizes are exact. Counters, ids and time ranges never wrap. The three ATTACH ids are nonzero.
On the wire stream and delivery ids rise within each role (a delivery id on its first appearance: START or
the first PCM of a later delivery) and are unique across roles. A peer rejects a stream or delivery id that
matches another role's latest id (and, in `audiod`, any unsettled stream of another role); with bounded state
it cannot detect reuse of an older id from another role after that role has moved past it and settled it.
All its blocks repeat the same id and phone stamp. START and its first PCM agree on time and stamp.
Within a stream the epoch stays fixed, including epoch 0, and known content ranges touch.

**EOF.** Nobody may send an empty record. Any read of 0 bytes ends the endpoint, as EOF does. Linux can deliver an
empty record that looks the same, but nothing is freed wrongly by it: release still needs infotainment's proof.
When a peer closes with records unread, Linux reports `ECONNRESET` **once**, ahead of the records that peer sent last.
Both sides must read on after it until the 0 bytes, or they lose the final reports.

`sequence` starts at 1 per direction and endpoint. A record gets the next number when its send succeeds, so a refused
or replaced one leaves no hole. A wrong version, type, size, value or sequence, a truncated packet or a broken limit
is a **protocol fault**: whoever finds it closes the endpoint. AA reports `fault`, queues until full (§5) and waits for a
revoke. `audiod` tells its controller, which revokes.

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
| 24 | 8 | `stream` | Never 0, rises within each role, unique across roles, never reused within a grant |
| 32 | 8 | `delivery` | The phone's message. Never 0, rises within each role, unique across roles |
| 40 | 8 | `first` | Stream frame number of the first frame. For END: the number of frames sent |
| 48 | 8 | `content_epoch` | 0 when unknown |
| 56 | 8 | `content_ns` | Content time of `first`, 0 when unknown |
| 64 | 8 | `phone_us` | The phone's own stamp of the delivery, 0 when it had none. For diagnosis only |
| 72 | 4 | `reason` | END only (below) |
| 76 | 4 | `content_span_ns` | Content time this record covers (§4.1), 0 when unknown |

- PCM follows the header: `frames × channels × 2` bytes, at most `max_payload`. Largest record: 8272 bytes.
- A stream is START, PCM…, END, and its PCM ranges touch. Streams of different roles interleave; one role has one open
  stream.
- **START** carries the first delivery's `delivery`, flag bit 0, `content_epoch`, `content_ns` and `phone_us`. Its
  `frames`, `first`, `reason`, `content_span_ns` and flag bit 1 are 0.
- **END** carries `first` and `reason`. Its `flags`, `frames`, `delivery` and all times are 0. A revoke can cut a
  delivery short, so END may come without a last block before it.
- END reasons: 1 the phone stopped the channel, 2 revoked, 3 session ended, 4 the phone's clock jumped, 5 suspected
  gap in the sound (§6.3), 6 overflow: what followed didn't fit and was dropped (§5). After 4 and 5 a new START follows
  at once, and `audiod` plays on without a gap. After 6 it follows once half the capacity is free. Process death and
  faults give EOF without END.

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
| 40 | 8 | `cancelled` | Frames thrown away: the range after `presented + unknown` |
| 48 | 8 | `generation` | As in SCHEDULE |
| 56 | 8 | `at_ns` | When the frame before `presented + unknown` finished leaving the output |
| 64 | 8 | `until_ns` | Observation void from here, at most 100 ms after `at_ns` |
| 72 | 8 | `unknown` | Frames handed to an output that was lost before their fate was clear |

- Counts never fall. `presented + unknown + cancelled ≤ received ≤` frames sent.
- **A POSITION that raises `unknown`** is taken at that moment, before anything after the gap plays, and is never replaced by a newer one. Its
  new range is `[presented + old unknown, presented + unknown)`. Bit 0 stays clear until the new route has really been
  observed.
- `cancelled` above 0 is legal only after END with reason 2 or 3, after EOF, or once AA has started to retire the
  endpoint. Otherwise it is a fault.
- Clear both observation times when bit 0 is clear. Observing requires at least one presented frame.
- Send one per playing role at least every 50 ms.
- **The final bit settles the stream.** It is legal once END or EOF was read and the three counts add up to every
  frame received, which after END is END's `first`. Nothing may follow for that stream.

**SCHEDULE**, 64 bytes plus 32 per segment: one role's coming sound on one route.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 1 | `version` | 3 |
| 1 | 1 | `type` | 18 |
| 2 | 1 | `role` | |
| 3 | 1 | `count` | 0–8 segments. **0 means unknown** |
| 4 | 4 | `route` | `audiod`'s number for the output. 0 only with `count` 0 |
| 8 | 8 | `sequence` | |
| 16 | 8 | `generation` | Rises on every route change, suspend, output restart or jump. Shared by all roles |
| 24 | 8 | `content_epoch` | 0 with `count` 0 |
| 32 | 8 | `sampled_ns` | When it was worked out |
| 40 | 8 | `until_ns` | Void from here, at most 100 ms after `sampled_ns` |
| 48 | 4 | `reason` | With `count` 0: 1 nothing to play, 2 ran dry, 3 output stalled, 4 route change, 5 suspended, 6 restarting. Else 0 |
| 52 | 4 | `flags` | Bit 0, *more*: sound of this epoch follows after the last segment |
| 56 | 8 | `device_delay_ns` | Already inside the speaker times. For the budget in §9 |

| Segment offset | Size | Field |
|---|---|---|
| 0, 8 | 8 each | `content_from`, `content_to` (ns, half-open) |
| 16, 24 | 8 each | `speaker_from`, `speaker_to` (ns, device delay included) |

For both POSITION and SCHEDULE, a valid interval has positive length. With no segments, clear *more*.
Segments are in order and don't overlap on either axis, each at most 5 s long on both axes, with a slope (speaker ÷ content) of 0.9–1.1.

### 3.3 Limits

| Limit | Value |
|---|---|
| Largest delivery | Media 4800 frames (100 ms), guidance and system 3200 frames (200 ms) |
| AA's `SO_SNDBUF`, `audiod`'s `SO_SNDBUF` | 64 KiB requested |
| Open plus unsettled streams | 64 per role. At the limit AA keeps new ones in its queue until older ones settle |
| Unsettled records | 16,384 per role (§5) |
| `audiod`'s start depth | At most 300 ms |
| Reverse records AA handles per turn | 64, then it serves the phone again |

Neither side blocks on a full socket. AA queues. `audiod` keeps only the newest unsent SCHEDULE per role and POSITION
per stream, except one that raises `unknown`.

The delivery limits are what standalone accepts (`AudioRenderWorker::envelope()`). A larger one is a protocol error of
the phone and ends the session, as in standalone. *Prototype:* 2048 frames for every role, so a guidance packet that
standalone plays would be a fault.

### 3.4 Test vectors

PCM header, sequence 2, media stream 7, delivery 31, 2048 frames from 0, content epoch 4, content 5,000,000,000,000
ns, span 42,666,666 ns, `phone_us` 123,456,789, last block:

```text
03 02 01 03 80 bb 00 00 02 00 10 00 00 08 00 00
02 00 00 00 00 00 00 00 07 00 00 00 00 00 00 00
1f 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
04 00 00 00 00 00 00 00 00 50 39 27 8c 04 00 00
15 cd 5b 07 00 00 00 00 00 00 00 00 aa 0a 8b 02
```

SCHEDULE for that block, sequence 3, route 1, generation 2, sampled at 5,000,060,000,000, valid 100 ms, device delay
20 ms, one segment that puts it 120 ms after its content time:

```text
03 12 01 01 01 00 00 00 03 00 00 00 00 00 00 00
02 00 00 00 00 00 00 00 04 00 00 00 00 00 00 00
00 d7 cc 2a 8c 04 00 00 00 b8 c2 30 8c 04 00 00
00 00 00 00 00 00 00 00 00 2d 31 01 00 00 00 00
00 50 39 27 8c 04 00 00 aa 5a c4 29 8c 04 00 00
00 5e 60 2e 8c 04 00 00 aa 68 eb 30 8c 04 00 00
```

## 4. One clock for sound and picture

### 4.1 Content time

**Content time is the phone's time plus a constant.** The first stamped message on any of the three audio channels or
video fixes the constant, so that its content time equals its arrival. One constant holds for one *content epoch*.
Clock drift shows up only in the slope of SCHEDULE. Never compare content time with the time of day or with now.

| | Rule |
|---|---|
| Picture | Its stamp plus the constant |
| First delivery of a stream | Begins at its stamp plus the constant |
| Every later delivery | Begins exactly where the one before ended |
| End of a delivery | Begin + `frames ÷ rate` + correction. Use this delivery's mapped stamp minus its begin, clamped to ±0.5 % of its nominal length |
| Records of one delivery | Split its span in proportion to frames, rounded down. `content_ns` and `content_span_ns` say where each begins and ends |
| A frame inside a record | Linear between the two |

In integer ns, floor the nominal duration and the magnitude limit (nominal divided by 200).
For offset `i` in a delivery of `n` frames and corrected duration `d`, the boundary is
`begin + floor(i × d / n)`. Subtract adjacent boundaries for record spans. Rounding each span
independently loses time. A decoder can reject a timed record outside its nominal duration
by more than 0.5 % plus 2 ns for rounding.

So the map has no overlaps and no holes within a stream, and `audiod` uses the written boundaries for SCHEDULE instead
of the nominal length. AA knows the error of a delivery's own stamp when it writes its end, and that is the correction
it uses. The pull is needed because the sound's sample clock may drift from the phone's stamps over hours. It is small
because the A26's audio stamps jitter by up to 19 ms (`AudioRenderWorker.hpp`).

**Jumps.** For running audio, compare each mapped stamp with the counted begin. A difference
strictly above 40 ms is a jump. For video only a backward step over 40 ms from the previous stamped
picture counts. Forward spacing can simply mean a low frame rate. Two stamps with opposite jitter
differ by up to 38 ms. The limit is a diagnosis, not a proof that nothing is missing: jitter can hide one lost
delivery of 42.7 ms. Standalone uses the same number (`kMappedPhoneJumpNs`) for telemetry.
The r1, r4 and r6 fixtures record arrival intervals only. With synthetic 2048-frame stamps the 40 ms
test gives zero jumps over 42,666, 42,578 and 42,580 deliveries respectively. Arrival intervals reach
244, 239 and 267 ms. They cannot stand in for phone stamps or validate real stamp jitter.

- **Forward:** END 5 and a new stream at the new stamp, same epoch.
- **Backward**, in audio or video (or a stamp that maps below 0): END 4 on all roles. The stamp and arrival of the
  channel that stepped fix the new constant and a new epoch. Every other channel has unknown time until the offset
  (`mapped - arrival`) of one of its stamps lies within 250 ms of the last accepted offset in this epoch, however long
  that takes.
- **The constant is fixed anew** if another channel steps back over 40 ms from its last accepted phone stamp and still
  doesn't fit.
- **A new stream** in the same role and epoch never begins before the content end of the one before. Its begin is
  moved up to there.
- **No stamp** (`phone_us` 0) in a running stream: the count goes on without correction.
- **Only an open stream goes on that way.** After its end, whatever ended it, the next delivery is the first of a new one.
  Sound that is dropped or `ungranted` moves no clock, and a jump in it isn't `suspected`.
- **A stream that starts without a stamp** has `content_epoch` 0 and no times. `audiod` plays it and it gets no
  schedule. At the first usable stamp AA sends END 4 and a new START with times. So does a channel that joins a new
  epoch.

*Prototype, unproven:* its clock is set by a test command (`TestStep` role 5). No code derives it from a phone. Any
backward stamp, even 1 µs, resets all channels, and any deviation above 1 µs is a suspected gap. On an A26 both would
fire all the time.

*Assumed:* the phone stamps audio and video on one clock. The two-hour Wi-Fi soak supports it (the difference between
the two mappings stayed at 26–31 ms), but only the external capture can show that no fixed offset is left.

### 4.2 Schedule

- SCHEDULE is a **snapshot**. The newest one for a role replaces the one before completely. AA keeps nothing else.
- Send it when anything changes, and at least every 30 ms while it is known.
- It covers the **earliest** sound that has not left the output, in order, up to 8 segments and within one content
  epoch. What comes later is unknown, and that is normal: nine queued prompts need two snapshots. *More* says so.
  Sound without content time gets no segment.
- Sound already handed to the device keeps its real time in its own segment when what follows moves.
- Each role has its own schedule, because guidance can start late without moving the music. **An open role with
  nothing to play must never hold up the others.** The bench's mixer does hold them (`Consumer::mix`), to keep its
  judging simple. Don't copy that.

### 4.3 Observed position, and unknown

POSITION says where the output really was. AA uses it for the counts and to check the schedule. It never moves a
picture or a light.

| Record | May update |
|---|---|
| SCHEDULE | Its role's schedule, for content of its own `content_epoch`, one that AA has sent on this endpoint. `count` 0 names none and voids the schedule for every epoch |
| POSITION, counts | Its stream, until the final bit, whatever the generation |
| POSITION, observed | The output position, only with the newest generation seen in any record |

A lower generation in a SCHEDULE is a fault. A higher one in either record voids the schedules of **all** roles, so
resend each. A new content epoch voids nothing: the old schedule still serves old pictures.

A schedule is unknown from the first of: `count` 0, `until_ns`, a newer generation, EOF, a fault, a revoke. Nothing
else makes it unknown. `audiod` must send `count` 0 at once when it knows, and the 100 ms lifetime covers the cases
where it can't. That meets "unknown within 100 ms". After an output jump it must not publish from the old position.

There is one active route. A change is `count` 0 with reason 4 and a new generation, then a schedule with the new
`route`. Two outputs at once would need a later version; nothing on AA's side could use the second.

### 4.4 Video

AA holds video, as in standalone. `video.sock` doesn't change, its timestamps included: they still come from
`VideoContentClock`. Content time (§4.1) is used only to look up when a picture is due. The screen app needs no new
code.

For each picture, when it is checked for release:

1. **Target**, the first that applies:

   | Case | Due |
   |---|---|
   | The media schedule covers its content time | Its speaker time. Between two segments: extend the earlier, up to the start of the next |
   | It is past the end of a media schedule with *more* | Wait for the next snapshot, up to the cap |
   | It is up to 250 ms past the end of one without | Extend the last segment, and look again until due |
   | The same three for guidance | So guidance leads only where media has nothing. System sound never moves video |
   | Nothing known | The last hold for up to 1 s, then `idle_hold_ms` after the undelayed arrival. Count `video.unscheduled`. With no schedule yet in this session: `idle_hold_ms` at once |

2. **Slew.** The hold falls by at most half the time that passes, as in `VideoOutlet` today. The first valid schedule
   of a new generation is followed at once, up or down. `VideoOutlet` needs a change for that: falling from 600 to 120
   ms at half speed takes 960 ms, and A/V would fail all that time. Pictures that are then overdue leave at once, in
   order.
3. **Order.** Never before the picture ahead of it.
4. **Cap.** At most 700 ms after arrival. It wins over 1–3. Count each one. It is a failure, as RH §4.3 point 3 says.

A schedule that comes late applies to the pictures still held. Those already sent stay sent and were counted.

A picture is never dropped for lack of a schedule. *Prototype:* it retires such a picture unpainted. In the real
receiver that would leave the map black whenever no sound plays, and a dropped picture breaks the ones that refer to
it.

## 5. Credits and memory

**Decision: AA never withholds a credit.** USB keeps one credit per role and Wi-Fi four, and each is returned as soon as
AA has the delivery, whatever becomes of the sound. That is what standalone does today ("the credit is then granted on
receipt", `AudioRenderWorker.hpp`).

**Why: the phone doesn't wait for it.** On 2027-01-02 an A26 on USB sent the next delivery 350–400 ms after a credit was
withheld. That breaks its own window, and the session ended. It happened with `audiod` stalled for 6 s, and 3 s
after `audiod` was killed. #60 had seen the same once (`kStallBypassAfterNs`). So a credit can't hold the phone back, and
a receiver that counts on it loses the session. Draft 1 did. This follows the owner's choice for #60: drop and report,
don't end the session.

**The rule.** For each role, `held` is the sound taken in and not yet presented, unknown or cancelled, in ms, wherever
it is: AA's queue, the kernel, `audiod`, the device. It counts real frames. `records` counts its unsettled records as
if `max_payload` were 1024, and a START as 2 (itself and its END). The budget is `capacity_ms` of `held` and 16,384
`records`. Neither depends on the real `max_payload`, so AA reserves both at `GrantResource`.

- **A delivery that fits is taken in.** From then on AA doesn't throw it away while the grant lives, whatever the stall.
- **One that doesn't fit is dropped whole** and counted as `<role>.overflow`. The open stream ends with END 6, behind
  the sound that was taken in.
- **After that the role takes nothing until both are down to half of their budget.** Then the next delivery starts a new
  stream. Without this rule sound at the limit would come and go with every delivery. The content times of the two
  streams show the gap.
- Each role has its own budget, and the others go on.
- **Sound that arrives while an old endpoint still retires** follows the same rule in the same budget, which the old
  endpoint's unsettled sound still uses. That is only what `audiod` was sent: the rest is `aa_cancel` as soon as AA closes its
  write side. The new sound waits in AA. If that session also ends, or the grant is revoked, it is
  `aa_cancel`.
- **`pressure` comes first,** at three quarters of either budget. If the stall goes on, the controller should retire the
  grant now, while nothing is lost. AA sends no signal for the overflow itself: the counts have it.

Charge each delivery in consecutive 1024-byte chunks with a possible shorter tail. Release each
charge once its last frame settles, and both START/END charges at final settlement of the stream. AA creates a START
only together with the first delivery.
The 64-stream limit counts STARTs sent and still unsettled. A queued start consumes memory and
record budget while waiting for a slot.

**Small deliveries fit too.** Even with one frame each they reach the record limit at about 339 ms of media or 1
s of voice in a continuous stream, above the largest start depth. And `audiod` must start a stream as soon as it holds its depth, **or**
nothing has arrived for the length of the depth, or END was read.

| Stage | What is owned there | Ends with |
|---|---|---|
| Phone | A credit | Delivery received |
| AA queue | PCM | Accepted by the socket, or cancelled |
| Kernel, `audiod`, device | PCM, charged to `held` | `presented`, `unknown` or `cancelled` |

- **A returned credit says only that AA has the delivery.** It never says that the sound was heard. Only POSITION says that.
- **Memory.** At 4000 ms the PCM is at most 768,000 bytes of media and 128,000 each of guidance and system: 1,024,000
  bytes. If `audiod` doesn't read, all of it is in AA. If it reads at once, all of it is in `audiod`. AA reserves it
  at `GrantResource`, `audiod` before ATTACH, and `audiod` must always accept that much.

This reads RH §4.3 point 4 ("one credit per AAP delivery, its owner defined at each stage") as: the credit ends in AA,
and the space it stands for is tracked to the speaker.

*Prototype:* it returns a credit once the sound was `presented`, so with one credit every delivery is followed by a gap,
and a stall leaves the phone without one.

## 6. Counting

### 6.1 The equation

**Every frame that AA received from the phone is in exactly one place:** `submitted` or `overflow` of one grant (§5), or
`ungranted` (§2.5). AA counts it before it acknowledges the delivery. On USB the worker acknowledges, and counting begins
where the supervisor takes the delivery in (§6.2).

`overflow` and `ungranted` frames never reach a stream. For every stream, role and grant:

```text
live:     submitted = presented + unknown + held
retiring: submitted = presented + unknown + discarded + held
retired:  submitted = presented + unknown + discarded
```

| Cause | Frames |
|---|---|
| `aa_cancel` (discarded) | Never sent, dropped at revoke or session end |
| `output_cancel` (discarded) | `cancelled` in the last POSITION |
| `output_lost` (unknown) | `unknown` in POSITION: a route went away with sound in it and the device can't say how far it got. `audiod` must never count such frames as presented |
| `unreported` (unknown) | Sent or perhaps sent, and neither `presented`, `unknown` nor `cancelled` in the last accepted POSITION. Frames only `received` are here too |

Each is one range per stream, except that `output_lost` keeps up to the first 64 loss ranges per stream (the total
stays in the counts). `unknown` is never turned into `discarded`
afterwards: a `cancelled` proof shows the output is quiet, not what was heard.

### 6.2 What survives what

`GetGrant(incarnation, "audio", grant)` has the totals per role, the focus counts, each open or unsettled stream and the
last 32 settled ones. It answers during and after the grant, for the last 64 grants. Besides the usual grant fields:

| Key | Value |
|---|---|
| `<role>.submitted`, `.presented`, `.output_lost`, `.unreported`, `.aa_cancel`, `.output_cancel`, `.held` | Frames (§6.1). `<role>` is `media`, `guidance` or `system`. `held` is 0 once retired |
| `<role>.overflow` | Frames that didn't fit the budget and were dropped (§5). Not part of `submitted` |
| `<role>.latency_max_ms` | The largest latency (§9) of a delivery that an observed POSITION covered |
| `<role>.suspected`, `.suspected_ms` | Count and length of the forward jumps (§6.3) |
| `focus.requests`, `.replies`, `.set`, `.timeouts` | Requests from the phone (one for each signal, repeats not counted, §8), accepted `ReplyAudioFocus` and `SetAudioFocus`, and requests AA answered after 2 s |
| `stream.<id>` | One line: role, `queued`, `open`, `unsettled` or `settled`, then `name=value` pairs: `epoch`, `end` (the END reason, 0 before it), `submitted`, `sent`, `received`, `presented`, `output_lost`, `unreported`, `aa_cancel`, `output_cancel`, and `lost=first+frames,…` when there are loss ranges |
| `streams.omitted` | Streams left out because the answer would pass 48 KiB. The oldest settled ones go first. The totals always count them |

| Event | Effect on the count |
|---|---|
| EOF from `audiod` | Kept. AA reads the remaining reports first |
| Focus request, answer or loss | None. Focus is not an accounting event. What the phone sends after a loss is played or counted like any other sound |
| Screen hidden, `screen` revoked | None. The audio path doesn't read the gate or the attachment |
| Screen app crash | None. The fd is between AA and `audiod`, and the controller holds the registration |
| Session end, reconnect | The session's streams are settled. A new session has new streams |
| USB worker dies | The supervisor reads the relay to its end and counts that, then settles the session (below) |
| Receiver dies | AA's counts are gone, `submitted` included. `audiod`'s received and presented counts are all there is. What lay beyond them is unknown, in size too, and the controller records it so |

**A dead USB worker** loses only what it had received and not yet handed to the relay's socket. Nobody can count that, so
AA doesn't claim it: `submitted` begins where the supervisor takes a delivery in. Normally that is the one delivery it was
working on. Only if the supervisor wasn't reading can it be up to 64 messages more (§2.3). Everything in the socket is
counted exactly, since the supervisor does all sends to `audiod` itself.

*Prototype:* every START uses one of 64 epochs per grant and none is ever freed. Each guidance prompt that the phone
starts and stops takes one, and at the limit credits stop for good. Settled streams must fold into the role totals.

### 6.3 Suspected gaps

A forward jump of the phone's stamps (§4.1) can be lost capture, a pause or a clock step. AA reports the count and
length as `suspected` and never adds them to the equation. It can't tell them apart, so it must not claim either.

## 7. Ending

### 7.1 Revoke

`RevokeResource(incarnation, "audio", grant, deadline_ms, reason)`. The phone session stays.

1. AA closes admission. New sound is `ungranted` (§2.5). Open focus requests are void.
2. AA sends the phone an unsolicited focus change to `loss transient` (5), if the link is up, or to `loss` (3) if that is
   its state already (§8).
3. AA drops what it has not sent, sends END 2 for each open stream if the socket takes it, and shuts down its write
   side.
4. `audiod` reads to EOF, plays out or cancels what it holds, sends a final POSITION for each stream and **closes the
   fd**.
5. The controller calls `ConfirmAudioRetired` once `audiod` has closed and its output is quiet. `drained` or
   `cancelled` is its statement. AA accepts only these two words and treats them alike: it neither keeps the word nor
   compares it with the counts. What happened to the sound is in the counts.
6. With both proofs the grant is `released` in `GetGrant` and the signal, and `GetResources` shows `audio` as `idle`
   again. After the deadline it is `unproven`, and late proofs still release it.

Schedules and focus are fenced from step 1 on. Reports read after it change only the counts.

**Two separate proofs, in any order.** Infotainment proves that its output is quiet. AA's proof is all of these:

- admission is closed;
- the focus change of step 2 is sent or the link is gone (after a session end: the link is gone). On USB "sent" is the worker's
  word that it wrote the message to the phone, or the worker's death;
- every frame is settled (§6.1);
- no AA process holds the endpoint:

| Endpoint | Closed when | Infotainment's proof |
|---|---|---|
| Never opened | Always | Not needed |
| Opened, ATTACH not accepted | AA closed its end | Not needed: no sound was sent |
| Attached | AA read EOF and closed its end, or closed it itself after a fault | Needed |

Confirming where no confirmation is needed, or twice, succeeds and does nothing. What `ConfirmAudioRetired` refuses:

| Case | Error |
|---|---|
| Unknown grant, a session that never was, another word than `drained` or `cancelled` | `Error.MalformedRequest` |
| The grant of another registration, except as in §7.2 | `Error.PeerUnauthorized` |
| AA can still write to the endpoint: nothing ends it yet, so no statement about its output could last | `Error.StaleState` |

An endpoint that already ended by EOF or a fault may be confirmed before the revoke, also before AA's `eof` signal came:
AA first reads what `audiod` sent. The proof is kept for it.

**An endpoint is retired once, whatever ends it.** Proofs belong to the endpoint, and a second cause only changes
where the grant goes afterwards:

| Causes | The grant ends as |
|---|---|
| Only the session's end | `granted`. There is no deadline; a controller that waits blocks only its own next `OpenAudio` |
| A revoke, `ReleaseAll` or the registration's end, before or after it | `released`, with the earliest deadline |
| A replacement, before or after it | `released`, then the new grant, unless a later revoke, a barrier or a missed deadline cancelled that |

The grant core gives every cause a new operation number and refuses proofs for the old one (`end_use`,
`start_revoke`). So the audio hook must keep its proofs per endpoint and hand them in again. If a new phone session
starts meanwhile, its sound waits in AA's queue while the grant is live (§5), and is `ungranted` once it is being revoked.

### 7.2 Other endings

| What happens | AA | Infotainment |
|---|---|---|
| Phone session ends, or a managed restart | As above with END 3. After the proof the grant is back at `granted` and waits for `OpenAudio` with the next session | Drain or cancel, close, confirm. Then open again |
| `ReleaseAll` (sleep) | A revoke of `audio` with the barrier up. `released` is required before sleep | Confirm like any revoke. After `ResumeGrants`, grant again |
| `audiod` dies | State `eof`. Queues until full, then drops and counts what follows as `overflow` (§5). The phone session goes on | The controller checks that the process and its output streams are gone, revokes, confirms `cancelled`, grants again with the new `audiod` |
| Controller dies or unregisters | The session ends at once and everything is revoked (RH §8 Q1). END 3, EOF | `audiod` fades out and closes within 1 s without being told. The next registration confirms |
| USB worker dies | The supervisor takes in what the relay still holds and ends the session: END 3, then shutdown | As for a session end |
| Receiver dies | EOF without END | Retire the old endpoint before granting `audio` in the new incarnation |

**One exception to the ownership rule.** When registration A ends while its attached endpoint still has to be retired, the
registration B that is active now **may call `ConfirmAudioRetired` and `GetGrant` for A's grant**, if it is the one in
`audio.retiring_grant` and `audio.retiring_session`. B can do nothing else with it. Both
calls also answer after the release, as long as B is registered, so B can read the final totals and repeat its
confirmation. What A had already retired itself stays A's: B gets `Error.PeerUnauthorized` for it. This is safe because in managed
mode only the provisioned bus name can register (RH §2.4), and the call only ends authority. *Prototype:* it stays
blocked. `ConfirmScreenRetired` has the same hole today: `ResourceGrantCore::confirm_screen_retired` refuses any other
registration.

### 7.3 After a receiver restart: the startup proof

Every resource starts `unproven`. For `screen`, `tools/wireless-receiver/ScreenBaseline.hpp` (#558) proves that no
older media process lives: each one holds the same bound abstract socket.

**`audio` uses the same lease** (`AudioBaseline.hpp`). Only the supervisor can hold an audio endpoint, and it
holds this socket. So does its worker, which has no endpoint but may still be reading the phone. A second socket would
prove nothing more. `AudioBaseline::poll()` reports clean when all
of this holds:

- this process holds the lease (`ScreenBaseline::descriptor() >= 0`);
- `pending_retire_fence(audio)` exists and names grant 0;
- this process has no audio endpoint and no `AudioRenderWorker`, abandoned ones included;
- no wired worker or probe is running or exiting.

It runs in the main loop right after the screen proof. An orphan worker then
blocks both, and `screen_baseline_blocked` already says so. This proves AA's side. `audiod`'s old endpoint is the
controller's to retire, as with the decoder.

## 8. Focus

- The phone asks with gain (1), transient (2), transient may duck (3) or release (4). AA sends `AudioFocusRequested`.
- **Release** is answered by AA with `loss` (3) at once, and the signal is information. Nothing is left to decide.
- **Gain** needs `ReplyAudioFocus` with an AAP focus state, 1–7. A new request replaces the open one, and a reply to
  an older one is `Error.StaleState`. Every id must match.
- **A repeat is not a new request.** If the phone asks for the same type again while its request is open, nothing changes:
  same id, no second signal, same deadline, and `focus.requests` stays. After an answer the next one is new, also if it
  crossed that answer on its way. So answer every signal.
- **The ids are checked again where the message is written to the phone**, on USB in the worker. There every answer has a number
  that only grows, only the newest is written, and one for an older link is dropped. So a late gain can't undo a revoke.
- No answer within 2 s: AA answers `loss transient` (5) and counts `focus.timeouts`. Infotainment's rule today is to allow
  every request, so answer at once.
- `SetAudioFocus` is for infotainment's own reasons: a call, its own music, or a grant that came after the phone had
  asked. It closes an open request, and a later reply to that one is `Error.StaleState`. *Prototype:* it has no such
  call, so infotainment could not pause the phone's music.
- Without a live grant AA answers every gain with `loss transient` (5). The signal still goes out, with `grant` 0, so
  infotainment can grant and then use `SetAudioFocus`.
- **A revoke sends 5.** If the newest state the phone was told in this session is 3, it stays at 3.
- Focus doesn't touch streams, credits or counts, and is separate from navigation focus.

**What the states do on the A26**, with its music, over USB on 2027-01-02:

| State | The phone's music |
|---|---|
| 1 gain | Plays. After 5 it comes back by itself about 1.5 s after the gain |
| 3 loss | Stops, and **stays off until someone presses play**, also after a new grant and a gain |
| 4 loss transient, can duck | Goes on playing |
| 5 loss transient | Pauses |

**It repeats a gain that gets no answer**, every 0.5 s and about ten times. Then it gives up, and its music stays off until
someone presses play. The 2 s count from the first time it asked, so AA's answer comes well before that.

So use 5 for everything that ends again: a call, a prompt of your own, your own app in front. Use 3 only to stop Android
Auto's music for good. After a revoke, grant again and send `SetAudioFocus` with 1: nothing else is needed.

## 9. Latency

**Definition.** From AA having the whole delivery until its **last** frame leaves the output, device delay included.
The limit is the maximum over a live run without injected faults: **200 ms on USB, 300 ms on Wi-Fi** (owner decision
of 2026-12-12, #186, with no lost audio and at most 2 underruns per 2 h). Both fit the same protocol, because only the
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

**Other delivery sizes.** The table is the budget for the A26's media, 2048 frames. The size of its voice deliveries
is not in our records. At 64 ms, which our tests assume, voice needs a depth of at most 45 ms on USB and 160 ms on
Wi-Fi. Every legal size is played, and a run reports its maxima by role and delivery size. Above the limit is a
failure at any size, until the owner decides otherwise.

**The bench's 200 ms is another limit.** RH §4.3 sets it for the loopback, whatever the arrival pattern. It says
nothing about the 300 ms of a live Wi-Fi run.

**The loopback bench passed** on the Jetson on 2027-01-01: 2.5 h with the recorded Wi-Fi arrivals `r4` (up to 202 ms
late), a depth of 210 ms and 4 credits, 9000 s of steady playback between two rounds of faults. #235 has the record.

| Measured | Result | Allowed |
|---|---|---|
| Schedule against observed position, p99 and worst | 0.56 ms, 0.56 ms | 5 ms, 10 ms |
| Latency without a fault, worst | 258.2 ms | 300 ms |
| Latency after a fault, worst beyond the interruption | 192 ms | 300 ms |
| Drift within a steady segment | 0.06 ms | 5 ms |
| `unknown` after a fault, worst | 75.8 ms | 100 ms |
| Accounting | Exact | Exact |

Read it with care:

- **USB has no long run.** Its profile passed three short ones, worst 122.3 ms of 200 ms.
- **A null sink has no device delay and no clock of its own.** The 45 and 40 ms of the last stage above are not in
  these numbers, and no phone, receiver or mixer of infotainment took part.
- **It leaves time out.** The bench stamps arrival when AA takes the delivery, after any wait for a credit
  (`Source::deliver`).
- The deliberate 1.2 s stall held video for 1296 ms. That is a failure of the 700 ms cap (§10) and waits for #247.

## 10. Recovery after a stall

*Prototype:* when a credit is older than `stall_ms` (500 ms) it clears all schedules and ignores new ones until the
old deliveries have played. Afterwards it takes a range only if it is newer than the last one or matches one it still
has, so a dropped range never comes back. That is why the schedule returned 60–230 ms after the sound.

**What must happen:** the age of a credit or of a delivery says nothing about a schedule. AA never clears or refuses
one because of it (§4.3 lists what does). With snapshots no range can get lost: the newest one always starts at the
earliest sound.

| Stall | `audiod` | AA |
|---|---|---|
| Phone or link late | Runs dry: `count` 0, reason 2. When sound is back, choose the new time and publish it **before** playing | Keeps the last hold, then idle |
| `audiod` stopped | Its schedule expires. When it runs again: new generation, `count` 0, then the real position | Queues up to capacity, then drops and counts (§5) |
| Output stopped | `count` 0, reason 3, new generation. Then as above | Same |

- **Duty of `audiod`: send the new schedule at least 20 ms before the first resumed frame leaves the output.** It can
  always do that, because it chooses the time. AA doesn't acknowledge it. If it comes late, §4.4 applies: the pictures
  still held follow it, and the bench fails the run.
- Sound goes on where it stopped. The extra delay drains by rate correction, at standalone's rates of at most 0.5 %,
  or 1 % above 100 ms. Only what didn't fit the capacity is missing (§5).
- Video follows up to 700 ms. Beyond that it leads, and each picture counts as a failure until #247 settles otherwise.
- **Route lost:** frames the old device took and can't account for go to `unknown` (§6.1). Everything after them plays
  on the new route.
- A 1.2 s stall leaves over a second of extra delay that takes minutes to drain. Infotainment can end it by revoking
  and granting again: a short silence, and every dropped frame counted. See the question in §13. On `pressure` it
  should do so anyway (§5).

## 11. Implementation in the receiver

Four PRs, then the freeze.

| Step | Offers | Where |
|---|---|---|
| PR 1 | Nothing | Library and test tool |
| PR 2 | `audio.handoff.draft`, `video=idle` | Only `aa-scripted-phone` |
| PR 3 | The same: **PCM only**, A/V is not judged | Also the `aa-qa-*` programs, over Wi-Fi first, then USB |
| PR 4 | `video=follows` | The same programs |
| Freeze | `audio.handoff=3`, draft keys gone | The same. Needs the live checks of §12 |
| Production | Managed mode in installed programs | RH row 10, after the freeze |

Each PR that touches D-Bus updates the XML, the integration contract and its checker together. The prototype's tests
stay until PR 4 removes the prototype.

### PR 1. Wire format, counting and clock

See the [silent consumer and independent socket example](../tools/audio-consumer/README.md).
The tests read the two hex vectors directly from §3.4.

- **Code:** `include/aa/ipc/AudioChannel.hpp` and `src/ipc/audio/` with the records, the budget rule, the ledger with
  folding, and the content clock. No D-Bus and no process uses it yet. Also `tools/audio-consumer/`, a small reference
  `audiod` that checks, counts and schedules without sound.
- **Tests:** the vectors in §3.4; every malformed field; the budget at each boundary; `held` never
  above capacity with largest and 1-frame deliveries; 10,000 short prompts in one grant; the recorded arrivals `r1`,
  `r4`, `r6`; **19 ms of jitter together with 4 h of drift at ±100 ppm**, checking that every boundary touches the
  next and sound stays within 20 ms of the picture mapping; a jump each way, a late old stamp, a late anchor, no
  stamp.
- **Test:** the 40 ms limit on the recorded arrivals, with one 42.7 ms delivery removed that jitter hides.
- **Test:** 64 unsettled streams in a role, then a 65th.
- **Test:** one-frame deliveries that stop short of the depth start after the depth's length.
- **Infotainment can start:** its codec and mixer input, against the vectors and `audio-consumer`.

### PR 2. Control, proof and the scripted phone

Done, in two parts: `include/aa/ipc/AudioControl.hpp` with the D-Bus members, both proofs, `AudioBaseline` and the focus
relay, then the [scripted phone](scripted-phone.md#managed-sound) and the grantor's commands.

- **Code:** the D-Bus members, the audio hooks in the grant core (`begin_acquire` at `OpenAudio`, `confirm_acquired`
  at ATTACH, `end_use` at session end), `AudioBaseline`, focus relay. `aa-scripted-phone` in managed mode sends three
  different tones with prompts that start and stop, and takes commands for a stall, a focus request and a clock jump.
  `aa-test-grantor` gets `audio-open`, `audio-confirm` and `audio-focus`.
- **Tests:** every row of §2.3, §2.4, §7 and §8 over a private bus, each pair of endings in both orders; a revoke at a
  full queue with one credit, then a new grant that plays; the barrier; replacement; `audiod` killed before ATTACH,
  mid-delivery and before its final report; a controller that crashes and returns; an orphan process that holds the
  lease keeps `audio` unproven; exact totals each time; standalone refuses each member.
- **Test:** infotainment's proof before AA's, and after it.
- **Test:** the session ends before `OpenAudio`.
- **Infotainment can start:** all of `audiod` and `infotainmentd` against `aa-scripted-phone`, key
  `audio.handoff.draft`. This is its end-to-end seam.

### PR 3. The real transports

Done, in two parts. `tools/managed_audio.hpp` joins a phone session to `AudioControl`, and the managed path opens no
`AudioRenderWorker`. On USB the same class runs in the worker, with the relay of §2.3 (`tools/audio_relay.hpp`) between
it and the supervisor's `AudioControl`. The worker gets its end as the first packet on the handoff channel, so its
arguments are unchanged. Standalone has no relay.

- Sound without a grant is acknowledged and counted.
- Until PR 4, video is held for the receiver's own fixed time: 120 ms on Wi-Fi and 60 ms on USB, or the saved
  `wireless.video_delay_ms` and `wired.video_delay_ms`. The grant's `idle_hold_ms` is checked but not used yet, and the
  `video_pacing` settings do nothing.
- **Tests:** the real supervisor and worker with a scripted link (`tests/managed_qa/wired_audio.py`); the worker killed
  with sound on its way; `audiod` stalled for 0.3, 1.2 and 10 s, dead for 10 s and never there for 10 s, each with the
  phone session, video and the control bus going on, exact counts and sound again afterwards, on USB and on Wi-Fi; the
  supervisor and the worker stopped for 1 s; a check that no `aa-*` client appears in PipeWire in managed mode; the worker has no descriptor of
  `audiod`'s socket; the whole standalone audio suite and the wired worker's argument list unchanged.
- **Measured** on an x86 laptop with sound in all roles and location updates (2027-01-02): `PushLocation` withdrawn until
  the worker confirms took 0.8 ms in the median, 1.1 ms at p99 and at worst.
- **Live** with draft 1, an A26 on USB on the Jetson, 2027-01-02: 48,006 frames/s of media, exact counts in every case, no
  `aa-*` client in PipeWire. Killing the worker gave END 3, and the next session had sound. That run also showed what draft 2
  changes (§§5, 8).
- **Live** with draft 2, the same phone and Jetson, USB, 2027-01-02: `audiod` stalled for 0.3, 1.2, 6 and 10 s, `audiod`
  killed, the supervisor stopped for 1 s, a revoke and a new grant, and 10 s without `OpenAudio`. The session went on, the
  counts were exact and the music came back by itself each time. That run showed the repeated focus requests (§8); the rule
  for them is newer and has only met the scripted phone. Draft 2 has not run over Wi-Fi with a real phone.
- **Known limit: the supervisor still waits inside some calls**, and the sound waits with it. It doesn't serve
  `AudioControl` or the relay meanwhile. Nothing is lost: the relay keeps at least 1 s (§2.3), and `audiod`'s depth covers it
  or the sound stops for that long.

  | Wait | At most |
  |---|---|
  | Location withdrawn, and the worker can't confirm because the phone doesn't read | 1 s, then the worker is stopped |
  | Stopping a wired worker or probe | 800 ms, and the session is over anyway |
  | Saving a setting or an approved phone on a slow disk | 250 ms |

- **Infotainment can start:** the same `audiod` with a real phone on the bench through `aa-qa-receiver`.

### PR 4. Video on the speaker timeline, and the judges

- **Code:** the shared clock and schedule feed `VideoOutlet`'s hold in managed mode. On USB the hold is in the worker and
  the schedule in the supervisor, so the relay must carry it down. `VideoContentClock` stays for
  standalone and for the stamps on `video.sock`. The loopback bench drives this library instead of the prototype,
  which is removed. `managed_qa.py` gets the audio rows below.
- **Tests:** each rule of §4.4, above all video with no sound at all; a restart from a 600 ms to a 120 ms hold;
  schedule back 20 ms or more before the sound after 0.3, 0.6 and 1.2 s stalls; pictures over the cap counted once;
  the signed A/V contract on replays; guidance's schedule arriving before media's; the 20 ms lead measured where
  `audiod` sends the schedule.
- **Infotainment can start:** lighting and A/V checks against final timing.

The bench must pass again on this code. Its verdict so far is about the socket and the prototype, and §§4, 5 and 10
change the prototype's timing.

## 12. Live checks, in order

1. **Loopback on the Jetson**, 2.5 h, with PR 4's code. Limits of RH §4.3. The run of 2027-01-01 (§9) chose the
   transport. This one checks PR 4's timing.
2. **A26 over USB, then Wi-Fi**, with infotainment's `audiod`:
   - music, a prompt and a system sound reach the right roles, which role Maps uses, and the delivery size of each;
   - latency, A/V, no loss, underruns, 30 minutes each, then 2 h on Wi-Fi;
   - screen hidden 10 min and the screen app killed 10 times: sound and counts go on;
   - `audiod` killed, `infotainmentd` killed, revoke and grant again, sleep and wake;
   - focus: a revoke, a new grant and a gain bring the music back by itself, and whether native video focus changes its
     sound.
3. **External line capture**, once, 2.5 h, on the chosen transport: schedule against the real output (p99 5 ms, worst
   10 ms), A/V with picture and lighting, latency with the device, the fixed audio/video offset of §4.1.
4. Then **freeze**: `audio.handoff=3`, the draft key goes, this document moves into the integration contract. Row 10
   follows.

The loopback settled the transport, so PCM over PipeWire isn't pursued further. Step 3 needs a USB sound card with a stereo line
input and a cable from the monitor's audio output (or an HDMI audio extractor) from the owner.

## 13. Decided here, and open

Already settled elsewhere: sound that was taken in is cancelled only by a revoke or the session's end (RH §4.3 point
6, #247). What doesn't fit is dropped and counted (§5, after #60). A controller crash ends the session (RH §8 Q1). Wi-Fi has 300 ms (#186). Infotainment owns mix, focus and
route (2026-11-30, #269). The microphone is off in v1 (RH §8 Q4). The transport was chosen on the loopback
(the socket, 2027-01-01) and is captured externally before the freeze.

**One question for the owner, not urgent.** After a stall of more than 2 s, may infotainment restart the sound on its
own, with a short silence and the late part dropped and counted?

- This is about stalls that end before `pressure`, where nothing would be lost otherwise.
- Yes: the music is live again at once. This is a policy of dropping sound, so it needs your word, even though the
  revoke itself is allowed.
- No: nothing is dropped, and the sound and picture stay late for minutes.
- **Recommendation: yes, above 2 s only.** Standalone already cuts sound at 2 s. Until you answer, infotainment does
  not do it. The protocol is the same either way.
