# Projection performance + soak measurement (wired & wireless)

`aa-projection-perf.sh` measures wired (USB/AOA) and wireless (Wi-Fi AP) Android
Auto projection performance on the target Jetson and evaluates the **contractual**
budgets. Phase A ships the tool, its JSON schemas, its fixtures/tests and the
phase-B runbook; the actual 30-minute performance run and 2-hour soak are run
under orchestrator control (see `docs/qualification/wired-perf-runbook.md` and
`docs/qualification/wireless.md`).

```
tools/perf/
  aa-projection-perf.sh            entry point (strict CLI, fail-closed)
  aa_projection_collect.py         on-target collector (launched over ssh)
  aa_build_guard.py                refuses a stage from an unoptimized build or a
                                   binary that build did not produce
  aa_host_preflight.py             checks target readiness/isolation before stages
  aa_transport.py                  wired/wireless transport helpers for collector
  aa_video_measurements.py         bounded side-band video endpoint reducer
  aa_video_pacing.py               video presentation pacing metrics/evaluator
  aa_measurement_coverage.py       shared typed active-window evidence contract
  aa_audio_gate.py                 monotonic wireless audio gate evaluator (#186, #417)
  aa_log_integrity.py              receiver/display JSONL integrity and truncation checks
  aa_export_run_logs.py            exports bounded per-stage run logs from target
  aa_perf_report.py                capture -> result document + budget verdict
  aa_perf_schema.py                stdlib JSON Schema validator (own output)
  aa_av_contract.py                signed A/V contract (shared with the drive smoke)
  aa_av_same_content.py            same-content A/V evaluator (shared with the drive smoke)
  aa_moving_map.py                 moving-map workload (shared with the drive smoke)
  aa_soak_chain.py                 the 1800 s + 7200 s soak chain
  aa_synthetic_matrix.py           #85's synthetic matrix: a generated clip on every
                                   video path of the test display, no phone
  aa_live_matrix.py                #85's wired live matrix: runs drive smoke + 1800 s
                                   comparison per video path on the Jetson with a phone
  aa_remote_stop.sh                stops a collector run on the target and confirms
                                   its cleanup (phone restore fallback)
  audio-write-completed.schema.json receiver audio_write_completed event schema
  aa-projection-perf-v4.schema.json current result-document contract (v4)
  aa-projection-perf-v3.schema.json historical v3 results (signed A/V)
  aa-projection-perf-v2.schema.json historical v2 results (A/V max <= 50 ms)
  aa-projection-perf.schema.json   historical v1 validation only (build block optional)
  README.md                        this file
```

## Contractual budgets

The current contract is defined by `aa-projection-perf-v4.schema.json` and
`aa_perf_report.py` (`BUDGETS_V4`). Historical results keep their own budgets.

