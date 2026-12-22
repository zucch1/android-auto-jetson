# Wired end-to-end live QA (phase B)

Phase A uses `ctest -R wired_e2e` and host module verification.
This document describes the **phase-B procedure**: it qualifies the real approved phone over USB/AOA on
`jetson.local` and drives the full projection path.

> Phase B is owner/orchestrator-controlled. Host tests (`ctest -R wired_e2e`) do
> not qualify live projection; no projection claim is made until a live run
> produces the result record below.

## Build

Phase B must run an optimized native build: `cmake --preset host-release` on the
Jetson. The `jetson-aarch64` cross preset does not build the receivers
(`cmake/WiredE2e.cmake`). `RelWithDebInfo` is acceptable when symbols are
needed. Never the Debug `host-dev` or `host-asan` preset: a
Debug build is not a slower measurement of the same code — building only the
projection widget's pixel conversion unoptimized reproduced a 106.8 ms A/V
failure against the 50 ms gate, where the same commit measured 16.2-30.1 ms
optimized, because that conversion runs on the GUI thread and delays paint and
the 5 ms display pump. Record the `CMAKE_BUILD_TYPE` and the effective C++
compiler flags (the build directory's `CMakeCache.txt`) in the run report.

The task-32 performance collector enforces this and refuses to start a stage
without that proof (`BLOCKED unoptimized_build`, see
`docs/qualification/wired-perf-runbook.md`); `--allow-unoptimized-build` there is
a tooling-debugging override, never a qualification run. This harness's own
`projection_timeout_ms` budget and every gate value are unchanged.

## Components wired on the target

| Stage | Module | Evidence |
| --- | --- | --- |
| USB/AOA transport | task 28 (`aa-usb-aoa-probe`, `aa_transport_usb`) | AOA switch + framed round trip, port `1-2.1` |
| Session lifecycle | task 17 (`aa_session`) | lifecycle transitions to `active` |
| Channels | task 18 (`aa_channels`) | discovery + channel opens answered |
| Video channel → consumer | task 22 (`aa_video`) + task 23/24 | video access units reach the dummy display |
| Audio | task 25 (`aareceiver-audio`) | routed to the current HDMI/DP PipeWire sink |
| Input | task 26 (`aa_input_service`) | display input reaches the input channel |
| Trust | task 27 (`aa_trust`) | approved phone admitted; revoke fails closed |
| Diagnostics | task 19 (`aa_diagnostics`) | redacted session telemetry |

The integrator is `aa::app::WiredSession` (`include/aa/app/WiredSession.hpp`,
`src/app/WiredSession.cpp`), built as `aa_wired` (see `cmake/WiredE2e.cmake`). It
composes the modules above and reimplements none of them.

## Prerequisites (once per target)

1. Task-29 udev policy installed:
   `sudo -n bash tools/usb-policy/install.sh` (matched ids on any host port,
   #133).
2. Approved phone connected on any host USB port (phone mode `04e8:6860`
   before the AOA switch; `18d1:2d00`/`18d1:2d01` after). Pass that port to the
   receiver with `--port`; the qualified rig uses `1-2.1`.
3. Approved-phone trust store loaded (task 27) for the phone's wired identity.
   A serial-backed wired approval matches the phone on any port (#133); a
   port-only (serial-less) approval matches only the port it was approved on.
   Approve a new phone with `aa-wired-receiver --wired-enrolment` plus
   `aa-wired-enrol` (docs/wired-enrolment.md), never by hand-editing the store.
4. Display connected (DP-1 or HDMI-A-1 `connected`) and a PipeWire output sink
   present (`pactl list short sinks` or `pw-cli`). The perf harness
   (`tools/perf/aa-projection-perf.sh`) exports the X session it is told about
   with `--display-env DISPLAY[,XAUTHORITY]`; it falls back to the caller's
   exported `DISPLAY`/`XAUTHORITY` and only then to `:1`. X11 clients also need
   `XAUTHORITY` pointing at the authority cookie of the target X server (the
   owning session's cookie file) - without it the X connection is refused with
   an authentication failure. With GDM automatic login the owner's session is on
   display `:0` with its cookie at `/run/user/<uid>/gdm/Xauthority`, and `:1` is
   the display of a manually started second session: the qualification needs the
   display the owner's screen session is actually on, so pass it explicitly,
   e.g. `--display-env ":0,/run/user/<uid>/gdm/Xauthority"` (or export
   `AA_DISPLAY`/`AA_XAUTHORITY`, or that session's `DISPLAY`/`XAUTHORITY` for
   the run). Read `--help` and the runbook's display-session note; a value that
   is not a plain session path is a usage error.
5. A wired receiver binary on the target: `aa-wired-receiver`
   (`tools/wired-receiver/main.cpp`), which runs `aa::app::WiredSession` over
   the real `aa_transport_usb` endpoint with `transport::admit_via(TrustStore)`
   admission and serves the task-21 D-Bus contract, the task-22 video server,
   the task-24 input server and the task-25 audio router. CLI:
   `aa-wired-receiver --port <usb-port-context> [--store PATH] [--no-bus]`.
   The source builds natively on ARM64 (on the Jetson via
   `cmake --preset host-release && cmake --build --preset host-release` or as
   the ARM64 Debian package `-DAA_ENABLE_DEB_PACKAGE=ON`, see
   [debian-package.md](../debian-package.md)); `aa_protocol_adapter` and the
   receiver binaries are native-only CMake targets (the `jetson-aarch64` cross
   preset builds the smaller sysroot-verification subset). If no target binary
   is deployed, the live projection step below records BLOCKED on
   `receiver_binary_unavailable_on_target`.

## One documented command sequence

From the development checkout (bounded ssh, fail-closed):

```bash
tools/wired-qa/run-wired-live-qa.sh --readiness-only

tools/wired-qa/run-wired-live-qa.sh \
    --receiver /opt/aa/aa-wired-receiver \
    --display  /opt/aa/aa-dummy-display
```

Each invocation writes `result.json` with mode 0600 in a fresh private
`$XDG_RUNTIME_DIR/aa-wired-live-qa.XXXXXX` directory (mode 0700) and prints
the full result path. `XDG_RUNTIME_DIR` must name an existing directory.
An explicit `--out` requires an existing parent directory that is not
world-writable and a new file path; existing files and symlinks are refused.
Use a private directory for explicit output, never a path directly under `/tmp`.

The harness exits non-zero with a `BLOCKED` result (`blocked_on`) whenever a
prerequisite is unmet - an unreachable host, an absent phone, an uninstalled
policy, a disconnected display, a missing audio sink, or a projection that never
reaches the contract within the budget. Exit 0 requires the D-Bus `GetState`
contract to report `projecting`, an active session, painted video, audio pump
timing and delivered input. PASS also requires complete logs and the
supervisor's recorded display exit status of 0. A confirmed nonzero exit
reports `display_exit_<code>`, even with incomplete telemetry.

`AA_DISPLAY_STOP_GRACE_STEPS` sets the display's SIGTERM grace in 100 ms
steps. The default is 80 (8 seconds), also used for unset or invalid values.
Teardown escalates independently at 10 seconds, so keep overrides below
100 steps for the supervisor to have time to record the display's exit.

## Observables to record (fed into the task-30 receipt)

- `projection_reached`: `busctl --user call org.custom.AndroidAutoReceiver
  /org/custom/AndroidAutoReceiver org.custom.AndroidAutoReceiver1 GetState`
  reports `projecting`. This is a consumer-admission signal ONLY - it does not
  prove phone media delivery, and `projecting` with no observed media is
  NON-PASS.
- `video_present`: BOTH the receiver log's `video_sent` events (units crossed
  the task-22 channel) AND painted frames on the dummy display (`frames_painted`
  > 0 with `render_ok` from the shipped test-only status channel,
  `tools/dummy-display/test_control.hpp`). `video_sent` alone only proves units
  crossed the channel, not that anything painted.
- `audio_present`: BOTH `audio_chunks` and `media_timing` records from the
  receiver log. The current receiver emits `audio_chunks` only after a
  successful pump writes frames; timing alone can also appear at final flush
  after a failed pump and is not delivery evidence.
- `input_evidence`: an `input_forwarded` record with `"ok":"true"`. The bare
  event is not proof of delivery (`"ok":"false"` means the send failed).
- `startup_budget_ms`: the receiver's `active` event value (session start ->
  active projection wall time), compared against the wired reconnect/startup
  budgets.

## Budget caveats carried from task 9 (do NOT claim)

Task 9 is reduced-scope (owner-signed): the decode p95 latency budget (<=33 ms at
1280x720@30) and the software H.264 fallback qualification are **withdrawn**.
Phase B must not claim them. A/V-sync and audio-latency budgets are measured in
task 32.

## Wired audio playout policy and added latency (#228)

`aa-wired-receiver` uses the lossless playout clock by default
(`--audio-playout-ms` default `60` ms, max `180` ms; stop-and-wait
`max_unacked 1`; catch-up off) with video held to match (`--video-delay-ms
match`, following `audio_write_completed`'s `playout_offset_ns`). Up to the sink
wired audio drops no sample (within the limits below) and inserts silence only
for a stream start, a resume or a real underrun; the cost is latency:

- steady: ~`60` ms on wired audio, video, touch-to-photon and IDR recovery
  (leaving ~`940` ms of the `1.0` s `waiting_idr_max` budget);
- after a burst with a full 8-chunk backlog: up to ~`360` ms, drained by playing
  0.5% fast, up to 1% while the excess is over `100` ms: about `10` s per 100 ms
  of deep excess, ~`45` s from ~`360` ms to `75` ms. Packets of any size down to
  a third of a millisecond are corrected (a short run takes the whole frame its
  predecessors' fractions add up to);
- after a sink stall of `S` ms past a slot: everything later plays ~`S` - 20 ms
  later (one `audio_playout_retime`) and drains the same way. A sink that stood
  still (its server paused: the write blocked) plays on from where it was, so its
  stamps stay where they were (`held_ms` = `shifted_ms`; `pulsesink` runs with
  `slave-method=none` on wired so it does not drop the pause's worth to catch its
  clock up). Time lost between writes, which the sink played through dry, moves
  its stamps instead (`held_ms` 0): written on at slots that had passed, the rest
  would be lost behind the ring buffer's read position;
- video is held with the audio up to `700` ms (wireless too since `#230`): a 16-chunk burst
  or a stall of about `600` ms, leaving ~`300` ms of the `1.0` s budget. Deeper,
  the hold is clipped (`video_hold_capped`) and A/V parts by the rest until it
  drains;
- a stopped stream (`AV_STOP`, a restart, the receiver's own shutdown) plays out
  what was accepted, what only the decoder still holds included, so it goes quiet
  one playout offset later. A shutdown takes at most `2` s for that and the
  sink's end of stream together (`400` ms of it kept for the latter); what does
  not fit is reported.

**Known limits of a sink stall that recovers (`#232`):**

- The write in progress can lose up to ~`50` ms (one piece) inside the sink.
  Measured at the output with a `300` ms stall before `pulsesink` took the piece:
  34 to 48 ms of a continuous tone. The router counts those frames as played, so
  no counter shows it. This path is **not** lossless at the output; only what
  comes after that piece is kept.
- A/V stays within the gates only while the offset stays under the wired hold cap:
  stalls up to about `600` ms (`700` ms less the normal `60` ms depth). Beyond,
  video leads audio by the rest until the buffer has drained back under the cap
  (5 to 10 ms/s): after a `1` s stall up to `300` ms, 92 of 100 pairs over 50 ms.
- With `slave-method=none` the sink no longer corrects its device clock's drift
  from the system clock. A slower device blocks writes later, which the router
  takes as a stall it holds and drains; a faster one would run the sink's ring
  down by the drift. Measured on the Jetson: about 2 ppm (7 ms an hour).

Where latency ends and loss begins:

| Case | Outcome |
| --- | --- |
| one write blocked, sink recovers, stall + depth before it within `2` s | every frame but those in the blocked write is kept, and nothing is withheld from the phone: each role queues `4.4` s by time, whatever the packet size. The blocked write itself can lose up to ~`50` ms inside the sink (`#232`); over ~`600` ms of stall A/V parts as above |
| audio would play more than `2` s after its content time (its chunk's arrival plus its place in the chunk), also after a stall or in a stream started behind another | the part beyond is cut: `audio_playout_overflow`, `playout_overflows`, `frames_overflowed` |
| the sink fails its write (`2` s deadline, lost route) | stuck: what is queued is dropped and reported (`audio_stall_bypass`, `sink_write_error`), the sink reopened, the session survives (#60) |
| one write blocked over `2` s without failing, and a credit withheld for 250 ms (queue full) | the same drop and report, trigger `credit_wait` |
| a stop whose tail would not leave room for two of the next stream's largest messages (~4 s queued) | cancelled and reported (`audio_stop_discarded`); also what a shutdown could not play out in its `2` s (no write starts unless the one before it says it will end `400` ms earlier) |

Check on a long hold with navigation prompts over music, from the last
`media_timing`: `frames_trimmed`, `frames_shed`, `frames_padded`,
`frames_caught_up`, `playout_overflows` all `0`; `frames_silence` and
`frames_skipped` grow only with `audio_playout_underrun` or
`audio_playout_anchor` records; `frames_compressed` / `frames_stretched` follow
the phone's clock (a few hundred ppm of `frames_decoded`). No
`audio_stall_bypass` and no `audio_stop_discarded`; `playout_retimes` grows only
with `audio_playout_retime` records, and a provoked sink pause makes one, with
`held_ms` equal to `shifted_ms` (d0c5b41 retimed again behind each one: 28 for a
1 s `pipewire-pulse` pause, then cut 6.3 s). A provoked stall may be heard as a gap of up
to ~50 ms besides the stall itself, and one over ~600 ms breaks the A/V gates
(`#232`). Listen for pitch movement after it: 1% is 17 cents, slid
in over about half a second. `--audio-playout-ms 0` restores the legacy
arrival-time model.

## Privacy

Device serials/MACs/IPs/host names are never written to committed content or
the receipt; the harness redacts before export (the JSON artifact carries the
host only as a truncated SHA-256 digest, and remote command arguments are
shell-quoted so caller-supplied values stay literal). Raw captures stay under
`/tmp` on the host.