| Metric | Budget | Gate |
| --- | --- | --- |
| receiver RSS | <= 250 MB (peak) | FAIL on miss |
| receiver CPU | <= 50 % of one core (sustained) | FAIL on miss |
| RSS growth over the run | < 10 % | FAIL on miss |
| A/V, every 5 s window mean | within ±40 ms (`av_window_mean_abs_ms`) | FAIL on miss |
| Same-content A/V, phone pacing | within ±40 ms per judged 5 s window (`av_same_content`), with at least 80% judged after startup | FAIL on a measured miss, BLOCKED on insufficient evidence |
| A/V, p99 \|skew\| | <= 50 ms (`av_p99_abs_ms`) | FAIL on miss |
| A/V excursions (\|skew\| > 90 ms) | at most floor(active s / 1800) pairs (`av_excursions`) | FAIL on miss |
| A/V hard cap | no pair over 150 ms (`av_hard_cap_pairs`) | FAIL on any |
| A/V, max \|skew\| | (`av_max_abs_ms`) | informational in v3/v4 (owner decision 2026-11-17) |
| A/V audio coverage | >= 90 % of the active window (`av_coverage_pct`) | FAIL on miss, including no audio |
| audio path latency (`audio_latency_ms`, lifetime max write lateness) | wired <= 200 ms; wireless <= 300 ms (owner decision 2026-12-12, #186) | FAIL on miss |
| lost audio (`audio_loss_sources`: how many of stall dropouts, unrecovered stalls, catch-ups, playout overflows, stop discards and trimmed frames show a loss) | wireless: 0, every component known | FAIL on any known loss, BLOCKED when a component is unknown and none shows a loss (wireless); informational on wired, never changes a wired verdict |
| playout underruns (`audio_playout_underruns`) | wireless: ceil(2 x requested s / 7200), so 1 per 1800 s stage, 2 per 7200 s | FAIL on miss (wireless); informational on wired |
| crashes | 0 | FAIL on any |
| helper RSS | `null` | recorded `null` in the native perf report (helper RSS is recorded separately in the wireless qualification receipt) |

Frame drops, decode timing (p50/p95/fps/frames), IPC throughput/latency, mean
RSS and peak CPU and the thermal state are **recorded** but are not gates. The
decode p95 <= 33 ms budget is **WITHDRAWN** (task-9 owner sign-off): decode
timing is reported informationally and the tool never asserts it.

Exit codes: `0` PASS, `1` FAIL (budget violation), `2` usage error, `3` BLOCKED
(prerequisite or gated metric unavailable), `4` internal contract violation.
A green run without measured values is never a pass: if a gated metric cannot be
measured the run is BLOCKED.

## Build guard

The run measures the deployed binaries, so the build type is part of the
measurement. Before the receiver or the display starts, `aa_build_guard.py`
reads `CMAKE_BUILD_TYPE` from the `CMakeCache.txt` of the build directory named
by `--build-dir` (or `AA_BUILD_DIR`) and refuses an unoptimized build with
`BLOCKED unoptimized_build` (exit 3). An unoptimized pixel conversion on the GUI
thread delays paint and the 5 ms display pump enough to fail the 50 ms A/V gate
on its own. `Release`, `RelWithDebInfo` and `MinSizeRel` pass
(case-insensitively); `Debug`, an unset value, an unreadable cache and a missing
build directory are refused. `--allow-unoptimized-build` is a debugging
override: it prints a warning and its runs are not qualification results. No
budget value changes.

Naming a build directory is not enough by itself: the guard also ties it to the
binaries this run launches. A binary inside the build directory (symlinks
resolved) is accepted; a copy deployed elsewhere is accepted only when it is
byte-identical to a binary that build produced; anything else is
`BLOCKED build_dir_mismatch` (exit 3). A cross build names the build tree on the
host that built it: `aa-projection-perf.sh` checks that local `CMakeCache.txt`
and derives each launched binary from the tree before anything is launched
remotely, and the capture records `build.verified_on: "host"` instead of a
target-side check it could not make.

Every run records the build in the capture and in the result JSON:
`build.build_type`, `build.build_dir`, `build.allow_unoptimized_build`,
`build.verified_on` and `build.non_qualifying`, plus the resolved binary paths
when they were verified. A run the override admitted is
`build.non_qualifying: "NOT_QUALIFYING: unoptimized_build"`, is reported
`BLOCKED` with that `blocked_on` instead of `PASS` (a measured budget miss still
`FAIL`s), and keeps its measured values visible. The collector writes those
lines to stderr and the launcher keeps them in the run output even on success, so
the build record is never silent.

## V2 active-window completeness

The reporter accepts `aa-projection-perf-capture/2`, `/3` and current `/4` captures
and emits the matching `aa-projection-perf` result version;
missing versions and historical v1 captures are not promoted. Historical results can still be checked explicitly with
`aa_perf_schema.py validate tools/perf/aa-projection-perf.schema.json old.json`.
That is historical validation, not current qualification.

`measurement_coverage` is independently parseable after raw capture removal.
Its only window is the reporter's replayed active progress
`[started_ns,last_ns]`, in integer nanoseconds relative to the same-host
monotonic origin. The capture's active duration is cross-checked, never used as
an alternative window. Nominal sample spacing is <=5s; availability permits
gaps <=10s, including both edges. Missing starts have a null window, not
fabricated zero timestamps. Short or stalled active runs fail.

Every active RSS sample and entire first-active thermal inventory is required.
Thermal IDs combine sysfs directory and type; null, missing or changed inventory
blocks completeness. Negative finite temperatures are legal. RSS includes early
active breaches; growth needs actual first/last samples and a positive initial
value. CPU uses adjacent raw tick reads without bridging missing/decreasing
reads. Sustained CPU is duration-weighted and null unless the baseline and every
interval exist. Startup/shutdown resource readings never contribute.

All runs use `strict-all-zones`. A capture or report marked
`orin-nano-cv-unavailable/1` yields a retirement error (#404). Use the original
tool revision to analyze evidence under that historical policy.

Video evidence has one sealed summary per active sample interval for consumption,
IPC matches and decode. Edge-inclusive coverage retains whole-window counts,
bytes and gaps beyond 4096 observations. A ten-second event-time reorder horizon
seals whole sample intervals; old replay cannot repair sealed gaps. Capacity loss
latches `coverage_capacity`. Rings retain the last 4096 eligible processing-order
deltas with nearest-rank percentiles. Six decode/IPC event scalars are forbidden; they are
derived exclusively from evidence. Diagnostic `video_telemetry` never proves
completeness.

### Measurement cutoff versus terminal diagnostics

Immediately after `VideoMeasurements.finish(last_sample)`, before the receiver
grace wait, termination or final log drain, the collector snapshots the ordinary
event measurements, including scalars, counters, startup timing and `helper_rss_mb: null`,
plus invalid-measurement markers and all `video_telemetry`. Samples, sealed video
evidence and progress retain their existing semantics. An event first consumed
after this cutoff cannot change measurements, even if its completion timestamp
is backdated into the prior window; sealed intervals cannot reopen.

Scalar peaks (including audio latency/skew and matched A/V), drops and counters
remain **run-cumulative observations admitted through the measurement cutoff**.
They are not newly startup-exclusive active-window metrics: startup maxima are
not subtracted and counter scope is not reset. RSS/CPU/thermal and video evidence
are reduced over the active window separately.

Terminal `err` records, crashes, actual exit status, early exit, unexpected
display death and unsuccessful bounded cleanup remain genuine failure information
through cleanup. Shutdown records leave the frozen measurements unchanged.

The **wireless audio gate** has a separate evidence window. It includes every
source from the start through the first `media_timing` emitted at or after the
measurement cutoff, inclusive. The collector uses `emit_ns` to order records
even when the final drain reads them out of order. Stall bypasses use their
own `at_ns` when present. The worker timestamps the transition before releasing
its lock, so a bypass can count even if published after the closing reading.
A malformed `at_ns` leaves stall evidence uncertain.

A stop discard with an explicit null `role` comes from worker shutdown. It
counts through the measurement cutoff only, even if shutdown produces the
closing reading. Role-specific discards count through that reading. They carry
no occurrence time, so a discard committed before cutoff but published after
the closing reading can still escape detection. Conversely, a role-specific
discard during the interval from cutoff to the reading can fail the stage.

Every valid event and periodic reading contributes a lower bound. Lifetime
totals include startup. The gate takes the larger of the event count and the
cumulative peak where they overlap. Only the closing reading establishes
coverage. A missing or malformed field leaves its counter uncertain, and
without the reading all counters remain uncertain. A proven breach still
fails the stage. Otherwise incomplete evidence blocks it.

Missing RSS/CPU/thermal or any video stream yields BLOCKED/INCOMPLETE, without
adding throughput/FPS/thermal/decode budgets. Definite measured budget breaches
and failed runs retain FAIL precedence. Nominal/overload JSON fixtures are short,
synthetic **offline-only** v2 captures; separate tests synthesize 1800/7200-second
evidence. Neither proves a live run or hardware authenticity.

## Usage

```sh
tools/perf/aa-projection-perf.sh --mode wired --duration 30m \
    --build-dir "$BUILD_DIR" --drive-smoke "$SMOKE_JSON" --phone-serial "$SERIAL" \
    --media-uri "$MEDIA" --media-component "$PKG/$ACT" --out /tmp/perf-30m.json
tools/perf/aa-projection-perf.sh --mode wired --duration 2h \
    --build-dir "$BUILD_DIR" --drive-smoke "$SMOKE_JSON" --phone-serial "$SERIAL" \
    --media-uri "$MEDIA" --media-component "$PKG/$ACT" --out /tmp/soak-2h.json
tools/perf/aa-projection-perf.sh --readiness-only --out /tmp/readiness.json
tools/perf/aa-projection-perf.sh --mode wired --duration 30m \
    --capture capture.json --out result.json     # offline: report a capture
```

Every live stage requires `--build-dir DIR` (or `AA_BUILD_DIR`),
`--drive-smoke RESULT` (or `AA_DRIVE_SMOKE`), `--phone-serial SERIAL` (or
`AA_PHONE_SERIAL`), `--media-uri URI`, and `--media-component PKG/ACTIVITY`: a
passing `tools/wired-qa/aa_drive_smoke.py` result from that same phone, for the same receiver/display sha256, the default video offer and
configuration and the full 600 s, at most 24 h old (#137). Without one the
stage is `BLOCKED drive_smoke_*` (exit 3) before the collector starts. A wired
phone must be attached on `--port`. A wireless phone may use any USB port: the
checks are its adb serial, host USB presence without AOA, and the AP session
peer matching the phone's own address. See the
runbook's **Drive smoke before any soak**. The soak chain is the 1800 s and
7200 s stages; the 60 s stage is retired.

`--duration` is strict: `<int>[smh]?` (no unit = seconds). Anything else is a
usage error (exit 2). `--mode` is `wired` or `wireless`. `wireless` is for live
stages only and needs `--phone-id N`, `--store DIR/approved-phones.json` and
`--ap-interface IFACE` (plus optional wireless flags `--ap-channel`,
`--diagnostic-timing`, `--audio-max-unacked`, `--video-max-unacked`; see the
[runbook](../../docs/qualification/wired-perf-runbook.md#wireless-sessions---transport-wireless)). `--host` (default
`jetson.local`) and `--port` (default `1-2.1`) select the target; `--receiver`
and `--display` name the installed binaries. Every ssh is wrapped in `timeout`.

The remote X session comes from `--display-env DISPLAY[,XAUTHORITY]`, then
`AA_DISPLAY`/`AA_XAUTHORITY`, then the caller's `DISPLAY`/`XAUTHORITY`; `:1` is
only the fallback (it is the display of a manually started second session, not
the owner's session). The same environment is used by `--readiness-only`, so the
`xrandr` evidence and the measured display are the same one.

### Live video comparison windows (`aa_live_matrix.py`)

`tools/perf/aa_live_matrix.py` runs #85's wired live comparison on the Jetson
across `software`, `nvdec_cpu`, `gpu_upload`, and `gpu_zero_copy` (`gpu_blit`
is recorded as `BLOCKED`, and `1440p60` is omitted by default as out of v1.0).
Each passing cell runs 30 s idle power, a 600 s uninstrumented drive smoke, a
30 s pre-soak quiet wait (allowed unchanged by `aa_soak_chain.py`), the 1800 s
comparison stage with `--video-pacing`, and 30 s idle power (~42.5–43.5 min per
passing cell).

Run one row per ~3.5–4 h window against the same `--out` directory (720p30,
1080p30, then 1080p60 — 5 runnable cells each, ~3.5 h per row, ~10.5–11 h
total):

```sh
python3 -B tools/perf/aa_live_matrix.py --out "$OUT" --build-dir "$BUILD_DIR" \
    --phone-serial "$SERIAL" --port 1-2.3 --media-uri "$MEDIA" \
    --media-component "$PKG/$ACT" --display-env ":0" --row 720p30 \
    --time-limit-minutes 240
# Repeat with --row 1080p30, then --row 1080p60 (same --out resumes cleanly).
```

Before the first cell, `aa_live_matrix.py` verifies `--port` under
`/sys/bus/usb/devices` and checks the `--host` (default `localhost`) SSH
session. `aa-projection-perf.sh` starts the 1800 s stage over that session and
does not forward `HU_KEY_PATH` or `PULSE_SINK`, so the session itself must have
both: a readable credential, and the sink the sound should go to instead of the
desktop's output. When running on the Jetson, the simplest way is a small `ssh`
wrapper first on `PATH`, which accepts only the local host, sets the two
variables and runs the command in a local shell.

Use `--cell NAME` to rerun a single disturbed cell; the closing
`*-software-again` baseline is held until the row's other runnable cells are
final.

## Measurement sources

The collector runs on the target and reads only procfs/sysfs plus the receiver's
newline-delimited JSON event stream:

| Metric | Source |
| --- | --- |
| receiver RSS / CPU | `/proc/<pid>/status` (`VmRSS`), `/proc/<pid>/stat` (utime+stime over the sampling interval) |
| thermal state | `/sys/class/thermal/thermal_zone*/{temp,type}` |
| frame drops | receiver `decode_stats.frame_drops`: run-cumulative observed outlet AU drops plus one per display picture withheld at presentation handoff through the measurement cutoff; shutdown-only final flush excluded |
| decode timing | matched `video_decode_completed` local submit-entry / I420-copy completion events |
| IPC | correlated `video_ipc_send` / `video_ipc_receive` endpoints; consumed payload bytes over measured consumer window |
| A/V sync | peak absolute schedule-to-completion latency difference of concurrent `video_presented` / `audio_write_completed` events; audio completes at `presented_ns` (#60, owner-approved 2026-11-08: when the chunk starts playing, max(handoff, its slot on the sink's clock from the element's position query)). Receivers on this contract log the key on every write, `null` when the sink gave no slot; a whole legacy log without the key keeps the `completed_ns` handoff. A `null`/malformed value, or a run mixing writes with and without the key, invalidates A/V rather than mixing endpoints |
| audio scheduling skew (informational) | `media_timing.audio_scheduling_skew_ms` |
| audio latency | an event field `audio_latency_ms` |
| audio stall dropouts (informational) | `audio_stall_bypass` `phase:"end"` events with outcome `write_returned` or `sink_reopened`: sink stalls survived by dropping audio (#60), and the `dropped` + `discarded` + `partial` chunks every ended stall cost (`partial`: some frames reached the sink before the rest was cancelled); in-flight chunks the blocked write fully delivered are reported as `rendered`, not lost |
| audio catch-up loss (raw totals, v3/v4; a proven event fails the wireless gate) | `audio_catch_up` events (#154): the receiver dropped a placement backlog in one run because the run would have played more than the configured catch-up watermark (`--audio-catch-up-watermark-ms`; `0`, the default, disables catch-up, and 90 ms is only an example) behind its arrival (typically the phone's burst after a sink stall). Each record carries the render worker's running totals over the receiver's life, `events_lifetime` and `frames_lifetime` (output-rate frames removed beyond the ordinary bounded drift trim; that 5 ms-per-run allowance is not included), which survive a sink reopen (`frames_total` restarts there) and restore any earlier record the rate-limited media log dropped. `audio_catch_up_events` / `audio_catch_up_frames` are the newest record's totals and `audio_catch_up_ms` is those frames as duration at the logged `rate`. A `media_telemetry_dropped` notice after the newest catch-up record (a lost record no later one restores), a malformed record, or a catch-up record or notice cut off mid-line makes all three null: unknown, never undercounted. The totals freeze at the measurement cutoff, but the receiver reports a drop only with a later media record, possibly as it stops: a positive notice (or cut-off record) read only in the collector's final poll after the receiver exits also nulls the frozen totals. Only a drop the receiver never reports (killed before its next media record) cannot be seen. Never counted as an `audio_stall_*` dropout. These raw totals are informational and wired runs never gate them. On wireless, a proven catch-up counts toward `audio_loss_sources` and fails the stage, and wireless export requires zero events, frames and ms (`tools/qualification/results.py`); a v3 capture recorded before the event existed reports null |
| unrecovered audio stalls (informational) | `audio_stall_bypass` ends with any other outcome (`reopen_failed`, `stopped`), plus a bypass still open when the capture ends |
| wireless audio gate evidence (v3/v4, `events.audio_gate`) | Each counter has a proven lower bound and an uncertainty flag. See [measurement cutoff](#measurement-cutoff-versus-terminal-diagnostics). Every `media_timing` contributes `frames_trimmed`, `frames_caught_up` (positive proves at least one catch-up), `playout_overflows` and `playout_underruns`. Any record can carry the `audio_latency_ms` peak. Catch-up and underrun events carry lifetime counts. Overflow and stop discard events count individually. Each stall bypass begin counts as a dropout, and an end other than `write_returned` or `sink_reopened` counts as unrecovered. The closing reading establishes coverage for stalls and stop discards by its presence. Unstamped records, malformed values and lost telemetry add uncertainty. A missing block leaves all counters uncertain. Wired verdicts ignore this block. |
| crashes | receiver exit status (non-zero, or death before the window ends) |

A metric with no source in the current build stays `null`. The wired receiver
emits a low-rate `media_timing` event carrying `audio_scheduling_skew_ms` (peak
`RouterStats::max_completion_skew`, informational only) and `audio_latency_ms`
(peak `RouterStats::max_path_latency`:
receiver input before decode to handoff-confirmed write completion at the
routing element). Both are run-cumulative peaks (worst observed in events
admitted through the measurement cutoff), not startup-exclusive active-window
peaks. The receiver flushes a final cumulative event before router teardown,
including orderly early exits; emitted after the cutoff it is raw-log
diagnostic information only.

`media_timing` also carries the router's loss and silence accounting
(informational, never gated), summed over every sink route of the receiver's
life (`sink_reopens` counts the routes a reopen replaced): `frames_decoded`,
`frames_trimmed` (drift trims, catch-up included), `frames_caught_up` (the
catch-up part), `frames_silence` (synthesized gap frames), `frames_skipped`
(elapsed time advanced without a write: withheld credit or a playout
underrun's hole) and `frames_idle_skipped` (settled all-role idle), all in
48 kHz output frames. When the playout clock is enabled (default on both
wireless, adaptive `120–180` ms per #433 when `--audio-playout-ms` is omitted,
and wired, fixed `60` ms, owner decision 2026-11-23 / #228), `media_timing` adds
the playout buffer and
credit window fields: `playout_target_ms` (current target, configured depth before media),
`playout_target_min_ms` and `playout_target_max_ms` (adaptive media target
range across sink routes),
`playout_depth_ms` (the latest chunk's slot minus its arrival),
`playout_depth_min_ms` / `playout_depth_max_ms` (that depth's range, anchors
excluded; `null` before the first steady chunk), `playout_offset_ms` (the
depth of the least-delayed recent arrivals: how long after on-time content
audio plays, the target of `audio_write_completed`'s `playout_offset_ns` and
what the wireless video hold follows; above the depth by the phone's group
span), `playout_underruns` (a chunk up to 1 s
after its slot), `playout_anchors` (stream starts and resumes) and
`playout_resumes` (anchors more than 1 s after the slot),
`playout_reported_offset_ms` (the slewed offset the latest write reported:
the value the wireless video hold follows; it moves toward
`playout_offset_ms` by at most half the output time that passes),
`frames_padded` (drift pads, a subset of `frames_silence`), `frames_shed`
(a backlog whose offset is above min(depth + 230 ms, 350 ms) shed at 30% of
each chunk, a subset of
`frames_trimmed`), `playout_shed_residual_chunks` (chunks whose committed
offset still exceeded the shed target, including when the buffer minimum
prevented further shedding), `playout_shed_residual_peak_ms` (the largest such
remaining excess), `credit_window` (the advertised
`max_unacked`), `max_unacked_held` (the most chunks one audio channel had
accepted and not yet released for ACK: our side, normally 1 because acks go
out on receipt) and `max_arrival_burst` (the most chunks of one channel that
arrived within 10 ms of each other: the phone's side, above 1 when it uses
more than one credit at once). Lossless playout, both receivers' default
(wired #228, wireless #230), never trims, sheds or pads, so those counters stay
`0` (the shed and drift-pad fields describe the #182 drift rules); its
records add `frames_compressed` and `frames_stretched` (output frames the rate
correction made the decoded runs shorter or longer by: nothing is dropped or
inserted), `playout_overflows` (chunks cut by the 2 s emergency bound) and
`frames_overflowed` (what they lost, a subset of `frames_trimmed`, also logged
as `audio_playout_overflow` with `frames`, `frames_lifetime` and `depth_ms`),
`playout_retimes` (times everything to come was moved later because a write
blocked past its slot, each logged as `audio_playout_retime` with `shifted_ms`,
`held_ms`, `offset_ms` and `retimes_lifetime`; `held_ms` is the part the sink took
into its own stream because its clock stood still while the write blocked, so it
plays on contiguously: a pause of the sink is one retime with `held_ms` equal to
`shifted_ms`, time lost between writes has `held_ms` 0 and moves the sink's
stamps; nothing after the blocked write is lost while
the stall plus the depth before it stay within the 2 s bound, beyond which a retime
makes late audio overflow; the write itself can lose up to ~50 ms inside the sink,
which no counter shows, #232)
and `playout_retimed_ms` (their sum). A stopped stream plays out; `audio_stop_discarded` (`role`, `null`
at shutdown, and `chunks`; at shutdown also `frames`, 48 kHz output frames of all
roles, where a decoder tail alone is one chunk) reports accepted audio a stop had
to cancel, or lost to a write that failed during it, including decoder tails whose
slot passed meanwhile.
There `playout_offset_ms` and `playout_offset_ns` are the media stream's while
media plays. Each underrun also logs
`audio_playout_underrun` with `underruns_lifetime`, `late_ms` (how long after
its slot the chunk arrived) and `depth_ms` (the depth it re-anchored with),
and each anchor logs `audio_playout_anchor` with `reason` (`start` or
`resume`), `skipped_ms` (elapsed time jumped over without a write),
`depth_ms` and `anchors_lifetime`. The VideoOutlet logs
`video_hold_capped` (`requested_ms`, `cap_ms` 700 behind lossless audio, both receivers' default, or 400, `capped_frames`, counted
when a capped frame is released) when the offset it follows exceeds its hold
cap, and `video_release_late` (`late_ms`, `late_releases`, `by`: the path that
released it, `timer`, `checkpoint`, `arrival` or `service`, and
`checkpoint_gap_ms`: how long the owner thread's checkpoint had not run) when
a held frame leaves more than 20 ms after its due. Held frames are released
by the outlet's own timer thread at their due, and also at checkpoints; a
delivery error on the timer is returned by the session's next outlet call, and
`video_release_timer_error` (`reason`: `exception` or `start_failed`) records
a timer that threw or could not start. `playout_reported_offset_ms` keeps its
last value when the stream stops; only the history the video lookup uses is
cleared.

On the playout clock (default on both wired and wireless) `audio_write_completed.scheduled_ns` and
`scheduled_end_ns` are the content's arrival-clock times and the additive
`playout_offset_ns` is how much later the piece was scheduled (the content
interval never starts before the previous one ended, so after an offset
increase the end offset briefly exceeds it while content advances at half
rate), so
`presented_ns - scheduled_ns` includes the playout buffer and the A/V pairing
matches a video frame with the audio that arrived with it (with phone pacing,
wireless's default since #255, the video stamp is the time an undelayed link
would have delivered the frame, as the audio schedule already is; a delay only
one stream gets is therefore judged separately, `av_same_content`). Both receivers
hold video for the reported offset (`--video-delay-ms match`), so the
signed A/V contract is unchanged (`aa-wired-receiver` logs `wired_media_policy`
and `aa-wireless-receiver` logs `wireless_media_policy` at startup). Records on
the legacy arrival model (`--audio-playout-ms 0`) never carry the field. `av_sync_ms` is computed only
from the cross-stream consumer completion events: the video's retained common
monotonic timestamp must lie in the audio write's half-open scheduled interval.
For each pair, skew is `(video completed - video scheduled) - (audio write
completed - audio chunk scheduled start)`: the difference between the two
streams' schedule-to-completion latencies. The frame's position inside the audio
chunk is therefore not counted as skew (owner-approved 2026-10-20; previously
the raw completion delta, which added up to one chunk duration). The collector
retains the maximum absolute skew among pairs admitted through the cutoff,
regardless of their log arrival order before that cutoff. No matched pair means `null`, never a proxy
or fabricated zero. These endpoints are API completion events, not photon/speaker
observations; they do not qualify microphone input or physical output.
Until an audio chunk is routed the fields
stay absent and the collector keeps them `null` -> the run is **BLOCKED** (fail
closed, never a fabricated `0`). Device-supplied text (thermal zone names) is
JSON-escaped as data and never injected into the document.

Video endpoints preserve the v1 wire and A/V timestamp. The latter is an opaque
join key, never a send-start proxy. The reducer bounds pending/dedup tables and
rolling percentile deltas to 4096 entries, expires unmatched IPC at ten seconds,
and keeps cumulative eligible active-window frame/byte counts. Quantiles use
nearest rank over the last 4096 processed matched samples. See the runbook's **Video measurements**
section for exact endpoints, reconnect attribution, drop scope and exclusions.
The ssh stdin payload bundles the collector and reducer; no target-side module
installation is assumed. `video_telemetry` in the raw capture records retained,
unmatched and pending counts frozen at the measurement cutoff, not after cleanup.
Missing pairs are never zero-valued data.

Live qualification excludes a bounded 60-second startup grace: the requested
window begins only with active receiver video/audio progress, consumer paint/
write completions, and matched A/V pairs. Per-sample counters must keep advancing
within 10 seconds; freezes, counter resets, connection loss and sampling gaps
invalidate the run, even if both processes live. DRM connector status and the
session's `xrandr --query` are positive connection sources (either suffices;
neither means disconnected). The reporter independently verifies progress over
the entire window; startup-only evidence never qualifies. See the runbook for
endpoint limitations and the continuous-workload requirement.

Startup sequencing: `--video-socket`/`--input-socket` overrides are passed to
both the receiver and the display. With a managed display (`--display` and not
`--no-display`) the receiver is started with `--require-video-consumer` and the
display launches only once that receiver emits its `ready` event (listeners and
control infrastructure initialized, before version negotiation). The handshake
is bounded by the same absolute startup deadline measured from the monotonic
origin before launch - readiness never refreshes it. No `ready` event by that
deadline ends the run BLOCKED with the consumer unlaunched; receiver death
during the wait is an early exit. Readiness is the `ready` event alone: socket
existence, `ACTIVE` or a bare connection never substitute for it. Without a
managed display the receiver runs unchanged and no consumer gate is requested.

## Result document and provenance

The result embeds a `build` block with the verified `build_type`, the
`build_dir` it was read from, `allow_unoptimized_build`, `verified_on`
(`target`/`host`/`none`) and `non_qualifying` (the `NOT_QUALIFYING:` marker on a
run the debugging override admitted; such a run is never `PASS`).

It also embeds a `provenance` block with the source digest, build-artifact
digest, configuration digest, service definitions, dependency versions and the
target hardware state. `package_digest` is forced to `null` and
`equivalence_status` to `"provisional"`: post-package equivalence belongs to
todo 43, and the tool rejects a capture that claims otherwise. The report
validates its own output against the capture's corresponding result schema before returning.

Versions (#137): a v2 capture replays to a v2 result under the v2 contract
(A/V max <= 50 ms), never reinterpreted. Live stages write capture `/4`, whose
`av_series` (signed pairs and audio coverage) the reporter judges with the
signed A/V contract. Its `av_same_content_series` supplies pacing policy and
role offsets for the shared smoke evaluator. Its `workload` proves the moving-map workload
ran: it started, no phone command failed, the drag rate met the floor, and no
gap was over 10 s. `--media-uri` is required for every live stage. A build seen
on the target during a stage (`concurrent_builds`) BLOCKS it. See the runbook's
**Soak stages: moving-map workload and signed A/V (v3/v4)**.

## Tests

```sh
ctest --preset host-dev -R 'wired_perf|wired_drive_smoke|wireless_qa_transport' --output-on-failure
```

`cmake/WiredPerf.cmake` registers the full host perf/soak CTest suite (30+
entries), including `wired_perf_{schema,nominal,budget_fail,duration,contract,collector,media_timing,readiness}`
alongside `wired_perf_{receiver_timing,startup_repair,measurement_freeze,av_sync,display_sources,stall_dropouts,log_integrity_parser,display_disconnect,frozen,active_window,collector_frozen,display_exit_after_complete,collector_gaps,v3_av_contract,cutoff_poll,catch_up_loss,moving_map,soak_chain,host_preflight,video_pacing,audio_gate,video_setup,live_matrix}`,
`wired_perf_remote_stop_{launcher,fallback,production_budget}`,
`wired_drive_smoke_{1..4}`, `wireless_qa_transport_{1..4}`, and the suites
described below. No live hardware is required.

`wired_perf_video_measurements` adds deterministic delta/byte/count/quantile,
reordering, duplicate, reconnect, stale and capacity cases, then drives the real
receiver outlet, AF_UNIX channel and software decode helper with the 90-frame
fixture and checks all seven fields through the actual collector parser. This
is host endpoint evidence only, not the 30-minute run or two-hour soak.

`wired_perf_v2_coverage` and `wired_perf_v2_capture` cover shared evidence,
adversarial summaries, missing resources/streams, sealing, edge gaps and synthetic
long windows. Run these independently of readiness or the full suite.

`wired_perf_v2_thermal_policy` covers the current six-zone inventory, missing
thermal readings, and retirement errors for CLI selection and historical
captures and reports.

`wired_perf_build_guard` covers the qualification build guard: Debug/unset/
unreadable builds refused before anything launches, Release/RelWithDebInfo/
MinSizeRel accepted, the debug override admitted and recorded, launched binaries
tied to the build directory (in-tree, identical deployed copy, symlink escape
and foreign build refused, cross-build derivation), an override run reported
`NOT_QUALIFYING` instead of `PASS`, and the launcher's display-environment
resolution — all against real `CMakeCache.txt` fixtures and a PATH-local ssh
stand-in; no target is touched.

### Audio playback-slot diagnostics

Current receiver `audio_write_completed` events follow
[`audio-write-completed.schema.json`](audio-write-completed.schema.json).
`presented_ns` remains the real playback slot clamped to handoff completion;
null still invalidates A/V. The additive `playback_slot_absence` field is null
when a slot exists, otherwise one of:

| Reason | Meaning |
| --- | --- |
| `worker_busy` | Earlier position query is still in flight; no new query queued |
| `worker_stopped` | Query worker stopped or exited |
| `deadline_missed` | No matching answer within min(original write deadline, now + 20 ms), or budget already spent |
| `query_failed` | Sink missing or position query failed |
| `negative_position` | Position query returned a negative position |
| `invalid_pts` | PTS absent or outside the signed position domain |
| `unavailable` | Sink implementation supplies no playback endpoint |

The collector retains diagnostic counts as `playback_slot_absences` in the
capture, including unknown future reason strings. Historical events without
this field remain readable. Reasons never substitute a handoff endpoint or
change interval matching, null invalidation, or the A/V sync gates (v2 50 ms
max, or the v3/v4 signed A/V contract).

The audio route uses initial preroll at PTS zero (readiness retries use running
time once the clock settles), then requires settled PLAYING
and an identity TIME segment before admitting media. Its media epoch is
`base_steady = steady_now - (gst_clock_now - pipeline_base_time)`, with the
steady reading bracketing the clock sample; `PTS = scheduled_steady - base_steady`.
The mapping is checked before every media buffer and sampled again when the
pipeline base time or clock changes. Rebuilt routes establish a fresh mapping;
unsupported segments/states fail the route instead of guessing an epoch.
See [GStreamer's clock and segment model](https://gstreamer.freedesktop.org/documentation/application-development/advanced/clocks.html).
