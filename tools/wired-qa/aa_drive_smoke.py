#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Ten-minute moving-map drive smoke on a real phone, required before any soak (#137).

The soak workload is a near-static screen with a tone. The S24 Ultra video
freeze (#134) happened only with a moving map, so no soak stage could see it.
This smoke projects Google Maps for ten minutes on the phone named by
``--serial``/``--port``. It opens a ``geo:`` intent and pans the map over the
display's test control channel once a second, so the phone keeps encoding new
frames. It also plays the media named by ``--media-uri`` for the whole drive
(re-sending the intent when audio stops), because the signed A/V contract
requires audio across at least 90 % of the drive.

Subcommands:

``run``      Launch a Release ``aa-wired-receiver`` + ``aa-dummy-display`` pair
             on this machine, drive the workload, then analyze and write
             ``result.json`` in ``--out``. Exit 0 PASS, 1 FAIL, 2 usage,
             3 BLOCKED (a prerequisite was missing and nothing was measured,
             or the phone was not shown restored afterwards: cleanup:*).
``analyze``  Re-run the analysis on a ``run`` output directory (no phone needed).
``check``    The soak gate. ``tools/perf/aa-projection-perf.sh`` calls it before
             any live stage: the record must be a PASS from the soak's own
             phone (serial, verified on its port), for the same receiver and
             display bytes (sha256), for the stage's video setup and its
             decode/presentation configuration, for the full duration, and no
             older than ``RECORD_MAX_AGE_S``.

The pass criteria are the named constants below. The gate qualifies the
receiver's **default video offer**, whose primary profile is
``QUALIFIED_PROFILE`` (1280x720@30 H.264), which is also what the soak stages
negotiate. A smoke run with a ``--video-profiles`` override is a diagnostic
override: it is analyzed and reported normally, but never satisfies the gate.
``--video-setup`` picks another named setup (tools/perf/aa_video_setup.py), such
as ``gpu-1080p60``. Such a smoke admits only stages of the same setup, and only
when its logs show that setup's profile and display path.

``--transport wired|wireless`` (default wired) picks the session's transport
(tools/perf/aa_transport.py). Wireless launches ``aa-wireless-receiver`` for
the approved ``--phone-id``; the receiver brings the session up through the
system helper's AP and Bluetooth bootstrap when the display asks to project,
and tears it down when it stops. The criteria are the same.

* The phone stays USB-cabled in MTP+adb (never AOA): the Jetson's USB bus must
  show the phone (``--serial``) and no AOA device before, during and after the
  drive. Wireless never resets or switches USB mode (``svc usb setFunctions``).
* adb runs over USB (``adb -s SERIAL``) and the session is still proven to be
  on the helper's AP and owned by this phone: after the session is active the
  runner takes the peer of the receiver's own TCP session (it must be the only
  one and a station of the AP on ``--ap-interface``, which the operator names:
  the helper's ap.conf is root-only and never read; pass ``--ap-channel`` when
  ap.conf names a channel other than 36), reads the phone's own ``wlan*`` IPv4
  address(es) over ``adb -s SERIAL shell``, and binds only when the session
  peer is one of them; only then does it prepare the phone (wake, media, Maps)
  and start the drive clock (``drive_from_ns``: the drive is the first paint
  after it). Otherwise: BLOCKED ``adb_session_*`` / ``adb_unreachable`` /
  ``adb_phone_wlan_unreadable`` / ``adb_phone_mismatch``. The binding and
  link/power snapshots are verified again before teardown, and the media player
  is stopped and verified without switching USB mode.
* Wireless has no ``active`` line: the receiver's own ``session_state_changed``
  to ``active`` diagnostic (``--diagnostics``, bare on main, wrapped as
  ``"event":"diag"`` after #163) is the marker. A session drop is also any
  re-admission after it (a second ``wireless_admission``,
  ``wireless_admission_expired``, a new diagnostic session id, or a state of
  reconnecting/disconnected/failed).
* The record names its transport, ``phone_id`` and ``link``;
  ``check --transport`` refuses a record of another transport and, for
  wireless, of another ``--phone-id``.

Either transport BLOCKS ``projection_process_running`` while any receiver
(wired or wireless) or display is already running.
"""
from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import math
import os
import re
import secrets
import signal
import subprocess
import sys
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(TOOLS / "perf"))
import aa_av_contract as av_contract  # noqa: E402
import aa_av_same_content as av_same_content  # noqa: E402
import aa_log_integrity as integrity  # noqa: E402
import aa_moving_map as moving_map  # noqa: E402
import aa_transport as transport  # noqa: E402
import aa_video_pacing as video_pacing  # noqa: E402
import aa_video_setup as video_setup  # noqa: E402
from aa_build_guard import (  # noqa: E402
    BuildDirMismatchError, BuildGuardError, require_optimized_build, verify_launched_binaries)

SCHEMA = "aa-drive-smoke/3"

# ---- Pass criteria (#137). Do not edit to make a run pass. ------------------
DEFAULT_DURATION_S = 600
# Painted delivery is checked in consecutive WINDOW_S windows starting
# FPS_STARTUP_GRACE_S after the first painted frame, to the end of the drive.
# In each full window, unique presented frames (video_presented) matched by
# frame identity to receiver ingress (video_ingress, before any hold or pending
# queue) must be at least PAINTED_DELIVERY_MIN_RATIO of that window's ingress
# frames, and ingress rate must be at least ARRIVAL_FPS_MIN_RATIO of the
# negotiated fps so a stalled stream cannot pass vacuously (#85, owner decision
# 2026-12-06). During confirmed continuous motion, no gap between ingress frames
# may exceed CONTINUOUS_MOTION_MAX_GAP_S so a mid-phase freeze cannot pass on
# the arrival floor alone.
WINDOW_S = 10
PAINTED_DELIVERY_MIN_RATIO = 0.95
ARRIVAL_FPS_MIN_RATIO = 0.25
# Observed p99 inter-frame ingress gap during moving-map drives is ~50 ms at
# 1080p60 wired (33 ms nominal at 720p30). 1.0 s is 20x that p99 (30 frame
# periods at 720p30), leaves headroom above drag turnarounds (DRAG_STEP_S =
# 60 ms) and normal wireless/encoder jitter, matches WAITING_IDR_MAX_S, and
# fails any >= 1 s freeze (such as a 6 s silence or the 1.2 s #134 stall).
CONTINUOUS_MOTION_MAX_GAP_S = 1.0
# Minimum completed drags per second of continuous motion required to confirm
# that the map was panned throughout the phase (#85). One back-to-back drag
# takes ~(DRAG_STEPS + 2) * DRAG_STEP_S ~= 0.48 s (~2.08 Hz); reusing
# aa_moving_map.MIN_DRAG_RATE_HZ (0.25 Hz) leaves headroom for media relaunches
# while blocking drives with zero or stalled continuous-motion input.
CONTINUOUS_MOTION_MIN_DRAG_RATE_HZ = moving_map.MIN_DRAG_RATE_HZ
# Maximum gap between completed drags across the expected continuous-motion
# tail (expected start -> first drag, between drags, last drag -> scored end).
# Reusing aa_moving_map.MAX_DRAG_GAP_S (10.0 s) matches the soak continuity
# bound and leaves headroom for synchronous media relaunches (two ``am start``
# calls, ~2-6 s) inside MovingMap.step(), while still catching stalled or
# edge-concentrated stimulus (continuous mode completes ~2 drags/s, ~0.5 s gap).
CONTINUOUS_MOTION_MAX_DRAG_GAP_S = moving_map.MAX_DRAG_GAP_S
# Legacy video_profile records carry a delivery-time stamp. Allow for the
# receiver lossless video hold cap (tools/media_playout_options.hpp) plus margin.
HOLD_CAP_S = 0.7
PROFILE_CHANGE_MARGIN_S = 0.3
# Drain tail past the scored drive end so frames arriving near the end of the
# final window have at least MAX_FRAME_PAINT_LATENCY_S (1.0 s) of display
# logging to finish decoding and painting before teardown (#85).
DRAIN_ALLOWANCE_S = 1.1
# Generous per-frame arrival-to-paint bound (#85): covers the receiver's
# lossless video hold cap (kLosslessVideoHoldCap = 700 ms) plus 300 ms for IPC,
# decode and present, and matches WAITING_IDR_MAX_S / CONTINUOUS_MOTION_MAX_GAP_S
# so frames flushed after a > 1 s stall cannot rescue their arrival window.
MAX_FRAME_PAINT_LATENCY_S = 1.0
# Valid ranges for negotiated video_profile fields. Invalid or out-of-range
# values (including booleans) block rather than disabling the arrival floor.
MIN_PROFILE_FPS = 1
MAX_PROFILE_FPS = 240
MIN_PROFILE_DIMENSION = 1
MAX_PROFILE_DIMENSION = 16384
# The grace applies to the fps criterion only. The phone's encoder ramps up
# after the stream starts. In the 2026-11-16 A26 drive smoke it paused for
# 853 ms 0.1 s after the first frame. It sent 267 frames in the first 10 s and
# all 267 were received, decoded and painted (26.7 fps < 27), while windows
# 1-59 painted 29.8-30.1 fps. That pause is the phone's, not the receiver's,
# and it decides window 0 by chance (the same day's research run painted 28.4).
# waiting_idr, session drop and A/V still cover the whole run from `active`.
# Deviation from the #137 issue text; the owner may veto it.
FPS_STARTUP_GRACE_S = 10
# No waiting_idr episode (producer or consumer, first request to recovery, or
# to the end of the window when it never recovers) may last longer than this.
WAITING_IDR_MAX_S = 1.0
# Signed A/V contract: the four clauses and their limits live in
# tools/perf/aa_av_contract.py, shared with the soak stages (rationale in the
# runbook). Re-exported here because the record's criteria_constants name them.
AV_MEAN_WINDOW_S = av_contract.AV_MEAN_WINDOW_S
AV_MEAN_MAX_ABS_MS = av_contract.AV_MEAN_MAX_ABS_MS
AV_P99_ABS_MAX_MS = av_contract.AV_P99_ABS_MAX_MS
AV_COVERAGE_MIN = av_contract.AV_COVERAGE_MIN
window_means = av_contract.window_means
# The moving-map workload (drags, control channel, media keep-alive) lives in
# tools/perf/aa_moving_map.py, shared with the soak stages.
MEDIA_RELAUNCH_SILENCE_S = moving_map.MEDIA_RELAUNCH_SILENCE_S
STIMULUS_PERIOD_S = moving_map.STIMULUS_PERIOD_S
CONTINUOUS_MOTION_S = moving_map.CONTINUOUS_MOTION_S
CONTROL_WRITE_TIMEOUT_S = moving_map.CONTROL_WRITE_TIMEOUT_S
# Operational bounds, not pass criteria. There is no first-paint deadline: the
# runner waits this long before it starts the drive clock, and it restarts the
# clock at the first paint if that comes later. Its latency is reported as
# measured.startup_to_first_paint_s.
FIRST_PAINT_WAIT_S = 15.0
READY_TIMEOUT_S = 25.0
# Wireless startup budget derived in aa_transport.WIRELESS_STARTUP_BUDGET_S from:
# - tools/wireless-receiver/Runtime.hpp:228 (15 s per admission attempt)
# - tools/wireless-receiver/Runtime.hpp:35,207,242 (250 ms initial backoff, 5 s cap)
# - tools/wireless-receiver/Runtime.hpp:251 (attempt held while bootstrapping)
# - include/aa/app/HandoffEligibility.hpp:45,47 (40 s bootstrap #170 + 5 s connect)
# - src/app/WirelessLink.cpp:58,84,143-146 (10 s post-TCP negotiation before ACTIVE)
# - src/helper/BusClient.cpp:21,104,176,184 (2 x 4 helper RPCs @ 1 s)
# - Ready poll (5 s) + display probe fallback (5 s) + safety margin (12 s) = 120 s
WIRELESS_STARTUP_BUDGET_S = float(transport.WIRELESS_STARTUP_BUDGET_S)
# tools/wireless-receiver/Options.hpp (--duration-ms parsing) caps --duration-ms at 86,400,000 ms (86,400 s).
_RECEIVER_MAX_LIFETIME_S = 86_400
# The soak gate. Same bytes are checked by hash. The age bound keeps the phone,
# its Android Auto / Maps versions and the target's state close to what the
# smoke saw: the 1800+7200 s chain takes about 2.5 h, so one day is a
# same-day rule that an overnight phone app update cannot slip past.
RECORD_MAX_AGE_S = 24 * 3600
RECORD_FUTURE_SKEW_S = 300
QUALIFIED_PROFILE = video_setup.SETUPS[video_setup.DEFAULT].profile

PER_FRAME = ("video_ingress", "video_ipc_send", "video_ipc_receive", "video_decode_completed",
             "video_presented", "audio_write_completed", "input_forwarded", "media_timing",
             "ok", "status")
_DAMAGED_VIDEO_MARKERS = ('"video_ingress"', '"video_ingress_summary"', '"video_ipc_send"',
                          '"video_presented"', '"video_profile"')
PROCESS_NAMES = (*transport.RECEIVER_COMMS, "aa-dummy-displa")  # /proc comm is 15 chars
BUILD_NAMES = ("cmake", "ninja", "make", "c++", "g++", "gcc", "cc1plus", "ctest", "nvcc")


def read_jsonl_checked(path: Path) -> tuple[list[dict], int]:
    """Parse JSONL records and count malformed JSON or damaged video lines."""
    out: list[dict] = []
    malformed = 0
    if path.exists():
        for line in path.read_text(errors="replace").splitlines():
            if line.startswith("{"):
                try:
                    value = json.loads(line)
                except ValueError:
                    malformed += 1
                    continue
                if isinstance(value, dict):
                    out.append(value)
                else:
                    malformed += 1
            elif any(marker in line for marker in _DAMAGED_VIDEO_MARKERS):
                malformed += 1
    return out, malformed


def read_jsonl(path: Path) -> list[dict]:
    return read_jsonl_checked(path)[0]


# ---- Analysis ---------------------------------------------------------------

def _criterion(name: str, passed: bool | None, **detail) -> dict:
    return {"name": name, "passed": passed, **detail}


def _valid_int_range(value: object, lo: int, hi: int) -> bool:
    return type(value) is int and lo <= value <= hi


def _receiver_event_ns(event: dict) -> int | None:
    """Monotonic timestamp carried by a receiver record, if any."""
    kind = event.get("event")
    if kind in ("video_ingress", "video_ipc_send"):
        val = event.get("observed_ns")
        return val if type(val) is int and val > 0 else None
    if kind == "audio_write_completed":
        val = event.get("completed_ns")
        return val if type(val) is int and val > 0 else None
    stamp = integrity.emit_ns(event)
    if stamp is not None:
        return stamp
    if transport.diag_kind(event) == "session_state_changed":
        mono = event.get("mono_ns")
        return mono if type(mono) is int and mono > 0 else None
    return None


def _profile_effective_ns(receiver: list[dict], idx: int,
                          ingress_by_frame: dict[int, int],
                          prev_ts: int | None) -> int:
    """Estimate when a legacy ``video_profile`` record took effect.

    Older receivers logged at delivery. Prefer an explicit timestamp, then the
    earliest of the next IPC-sent frame's ingress time and the next video
    record's timestamp, falling back to the latest preceding timestamp.
    """
    ev = receiver[idx]
    for key in ("emit_ns", "observed_ns", "mono_ns"):
        val = ev.get(key)
        if type(val) is int and val > 0:
            return val
    candidates: list[int] = []
    found_ingress = False
    found_ipc = False
    for nxt in receiver[idx + 1:]:
        kind = nxt.get("event")
        if kind == "video_profile":
            break
        if not found_ingress and kind == "video_ingress":
            obs = nxt.get("observed_ns")
            if type(obs) is int and obs > 0:
                candidates.append(obs)
                found_ingress = True
        elif not found_ipc and kind == "video_ipc_send":
            fid = nxt.get("frame")
            obs = nxt.get("observed_ns")
            if type(fid) is int and fid in ingress_by_frame:
                candidates.append(ingress_by_frame[fid])
                found_ipc = True
            elif type(obs) is int and obs > 0:
                candidates.append(obs)
                found_ipc = True
        if found_ingress and found_ipc:
            break
    if candidates:
        return min(candidates)
    return prev_ts if prev_ts is not None else 0


def _window_negotiated_fps(profile_timeline: list[tuple[int, int, dict]],
                           lo: int, hi: int) -> int:
    """Strictest negotiated fps active during ``[lo, hi)``, allowing for legacy hold."""
    legacy_uncertainty_ns = int(round((HOLD_CAP_S + PROFILE_CHANGE_MARGIN_S) * 1e9))
    active_fps: list[int] = []
    last_idx = len(profile_timeline) - 1
    for i, (eff_ns, _idx, prof) in enumerate(profile_timeline):
        uncertainty_ns = 0 if "ingress_ns" in prof else legacy_uncertainty_ns
        earliest_start = None if i == 0 else eff_ns - uncertainty_ns
        latest_end = None if i == last_idx else profile_timeline[i + 1][0]
        if ((earliest_start is None or earliest_start < hi)
                and (latest_end is None or latest_end > lo)):
            active_fps.append(prof["fps"])
    return max(active_fps) if active_fps else profile_timeline[0][2]["fps"]


def idr_time(item: dict) -> int:
    """When an ``idr_*`` event happened: its source emission stamp (``emit_ns``,
    CLOCK_MONOTONIC like the runner), never when the line reached the runner
    (#90 review: a log delivered late must not move an episode out of the window).
    Unstamped lines fall back to their arrival time; analyze() fails them closed."""
    stamp = integrity.emit_ns(item["event"])
    if stamp is not None:
        return stamp
    observed = item.get("observed_ns")
    return observed if type(observed) is int else 0


IDR_OPENERS = ("idr_wait_started", "idr_requested")


def idr_records(receiver: list[dict], display: list[dict]) -> list[dict]:
    """Every ``idr_*`` record of the completed raw logs (#90 review 4).

    The verdict is built from the logs the integrity check proved complete, not
    from the runner's live sidecar (which only says when a line reached it).
    """
    return [{"event": event, "log": label}
            for label, log in (("receiver", receiver), ("display", display))
            for event in log if str(event.get("event", "")).startswith("idr_")]


def _attach_observed(stamped: list[dict], sidecar: list[dict] | None) -> None:
    """Give each raw-log IDR record the runner's arrival time of the same line."""
    pending: dict[str, list[int]] = {}
    for item in sidecar or []:
        if type(item.get("observed_ns")) is int and isinstance(item.get("event"), dict):
            pending.setdefault(json.dumps(item["event"], sort_keys=True), []).append(item["observed_ns"])
    for item in stamped:
        times = pending.get(json.dumps(item["event"], sort_keys=True))
        if times:
            item["observed_ns"] = times.pop(0)


def waiting_idr_episodes(stamped: list[dict], end_ns: int, run_start_ns: int | None) -> list[dict]:
    """Episodes from the ``idr_*`` lines, timed at emission (see idr_time).

    An episode opens at a source's first ``idr_wait_started`` (the wait
    transition itself, logged even when every request fails) or
    ``idr_requested``, and closes at its
    ``idr_recovered``. The binary's own ``latency_ms`` starts at the wait
    itself, which can precede the first successful request, so a recovery
    starts at the earlier of that request and (recovery - latency_ms). When
    latency_ms is absent, negative, nonfinite or not a number, the start cannot
    be established and is taken as ``run_start_ns`` (``active``), even with a
    logged request: fail closed. A recovery without a logged request still
    counts (the display emits one even when every request failed). An episode
    still open at ``end_ns`` runs from its first request to ``end_ns``. Every
    episode is intersected with [run_start_ns, end_ns]; without a known
    ``run_start_ns`` its length is infinite.
    """
    episodes, open_at = [], {}

    def add(source: str, start: int, stop: int, recovered: bool) -> None:
        if run_start_ns is None:
            seconds = math.inf
        else:
            seconds = max(0, min(stop, end_ns) - max(start, run_start_ns)) / 1e9
        episodes.append({"source": source, "start_ns": start, "duration_s": seconds,
                         "recovered": recovered})

    for item in sorted(stamped, key=idr_time):
        event, t = item["event"], idr_time(item)
        source = event.get("source", "unknown")
        if event.get("event") in IDR_OPENERS and t <= end_ns:
            open_at.setdefault(source, t)
        elif event.get("event") == "idr_recovered":
            requested = open_at.pop(source, None)
            latency = event.get("latency_ms")
            if _finite_number(latency) and latency >= 0:
                by_latency = t - int(latency * 10**6)
                start = by_latency if requested is None else min(requested, by_latency)
            else:
                start = run_start_ns if run_start_ns is not None else t
            add(source, start, t, True)
    for source, start in open_at.items():
        add(source, start, end_ns, False)
    return episodes


def startup_keyframe_wait_s(receiver: list[dict], end_ns: int) -> float | None:
    """Time from the first video start to the first producer keyframe delivery."""
    start = next((e for e in receiver if e.get("event") == "video_start"), None)
    if start is None:
        # On older receivers the wait opener also marked a normal video start.
        start = next((e for e in receiver if e.get("event") == "idr_wait_started"
                      and e.get("source") == "producer" and e.get("reason") == "video_start"), None)
    start_ns = integrity.emit_ns(start) if start is not None else None
    if start_ns is None:
        return None
    recovered_ns = min((t for e in receiver if e.get("event") == "idr_recovered"
                        and e.get("source") == "producer"
                        and (t := integrity.emit_ns(e)) is not None and start_ns <= t <= end_ns),
                       default=None)
    return (recovered_ns - start_ns) / 1e9 if recovered_ns is not None else None


def _valid_audio(audio: list[dict]) -> tuple[list[dict], int]:
    """Audio slots with a usable playback endpoint, by schedule; and the count of the rest."""
    valid, invalid = [], 0
    for slot in audio:
        if all(type(slot.get(k)) is int for k in ("scheduled_ns", "scheduled_end_ns", "presented_ns")) \
                and slot["scheduled_end_ns"] > slot["scheduled_ns"]:
            valid.append(slot)
        else:
            invalid += 1
    valid.sort(key=lambda slot: slot["scheduled_ns"])
    return valid, invalid


def av_pairs(presented: list[dict], valid_audio: list[dict]) -> list[tuple[int, float]]:
    """(paint completion ns, signed skew ms) for each frame whose schedule lies in a slot.

    A frame pairs with the audio slot whose half-open scheduled interval holds
    the frame's scheduled time; skew is video delay minus audio delay.
    """
    starts = [slot["scheduled_ns"] for slot in valid_audio]
    out = []
    for frame in presented:
        j = bisect.bisect_right(starts, frame["scheduled_ns"]) - 1
        if j >= 0 and frame["scheduled_ns"] < valid_audio[j]["scheduled_end_ns"]:
            slot = valid_audio[j]
            out.append((frame["completed_ns"],
                        ((frame["completed_ns"] - frame["scheduled_ns"])
                         - (slot["presented_ns"] - slot["scheduled_ns"])) / 1e6))
    return out


def analyze(receiver: list[dict], display: list[dict], sidecar: list[dict] | None, run: dict, *,
            malformed_receiver_lines: int = 0, malformed_display_lines: int = 0) -> dict:
    """Evaluate the #137 criteria (and, phone-paced, the same-content A/V one) over one run. ``run`` is the runner's record.

    Every time comes from the records' own source stamps (#90 review 4): the
    drive is anchored at the ``active`` record's ``emit_ns`` and IDR episodes at
    theirs, so a late-delivered ``active`` or IDR line cannot move or hide an
    episode. ``sidecar`` is the runner's ``idr-events.jsonl`` (None when it is
    missing); a missing or inconsistent sidecar is BLOCKED, never PASS.
    """
    duration_s = run["duration_s"]
    wireless = run.get("transport") == "wireless"
    stamped = idr_records(receiver, display)
    if wireless:
        # A wireless receiver from before #266 did not stamp emit_ns: the IDR lines
        # of such a run are timed by the runner's sidecar (observed_ns).
        _attach_observed(stamped, sidecar)
    if wireless:
        # #158: no `active` line; the receiver's session_state_changed -> active
        # diagnostic is the marker, timed by its own source stamp.
        active_record = next((e for e in receiver if transport.diag_kind(e) == "session_state_changed"
                              and e.get("to_state") == "active"), None)
        active_ns = None
        if active_record is not None:
            active_ns = integrity.emit_ns(active_record)
            mono = active_record.get("mono_ns")
            if active_ns is None and type(mono) is int and mono > 0:
                active_ns = mono
    else:
        active_record = next((e for e in receiver if e.get("event") == "active"), None)
        active_ns = integrity.emit_ns(active_record) if active_record is not None else None
    anchor_issue = None
    if active_ns is None:
        anchor_issue = "active_unstamped" if active_record is not None else "active_missing"
        active_ns = run.get("active_ns")  # provisional only: every anchored criterion is BLOCKED
    criteria: list[dict] = []
    paints: list[dict] = []
    presented_at: dict[int, int] = {}
    malformed_paints = 0
    for e in display:
        if e.get("event") == "video_presented":
            completed_ns = e.get("completed_ns")
            frame_id = e.get("frame")
            if (type(completed_ns) is int and completed_ns > 0
                    and type(frame_id) is int and frame_id >= 0):
                paints.append(e)
                prev = presented_at.get(frame_id)
                if prev is None or completed_ns < prev:
                    presented_at[frame_id] = completed_ns
            else:
                malformed_paints += 1
    paints.sort(key=lambda e: e["completed_ns"])

    ingress_events: list[tuple[int, int]] = []
    ingress_by_frame: dict[int, int] = {}
    seen_ingress_frames: set[int] = set()
    malformed_ingress = 0
    malformed_arrivals = 0
    ingress_summaries: list[int] = []
    malformed_ingress_summary = 0
    has_ipc_send = False
    profile_entries: list[tuple[int, dict, int | None]] = []
    prev_video_ts: int | None = None
    prev_any_ts: int | None = None
    for idx, e in enumerate(receiver):
        kind = e.get("event")
        if kind == "video_profile":
            profile_entries.append((idx, e, prev_video_ts if prev_video_ts is not None else prev_any_ts))
        elif kind == "video_ingress":
            frame_id = e.get("frame")
            observed_ns = e.get("observed_ns")
            if (type(frame_id) is int and frame_id >= 0
                    and type(observed_ns) is int and observed_ns > 0
                    and frame_id not in seen_ingress_frames):
                seen_ingress_frames.add(frame_id)
                ingress_by_frame[frame_id] = observed_ns
                ingress_events.append((observed_ns, frame_id))
                prev_video_ts = observed_ns
            else:
                malformed_ingress += 1
        elif kind == "video_ipc_send":
            has_ipc_send = True
            observed_ns = e.get("observed_ns")
            frame_id = e.get("frame")
            frame_ok = "frame" not in e or (type(frame_id) is int and frame_id >= 0)
            if not (type(observed_ns) is int and observed_ns > 0 and frame_ok):
                malformed_arrivals += 1
            else:
                prev_video_ts = observed_ns
        elif kind == "video_ingress_summary":
            frames_total = e.get("frames")
            if type(frames_total) is int and frames_total >= 0:
                ingress_summaries.append(frames_total)
            else:
                malformed_ingress_summary += 1
        ts = _receiver_event_ns(e)
        if ts is not None:
            prev_any_ts = ts
    ingress_events.sort()
    ingress_times = [t for t, _ in ingress_events]

    profile_issue: str | None = None
    profile_timeline: list[tuple[int, int, dict]] = []
    for idx, prof, prev_ts in profile_entries:
        fps_val = prof.get("fps")
        width_val = prof.get("width")
        height_val = prof.get("height")
        ingress_ns = prof.get("ingress_ns")
        if (_valid_int_range(fps_val, MIN_PROFILE_FPS, MAX_PROFILE_FPS)
                and _valid_int_range(width_val, MIN_PROFILE_DIMENSION, MAX_PROFILE_DIMENSION)
                and _valid_int_range(height_val, MIN_PROFILE_DIMENSION, MAX_PROFILE_DIMENSION)
                and ("ingress_ns" not in prof or (type(ingress_ns) is int and ingress_ns > 0))):
            eff_ns = (ingress_ns if ingress_ns is not None
                      else _profile_effective_ns(receiver, idx, ingress_by_frame, prev_ts))
            profile_timeline.append((eff_ns, idx, prof))
        else:
            profile_issue = "video_profile_malformed"
    profile_timeline.sort(key=lambda item: (item[0], item[1]))
    profile = profile_entries[-1][1] if profile_entries else None
    negotiated_fps: int | None = (
        profile_timeline[-1][2]["fps"]
        if profile_timeline and profile_issue is None else None
    )

    # Log integrity is assessed up front so window scoring can bound worst-case
    # receiver media loss and reconcile parsed ingress records against the
    # session-end summary counter.
    rec = integrity.assess_receiver(receiver)
    disp = integrity.assess_display(display)
    media_lost_count: int | None = None
    if rec["complete"]:
        complete_ev = next((e for e in receiver if e.get("event") == "log_complete"), None)
        if complete_ev is not None:
            media_lost_count = complete_ev["media_rate_limited"] + complete_ev["media_backpressure"]

    ingress_summary_frames = ingress_summaries[-1] if len(ingress_summaries) == 1 else None
    ingress_integrity_issue: str | None = None
    if (malformed_receiver_lines > 0 or malformed_ingress > 0
            or malformed_arrivals > 0 or malformed_ingress_summary > 0):
        ingress_integrity_issue = "receiver_log_malformed"
    elif malformed_display_lines > 0 or malformed_paints > 0:
        ingress_integrity_issue = "display_log_malformed"
    elif not ingress_summaries:
        if ingress_events or paints or has_ipc_send:
            ingress_integrity_issue = "ingress_summary_missing"
    elif len(ingress_summaries) != 1:
        ingress_integrity_issue = "ingress_summary_malformed"
    else:
        delta = ingress_summaries[0] - len(ingress_events)
        if delta != 0 and (media_lost_count is None or delta < 0 or delta > media_lost_count):
            ingress_integrity_issue = "ingress_count_mismatch"

    # Wireless prepares the phone after `active` (adb reaches it only over the
    # AP): the drive starts at the first paint after that preparation.
    from_ns = run.get("drive_from_ns") or active_ns
    first = next((e["completed_ns"] for e in paints if from_ns and e["completed_ns"] >= from_ns),
                 None)
    # The drive is [first paint, first paint + duration]; the other criteria
    # also cover the startup from `active` before it.
    start_ns = first
    end_ns = start_ns + int(duration_s * 1e9) if start_ns else None
    stopped_ns = run.get("window_end_ns")

    # 1. Painted delivery per window (arrival-relative), after the startup grace (#85).
    windows: list[float] = []
    arrival_windows: list[float] = []
    delivery_ratios: list[float | None] = []
    confirmed_delivery_fail = False
    cm_max_gap_s: float | None = None
    phase = run.get("continuous_motion_phase")
    phase_valid = (
        isinstance(phase, dict)
        and type(phase.get("start_ns")) is int
        and type(phase.get("end_ns")) is int
        and phase["end_ns"] > phase["start_ns"]
        and type(phase.get("drags")) is int
        and phase["drags"] >= 0
    )
    if start_ns and negotiated_fps is not None:
        width = WINDOW_S * 10**9
        grace = FPS_STARTUP_GRACE_S * 10**9
        limit = min(end_ns, stopped_ns or end_ns)
        max_paint_latency_ns = int(MAX_FRAME_PAINT_LATENCY_S * 1e9)
        display_end_candidates: list[int] = []
        if run.get("display_alive_at_end") and type(stopped_ns) is int and stopped_ns > 0:
            display_end_candidates.append(stopped_ns)
        if paints:
            display_end_candidates.append(paints[-1]["completed_ns"])
        for item in stamped:
            if item["log"] == "display":
                t = idr_time(item)
                if t > 0:
                    display_end_candidates.append(t)
        display_log_end_ns: int | None = max(display_end_candidates) if display_end_candidates else None
        expected = int((duration_s - FPS_STARTUP_GRACE_S) // WINDOW_S)
        if expected <= 0:
            # Short diagnostic runs have no full scored window after startup grace,
            # so continuous-motion evidence is not required here; they are already
            # explicitly unscored (BLOCKED) by the zero-window rule.
            arrival_floor = ARRIVAL_FPS_MIN_RATIO * negotiated_fps
            criteria.append(_criterion(
                "painted_fps_per_window", None,
                reason="no_scored_windows",
                delivery_min_ratio=PAINTED_DELIVERY_MIN_RATIO,
                arrival_floor_fps=arrival_floor,
                continuous_motion_max_gap_limit_s=CONTINUOUS_MOTION_MAX_GAP_S,
                continuous_motion_max_gap_s=None,
                negotiated_fps=negotiated_fps,
                startup_grace_s=FPS_STARTUP_GRACE_S,
                windows=0, expected_windows=0,
                min_delivery_ratio=None,
                min_arrival_fps=None,
                min_fps=None,
                failing_windows=[]))
        else:
            exp_cm_start, exp_cm_end = moving_map.continuous_motion_bounds_ns(start_ns, duration_s)
            exp_lo = max(exp_cm_start, start_ns + grace)
            exp_hi = min(exp_cm_end, end_ns)
            exp_cm_scored_s = max(0.0, (exp_hi - exp_lo) / 1e9)
            cm_required = exp_cm_scored_s > 0.0
            cm_min_drags = (
                max(1, int(math.ceil(exp_cm_scored_s * CONTINUOUS_MOTION_MIN_DRAG_RATE_HZ)))
                if cm_required else 0
            )
            cm_gap_lo = exp_lo
            cm_gap_hi = min(exp_hi, limit)
            cm_evidence_issue: str | None = None
            cm_confirmed = False
            cm_max_drag_gap_s: float | None = None
            if cm_required:
                if not phase_valid:
                    cm_evidence_issue = "continuous_motion_missing"
                else:
                    cm_start = max(phase["start_ns"], start_ns + grace)
                    cm_end = min(phase["end_ns"], limit)
                    overlap_s = max(0.0, (min(cm_end, min(exp_cm_end, limit)) - max(cm_start, exp_lo)) / 1e9)
                    if overlap_s < 0.9 * exp_cm_scored_s:
                        cm_evidence_issue = "continuous_motion_incomplete"
                    elif phase["drags"] < cm_min_drags:
                        cm_evidence_issue = "continuous_motion_insufficient_drags"
                    else:
                        cm_max_drag_gap_s = (
                            moving_map.max_drag_gap_s(phase.get("drag_ns"), cm_gap_lo, cm_gap_hi)
                            if cm_gap_hi > cm_gap_lo else None
                        )
                        if cm_max_drag_gap_s is None:
                            cm_evidence_issue = "continuous_motion_drag_timestamps_missing"
                        elif cm_max_drag_gap_s > CONTINUOUS_MOTION_MAX_DRAG_GAP_S:
                            cm_evidence_issue = "continuous_motion_drag_gap"
                        else:
                            cm_confirmed = True
            # Once continuous-motion evidence is accepted, enforce the max-gap
            # bound across the FULL expected tail (exp_lo..scored end), never
            # only the recorded sub-span, so a freeze in an unrecorded edge
            # cannot slip through.
            cm_over_gaps: list[tuple[int, int, float]] = []
            if cm_confirmed and cm_gap_hi > cm_gap_lo:
                g0 = bisect.bisect_right(ingress_times, cm_gap_lo)
                g1 = bisect.bisect_left(ingress_times, cm_gap_hi)
                cm_points = [cm_gap_lo, *ingress_times[g0:g1], cm_gap_hi]
                cm_gaps = [(a, b, (b - a) / 1e9)
                           for a, b in zip(cm_points, cm_points[1:])]
                cm_max_gap_s = max(g for _, _, g in cm_gaps)
                cm_over_gaps = [(a, b, g) for a, b, g in cm_gaps
                                if g > CONTINUOUS_MOTION_MAX_GAP_S]
            cm_gap_ok = len(cm_over_gaps) == 0
            failing = []
            window_fps_list: list[int] = []
            drain_incomplete = False
            drain_unknown_total = 0
            for k in range(max(0, int((limit - start_ns - grace) // width))):
                lo = start_ns + grace + k * width
                hi = lo + width
                window_fps = _window_negotiated_fps(profile_timeline, lo, hi)
                window_fps_list.append(window_fps)
                window_arrival_floor = ARRIVAL_FPS_MIN_RATIO * window_fps
                i0 = bisect.bisect_left(ingress_times, lo)
                i1 = bisect.bisect_left(ingress_times, hi)
                window_ingress = ingress_events[i0:i1]
                arrival_count = len(window_ingress)
                paint_count = 0
                drain_unknown_count = 0
                for obs_ns, fid in window_ingress:
                    completed_ns = presented_at.get(fid)
                    if completed_ns is not None:
                        if 0 <= (completed_ns - obs_ns) <= max_paint_latency_ns:
                            paint_count += 1
                    elif display_log_end_ns is None or (obs_ns + max_paint_latency_ns) > display_log_end_ns:
                        drain_unknown_count += 1
                painted_fps = paint_count / WINDOW_S
                arrival_fps = arrival_count / WINDOW_S
                ratio = round(paint_count / arrival_count, 4) if arrival_count > 0 else None
                windows.append(painted_fps)
                arrival_windows.append(arrival_fps)
                delivery_ratios.append(ratio)
                arrival_ok = arrival_fps >= window_arrival_floor
                delivery_ok = (arrival_count > 0
                               and (paint_count / arrival_count) >= PAINTED_DELIVERY_MIN_RATIO)
                delivery_best_case = (
                    (paint_count + drain_unknown_count) / arrival_count
                    if arrival_count > 0 else 0.0
                )
                delivery_drain_uncertain = (
                    arrival_count > 0
                    and not delivery_ok
                    and drain_unknown_count > 0
                    and delivery_best_case >= PAINTED_DELIVERY_MIN_RATIO
                )
                delivery_confirmed_fail = (
                    arrival_count > 0
                    and not delivery_ok
                    and not delivery_drain_uncertain
                )
                if delivery_drain_uncertain:
                    drain_incomplete = True
                    drain_unknown_total += drain_unknown_count
                if delivery_confirmed_fail and media_lost_count is not None:
                    best_case = ((paint_count + drain_unknown_count + media_lost_count)
                                 / (arrival_count + media_lost_count))
                    if best_case < PAINTED_DELIVERY_MIN_RATIO:
                        confirmed_delivery_fail = True
                window_over_gaps = [g for a, b, g in cm_over_gaps if a < hi and b > lo]
                gap_ok = not window_over_gaps
                if not arrival_ok or delivery_confirmed_fail or not gap_ok:
                    reason = ("arrival_below_floor" if not arrival_ok
                              else "delivery_below_ratio" if delivery_confirmed_fail
                              else "continuous_motion_gap")
                    entry: dict = {
                        "window": k,
                        "start_offset_s": FPS_STARTUP_GRACE_S + k * WINDOW_S,
                        "painted_fps": painted_fps,
                        "arrival_fps": arrival_fps,
                        "arrival_floor_fps": window_arrival_floor,
                        "delivery_ratio": ratio,
                        "reason": reason,
                    }
                    if window_over_gaps:
                        entry["max_ingress_gap_s"] = round(max(window_over_gaps), 4)
                    failing.append(entry)
            summary_fps = max(window_fps_list) if window_fps_list else negotiated_fps
            arrival_floor = ARRIVAL_FPS_MIN_RATIO * summary_fps
            valid_ratios = [r for r in delivery_ratios if r is not None]
            windows_failed = bool(failing) or len(windows) != expected or not cm_gap_ok
            if windows_failed:
                fps_passed: bool | None = False
                fps_reason: str | None = None
            elif drain_incomplete:
                fps_passed = None
                fps_reason = "display_drain_incomplete"
            elif cm_evidence_issue is not None:
                fps_passed = None
                fps_reason = cm_evidence_issue
            else:
                fps_passed = True
                fps_reason = None
            criteria.append(_criterion(
                "painted_fps_per_window",
                fps_passed,
                **({"reason": fps_reason} if fps_reason is not None else {}),
                **({"drain_unknown_frames": drain_unknown_total} if drain_incomplete else {}),
                delivery_min_ratio=PAINTED_DELIVERY_MIN_RATIO,
                arrival_floor_fps=arrival_floor,
                continuous_motion_max_gap_limit_s=CONTINUOUS_MOTION_MAX_GAP_S,
                continuous_motion_max_gap_s=(round(cm_max_gap_s, 4)
                                             if cm_max_gap_s is not None else None),
                continuous_motion_max_drag_gap_limit_s=CONTINUOUS_MOTION_MAX_DRAG_GAP_S,
                continuous_motion_max_drag_gap_s=(round(cm_max_drag_gap_s, 4)
                                                  if cm_max_drag_gap_s is not None else None),
                continuous_motion_drags=(phase["drags"] if phase_valid else None),
                continuous_motion_min_drags=cm_min_drags,
                negotiated_fps=summary_fps,
                startup_grace_s=FPS_STARTUP_GRACE_S,
                windows=len(windows), expected_windows=expected,
                min_delivery_ratio=min(valid_ratios) if valid_ratios else None,
                min_arrival_fps=min(arrival_windows) if arrival_windows else None,
                min_fps=min(windows) if windows else None,
                failing_windows=failing[:20]))
    elif profile_issue is not None:
        criteria.append(_criterion(
            "painted_fps_per_window", None,
            reason=profile_issue,
            delivery_min_ratio=PAINTED_DELIVERY_MIN_RATIO,
            continuous_motion_max_gap_limit_s=CONTINUOUS_MOTION_MAX_GAP_S,
            startup_grace_s=FPS_STARTUP_GRACE_S))
    else:
        criteria.append(_criterion(
            "painted_fps_per_window", False,
            reason="no negotiated video_profile" if profile is None
            else "no painted frame after active"))

    # 2. waiting_idr episodes.
    cutoff = end_ns or stopped_ns or 0
    episodes = waiting_idr_episodes(stamped, cutoff, active_ns) if cutoff else []
    long = [e for e in episodes if e["duration_s"] > WAITING_IDR_MAX_S]
    criteria.append(_criterion("waiting_idr_max", not long and bool(cutoff),
                               max_s=WAITING_IDR_MAX_S, episodes=len(episodes),
                               longest_s=max((e["duration_s"] for e in episodes), default=0.0),
                               over_limit=long[:20]))

    # 3. Session drop: both processes alive at the end of the window, it ran
    # its full length, and the receiver never left the connected session inside it.
    # A wireless re-admission is a drop too: the link went away and came back.
    drop_states = ("disconnected", "reconnecting", "failed") if wireless else ("disconnected",)
    states = [e for e in receiver if transport.diag_kind(e) == "session_state_changed"
              and isinstance(e.get("mono_ns"), int)]
    dropped = [e for e in states if e.get("to_state") in drop_states and cutoff and e["mono_ns"] < cutoff]
    if wireless and active_ns and cutoff:
        first_active = next((e for e in states if e.get("to_state") == "active"), None)
        dropped += [e for e in states if first_active
                    and e.get("session") != first_active.get("session")
                    and active_ns <= e["mono_ns"] < cutoff and e not in dropped]
        # Untimed admissions and run["active_ns"] are observed by the same logger.
        # A buffered startup admission can be read after active was emitted.
        active_observed_ns = run.get("active_ns")
        admission_floor_ns = (max(active_ns, active_observed_ns)
                              if type(active_observed_ns) is int else active_ns)
        dropped += [x["event"] for x in sidecar or [] if x.get("event", {}).get("event") in WIRELESS_STAMPED
                    and type(x.get("observed_ns")) is int and admission_floor_ns < x["observed_ns"] < cutoff]
    terminal = [e for e in receiver + display if e.get("event") == "terminal_error"]
    full = bool(end_ns and stopped_ns and stopped_ns >= end_ns)
    survived = bool(run.get("receiver_alive_at_end") and run.get("display_alive_at_end"))
    criteria.append(_criterion("no_session_drop", full and survived and not dropped and not terminal,
                               full_window=full, processes_survived=survived,
                               disconnects=len(dropped), terminal_errors=terminal[:5]))

    # 4. Signed A/V contract (tools/perf/aa_av_contract.py, shared with the soak).
    window_paints = [e for e in paints if active_ns and active_ns <= e["completed_ns"] <= cutoff
                     and isinstance(e.get("scheduled_ns"), int)]
    audio = [e for e in receiver if e.get("event") == "audio_write_completed"]
    valid_audio, invalid_audio = _valid_audio(audio)
    pairs = av_pairs(window_paints, valid_audio)
    av = av_contract.evaluate(pairs,
                              [(slot["scheduled_ns"], slot["scheduled_end_ns"]) for slot in valid_audio],
                              start_ns, end_ns, max_clause="drive_episode")
    criteria.append(_criterion("av_signed_contract", av.pop("passed"), limits=av_contract.DRIVE_LIMITS,
                               invalid_audio_slots=invalid_audio, **av))

    # 5. Same-content A/V (tools/perf/aa_av_same_content.py): what those pairs
    # cannot see, a delay of one stream only. Only phone pacing reports it.
    same_applies = av_same_content.phone_pacing(receiver)
    same_taint = None
    if same_applies:
        samples, nulls, unusable = av_same_content.offsets(receiver, start_ns=start_ns, cutoff_ns=end_ns)
        same = av_same_content.evaluate(pairs, samples, start_ns, end_ns)
        if same["passed"] is True and unusable:
            same.update(passed=None, reason="role_offset_unusable")
        if same["passed"] is None:
            same_taint = same["reason"]  # inconclusive is never a pass
        criteria.append(_criterion("av_same_content", same.pop("passed"), limits=av_same_content.LIMITS,
                                   offsets=len(samples) - nulls, null_offsets=nulls, unusable_offsets=unusable, **same))
    else:
        criteria.append(_criterion("av_same_content", None, applicable=False,
                                   reason=av_same_content.NOT_APPLICABLE))

    # #90 review: a record that was lost (or a log never proven complete) can
    # fake or hide a result. A criterion whose inputs may be incomplete is
    # tainted in the direction(s) the loss could move it; a confirmed failure
    # (one no lost record could have produced) stays FAIL, anything a loss could
    # have decided is BLOCKED, never PASS.
    receiver_state = not rec["complete"] or rec["state_lost"]
    receiver_media = not rec["complete"] or rec["media_lost"]
    display_lost = not disp["complete"]
    # Wireless IDR lines may be timed by the sidecar instead (#158); a line with
    # neither time is unstamped on either transport.
    unstamped = [x["event"].get("event") for x in stamped if integrity.emit_ns(x["event"]) is None
                 and not (wireless and type(x.get("observed_ns")) is int)]
    sidecar_issue = None
    if sidecar is None:
        sidecar_issue = "idr_sidecar_missing"
    else:
        raw = {json.dumps(x["event"], sort_keys=True) for x in stamped}
        if any(json.dumps(x.get("event"), sort_keys=True) not in raw for x in sidecar
               if str((x.get("event") or {}).get("event", "")).startswith("idr_")):
            sidecar_issue = "idr_sidecar_mismatch"  # the runner saw an IDR line the log lacks
    by_name = {c["name"]: c for c in criteria}
    tainted: dict[str, str] = {}
    fps = by_name["painted_fps_per_window"]
    # Damaged or unreconciled receiver/display ingress logs always block the fps
    # criterion so corrupted logs can never turn a failure into a PASS.
    # Otherwise, lost receiver media can hide delivery failures or fabricate
    # arrival-floor/gap failures; only a delivery failure proven even under
    # worst-case media_lost_count survives as FAIL when display is complete.
    if ingress_integrity_issue is not None:
        tainted["painted_fps_per_window"] = ingress_integrity_issue
    elif profile_issue is not None:
        tainted["painted_fps_per_window"] = profile_issue
    elif fps["passed"] is None:
        tainted["painted_fps_per_window"] = fps.get("reason") or "no_scored_windows"
    elif fps["passed"] is True and receiver_media:
        tainted["painted_fps_per_window"] = "media_telemetry_lost"
    elif fps["passed"] is False:
        if display_lost:
            tainted["painted_fps_per_window"] = "display_log_incomplete"
        elif profile is None and receiver_state:
            tainted["painted_fps_per_window"] = "receiver_state_log_lost"
        elif receiver_media and not confirmed_delivery_fail:
            tainted["painted_fps_per_window"] = "media_telemetry_lost"
    # A lost request or recovery can open or close an episode: either way. A
    # missing sidecar only removes the runner's own copy: with complete,
    # stamped logs a confirmed episode stays FAIL (#90 review 5). A mismatch
    # means the log lacks an IDR record the runner saw, which could close an
    # episode early, so it taints a failure too.
    sidecar_taint = sidecar_issue
    if sidecar_issue == "idr_sidecar_missing" and by_name["waiting_idr_max"]["passed"] is False:
        sidecar_taint = None
    if receiver_state or display_lost or unstamped or sidecar_taint:
        tainted["waiting_idr_max"] = ("idr_events_unstamped" if unstamped else
                                      sidecar_taint if sidecar_taint else
                                      "display_log_incomplete" if display_lost else "receiver_state_log_lost")
    # An observed disconnect or terminal error is confirmed; absence is not.
    drop = by_name["no_session_drop"]
    if drop["passed"] is not False and receiver_state:
        tainted["no_session_drop"] = "receiver_state_log_lost"
    elif drop["passed"] is not False and wireless and sidecar is None:
        # Wireless re-admission evidence lives only in the sidecar.
        tainted["no_session_drop"] = "idr_sidecar_missing"
    # Pairing a subset of slots or frames can move the signed contract either way.
    if receiver_media or display_lost:
        tainted["av_signed_contract"] = "media_telemetry_lost" if receiver_media else "display_log_incomplete"
    av_crit = by_name["av_signed_contract"]
    if "av_signed_contract" not in tainted and av_crit["passed"] is False:
        # A drive too short for one full 5 s window after the startup grace
        # has nothing to score the window mean on: that is unscored, not a
        # violation. Every other clause that did fail stays a FAIL.
        av_clauses = av_crit.get("clauses") or {}
        unscored = av_crit.get("worst_window_mean_ms") is None
        # With no pair at all after the grace, p99 has nothing to score either.
        no_scored_pairs = av_crit.get("scored_pairs") == 0
        exempt = {"window_mean", "p99_abs"} if no_scored_pairs else {"window_mean"}
        if unscored and all(ok for name, ok in av_clauses.items() if name not in exempt):
            tainted["av_signed_contract"] = "no_scored_windows"
    if same_applies:
        if receiver_media or display_lost:
            same_taint = "media_telemetry_lost" if receiver_media else "display_log_incomplete"
    elif wireless and receiver_state:
        same_taint = "receiver_state_log_lost"  # the policy that says it applies may be what was lost
    if same_taint:
        tainted["av_same_content"] = same_taint
    if anchor_issue:
        # Without the source-stamped activation the window itself is unknown.
        for name in ("painted_fps_per_window", "waiting_idr_max", "av_signed_contract"):
            tainted[name] = anchor_issue
        if same_applies:
            tainted["av_same_content"] = anchor_issue
    confirmed_fail = [c["name"] for c in criteria if c["passed"] is False and c["name"] not in tainted]
    blocked_on = None
    if confirmed_fail:
        verdict = "FAIL"
    elif tainted:
        verdict = "BLOCKED"
        blocked_on = ",".join(f"{name}:{why}" for name, why in sorted(tainted.items()))
    else:
        verdict = "PASS"
    failure = None
    # PASS needs both receiver and display to exit 0 (#163 review, #174). A
    # nonzero exit or a latched stdout logger error (sink failure,
    # pending_lossless overflow) is a confirmed process failure that no lost
    # record could have produced or excused, so it is FAIL even where log loss
    # left criteria BLOCKED. A missing or null exit code only means the run
    # cannot show a clean end: it never passes (FAIL), but it does not override
    # a BLOCKED verdict.
    receiver_exit = run.get("receiver_exit")
    display_exit = run.get("display_exit")
    confirmed_process_failure = False
    if type(receiver_exit) is not int or receiver_exit != 0:
        failure = f"receiver_exit_{'missing' if receiver_exit is None else receiver_exit}"
        confirmed_process_failure = type(receiver_exit) is int
    elif run.get("logger_error"):
        failure = run["logger_error"]
        confirmed_process_failure = True
    if not confirmed_process_failure and (type(display_exit) is not int or display_exit != 0):
        display_confirmed = type(display_exit) is int
        if failure is None or display_confirmed:
            failure = f"display_exit_{'missing' if display_exit is None else display_exit}"
            confirmed_process_failure = display_confirmed
    if failure and (verdict == "PASS" or (verdict == "BLOCKED" and confirmed_process_failure)):
        verdict = "FAIL"
        blocked_on = None
    for c in criteria:
        if c["name"] in tainted:
            c["inconclusive"] = tainted[c["name"]]
    drive_stop = min(cutoff, stopped_ns or cutoff) if cutoff else None
    seconds = (drive_stop - start_ns) / 1e9 if start_ns and drive_stop else None
    arrival_fps_total = (
        (bisect.bisect_left(ingress_times, drive_stop + 1) - bisect.bisect_left(ingress_times, start_ns)) / seconds
        if seconds and start_ns and drive_stop else None
    )
    continuous_motion_arrival_fps = None
    continuous_motion_duration_s = None
    if (isinstance(phase, dict)
            and type(phase.get("start_ns")) is int
            and type(phase.get("end_ns")) is int
            and phase["end_ns"] > phase["start_ns"]):
        p_start = phase["start_ns"]
        p_end = min(phase["end_ns"], stopped_ns or phase["end_ns"])
        if p_end > p_start:
            continuous_motion_duration_s = (p_end - p_start) / 1e9
            p_count = bisect.bisect_left(ingress_times, p_end) - bisect.bisect_left(ingress_times, p_start)
            continuous_motion_arrival_fps = p_count / continuous_motion_duration_s
    return {
        "verdict": verdict,
        "display_exit": display_exit if type(display_exit) is int else None,
        **({"blocked_on": blocked_on} if blocked_on else {}),
        **({"failure": failure} if failure else {}),
        "log_integrity": {"receiver": rec, "display": disp, "idr_unstamped": len(unstamped),
                          "idr_sidecar": sidecar_issue or "consistent",
                          "active_anchor": anchor_issue or "emit_ns",
                          "video_ingress": {
                              "parsed": len(ingress_events),
                              "summary": ingress_summary_frames,
                              "malformed_receiver_lines": malformed_receiver_lines,
                              "malformed_display_lines": malformed_display_lines,
                              "malformed_ingress": malformed_ingress,
                              "malformed_arrivals": malformed_arrivals,
                              "malformed_paints": malformed_paints,
                              "issue": ingress_integrity_issue or "consistent",
                          }},
        "criteria": criteria,
        "negotiated_profile": profile and {k: profile.get(k) for k in ("width", "height", "fps", "codec")},
        "measured": {
            "window_seconds": seconds,
            "startup_to_first_paint_s": (first - active_ns) / 1e9 if first and active_ns else None,
            "startup_keyframe_wait_s": startup_keyframe_wait_s(receiver, cutoff),
            "painted_fps": (sum(1 for e in window_paints if e["completed_ns"] >= start_ns) / seconds
                            if seconds else None),
            "painted_fps_windows": windows,
            "arrival_fps": arrival_fps_total,
            "arrival_fps_windows": arrival_windows,
            "delivery_ratio_windows": delivery_ratios,
            "continuous_motion_arrival_fps": continuous_motion_arrival_fps,
            "continuous_motion_duration_s": continuous_motion_duration_s,
            "continuous_motion_max_ingress_gap_s": cm_max_gap_s,
            "idr_event_counts": {name: sum(1 for x in stamped if x["event"].get("event") == name)
                                 for name in ("idr_wait_started", "idr_requested", "idr_escalated",
                                              "idr_recovered", "idr_transition_failed")},
            "video_dropped": [e for e in receiver if e.get("event") == "video_dropped"][-10:],
        },
    }


def analyze_dir(out: Path) -> dict:
    run = json.loads((out / "run.json").read_text())
    if "logger_error" not in run and (out / "receiver.log").is_file():
        for line in (out / "receiver.log").read_text(errors="replace").splitlines():
            if line.startswith("stdout_log errno="):
                run = {**run, "logger_error": line.strip()}
                break
    sidecar = out / "idr-events.jsonl"
    receiver_events, malformed_receiver_lines = read_jsonl_checked(out / "receiver.log")
    display_events, malformed_display_lines = read_jsonl_checked(out / "display.log")
    result = analyze(receiver_events, display_events,
                     read_jsonl(sidecar) if sidecar.is_file() else None, run,
                     malformed_receiver_lines=malformed_receiver_lines,
                     malformed_display_lines=malformed_display_lines)
    evidence = video_setup.Evidence()
    for event in (*receiver_events, *display_events):
        evidence.observe(event)
    setup_name = run.get("video_setup", video_setup.DEFAULT)
    result["video_setup"] = evidence.record(setup_name)
    if setup_name != video_setup.DEFAULT and result["verdict"] == "PASS":
        gap = video_setup.gap(result["video_setup"], setup_name)
        if gap is not None:  # the drive measured something else
            result.update(verdict="BLOCKED", blocked_on="video_setup_" + gap)
    # Report-only pacing evidence (#283): never alters verdict or criteria.
    pacing_enabled = run.get("video_pacing_enabled")
    if isinstance(pacing_enabled, bool):
        result["instrumentation"] = {"video_pacing": pacing_enabled}
    if pacing_enabled is False:
        result["video_pacing"] = {"available": False, "reason": "disabled"}
    elif pacing_enabled is True:
        logs = run.get("video_pacing_logs")
        not_before = run.get("video_pacing_not_before_ns")
        rec_name = logs.get("receiver") if isinstance(logs, dict) else None
        disp_name = logs.get("display") if isinstance(logs, dict) else None
        if (isinstance(rec_name, str) and isinstance(disp_name, str)
                and rec_name and disp_name
                and Path(rec_name).name == rec_name and Path(disp_name).name == disp_name):
            result["video_pacing"] = video_pacing.summarize_files(
                out / rec_name, out / disp_name,
                not_before_ns=not_before if type(not_before) is int else None)
        else:
            result["video_pacing"] = {"available": False, "reason": "pacing_log_paths_missing"}
    else:
        result["video_pacing"] = video_pacing.summarize_files(
            out / video_pacing.RECEIVER_LOG_NAME, out / video_pacing.DISPLAY_LOG_NAME)
    return result


# ---- Soak gate --------------------------------------------------------------

DIGEST = re.compile(r"[0-9a-f]{64}")
SERIAL = re.compile(r"[A-Za-z0-9._:-]+")
# Harness-only options (sockets, port, store, lifetime, the test control
# channel). Anything else on a command line is configuration: decoder,
# presentation, video profiles, IDR strategy, audio sink, screen geometry...
HARNESS_FLAGS = {
    "receiver": {"--port": 1, "--store": 1, "--require-video-consumer": 0, "--video-socket": 1,
                 "--input-socket": 1, "--duration-ms": 1,
                 # aa-wireless-receiver: the store directory, the approved phone and
                 # the redacted diagnostics the run needs for its active marker.
                 "--store-dir": 1, "--phone-id": 1, "--diagnostics": 0,
                 # The AP channel the helper's ap.conf names: a link parameter of
                 # the target, not a decode/presentation configuration.
                 "--ap-channel": 1},
    "display": {"--test-only-autostart": 0, "--test-only-control-stdin": 0, "--video-socket": 1,
                "--input-socket": 1},
}
DEFAULT_CONFIGURATION = {"receiver_flags": [], "display_flags": [], "receiver_decoder": "default",
                         "display_decoder": "default", "presentation": "default"}


def setup_configuration(setup: video_setup.VideoSetup) -> dict:
    """The ``configuration()`` a smoke of ``setup`` records."""
    return {**DEFAULT_CONFIGURATION, "receiver_flags": setup.receiver_flags,
            "display_flags": setup.display_flags}


def configuration(receiver_cmd: list[str], display_cmd: list[str]) -> dict:
    """The decode/presentation-relevant configuration of the two launched commands."""
    flags: dict[str, list[str]] = {}
    for role, command in (("receiver", receiver_cmd), ("display", display_cmd)):
        harness, rest, i = HARNESS_FLAGS[role], [], 1
        while i < len(command):
            if command[i] in harness:
                i += 1 + harness[command[i]]
            else:
                rest.append(command[i])
                i += 1
        flags[role] = rest

    def value(args: list[str], *names: str) -> str:
        for i, arg in enumerate(args):
            if arg in names:
                return args[i + 1] if i + 1 < len(args) else ""
        return "default"
    return {"receiver_flags": flags["receiver"], "display_flags": flags["display"],
            "receiver_decoder": value(flags["receiver"], "--decoder"),
            "display_decoder": value(flags["display"], "--decoder", "--decoder-backend"),
            "presentation": value(flags["display"], "--presentation")}


def _finite_number(value: object) -> bool:
    return (isinstance(value, (int, float)) and not isinstance(value, bool)
            and math.isfinite(value))


def _reject_constant(name: str):
    raise ValueError(f"non-standard JSON constant {name}")


def load_record(text: str) -> dict | None:
    """Strict JSON: NaN/Infinity are refused, and the result must be an object."""
    value = json.loads(text, parse_constant=_reject_constant)
    return value if isinstance(value, dict) else None


def max_wireless_startup_budget(duration_s: float = DEFAULT_DURATION_S) -> float:
    """Largest wireless startup wait that fits inside the receiver's --duration-ms cap."""
    return _RECEIVER_MAX_LIFETIME_S - (
        2.0 * duration_s + READY_TIMEOUT_S + FIRST_PAINT_WAIT_S + 30.0
    )


def startup_budget(transport_name: str, override_s: float | None = None, *,
                   duration_s: float = DEFAULT_DURATION_S) -> float:
    """Active-marker wait budget: wired stays 25 s; wireless uses its derived floor or extension."""
    if transport_name == "wireless":
        if not _finite_number(duration_s) or duration_s <= 0:
            raise ValueError("--duration must be finite and positive")
        max_budget = max_wireless_startup_budget(duration_s)
        if max_budget < WIRELESS_STARTUP_BUDGET_S:
            raise ValueError(
                f"--duration {duration_s:g} s leaves only {max_budget:g} s under the "
                f"{_RECEIVER_MAX_LIFETIME_S} s receiver lifetime (< {WIRELESS_STARTUP_BUDGET_S:g} s floor)"
            )
        if override_s is None:
            return WIRELESS_STARTUP_BUDGET_S
        if (not _finite_number(override_s) or override_s < WIRELESS_STARTUP_BUDGET_S
                or override_s > max_budget):
            raise ValueError(
                f"--startup-timeout-seconds for wireless must be in "
                f"[{WIRELESS_STARTUP_BUDGET_S:g}, {max_budget:g}] s for --duration {duration_s:g} s"
            )
        return float(override_s)
    if override_s is not None:
        raise ValueError("--startup-timeout-seconds is only supported for --transport wireless")
    return READY_TIMEOUT_S


def check_record(record: dict | None, *, receiver_sha256: str, display_sha256: str,
                 phone_serial: str, now: datetime,
                 transport_name: str = transport.DEFAULT_TRANSPORT,
                 phone_id: int | None = None,
                 ap_channel: int | None = None,
                 ap_interface: str | None = None,
                 setup_name: str = video_setup.DEFAULT) -> tuple[str | None, str]:
    """Return (blocked reason, detail); reason None means the soak may start.

    Both launched binaries must have been hashed (64 lowercase hex digits) and
    both must match the smoke's. The smoke must come from the soak's own phone
    (``phone_serial``, verified on the soak's port by the launcher; empty when
    it could not be) and must have run the decode/presentation configuration of
    ``setup_name``, the video setup the soak stage runs. Every field the gate
    uses must be present and well typed; anything missing fails closed.
    """
    setup = video_setup.SETUPS[setup_name]
    if not isinstance(record, dict) or record.get("schema") != SCHEMA:
        return "drive_smoke_missing", f"no {SCHEMA} result document"
    for role, digest in (("receiver", receiver_sha256), ("display", display_sha256)):
        if not isinstance(digest, str) or not DIGEST.fullmatch(digest):
            return "drive_smoke_hash_failed", (f"the launched {role} could not be hashed "
                                               f"(or none is configured)")
    binaries = record.get("binaries")
    duration = record.get("duration_s")
    finished_text = record.get("finished_utc")
    if (not isinstance(record.get("verdict"), str) or not isinstance(binaries, dict)
            or not all(isinstance(binaries.get(r), dict)
                       and isinstance(binaries[r].get("sha256"), str)
                       and DIGEST.fullmatch(binaries[r]["sha256"]) for r in ("receiver", "display"))
            or not _finite_number(duration) or not isinstance(finished_text, str)
            or "video_profiles" not in record
            or not (record["video_profiles"] is None or isinstance(record["video_profiles"], str))
            or not isinstance(record.get("phone_serial"), str)
            or not SERIAL.fullmatch(record["phone_serial"])
            or not isinstance(record.get("configuration"), dict)
            or set(record["configuration"]) != set(DEFAULT_CONFIGURATION)):
        return "drive_smoke_malformed", "the result lacks a well-typed verdict, binaries, " \
            "duration_s, finished_utc, video_profiles, phone_serial or configuration"
    if transport.record_transport(record) != transport_name:
        # A wired smoke never qualifies a wireless soak, nor the reverse.
        return "drive_smoke_transport_mismatch", (
            f"the smoke ran over {transport.record_transport(record) or 'an unknown transport'!s}, "
            f"the soak is {transport_name}")
    if transport_name == "wireless":
        # The approved wireless phone the soak projects must be the smoke's.
        recorded = record.get("phone_id")
        if type(recorded) is not int or recorded <= 0:
            return "drive_smoke_malformed", "a wireless smoke must record its phone_id"
        if type(phone_id) is not int or recorded != phone_id:
            return "drive_smoke_phone_mismatch", "the smoke projected a different approved phone id"
        recorded_iface = record.get("ap_interface")
        if not transport.valid_interface(recorded_iface):
            return "drive_smoke_malformed", "a wireless smoke must record its ap_interface"
        if not transport.valid_interface(ap_interface) or recorded_iface != ap_interface:
            return "drive_smoke_ap_interface_mismatch", (
                f"the smoke ran on AP interface {recorded_iface!r}, stage uses {ap_interface!r}"
            )
        recorded_channel = record.get("ap_channel")
        if type(recorded_channel) is not int or recorded_channel not in transport.AP_CHANNELS:
            return "drive_smoke_malformed", "a wireless smoke must record its ap_channel"
        expected_channel = transport.DEFAULT_AP_CHANNEL if ap_channel is None else ap_channel
        if (type(expected_channel) is not int or expected_channel not in transport.AP_CHANNELS
                or recorded_channel != expected_channel):
            return "drive_smoke_ap_channel_mismatch", (
                f"the smoke ran on AP channel {recorded_channel}, stage uses {expected_channel}"
            )
        # A wireless PASS counts only with its link evidence: adb bound to the
        # admitted phone, and this host's USB bus readable and clean (phone present,
        # no AOA device) before, throughout the drive, and after the drive.
        gap = transport.link_gap(record.get("link"), window_seconds=duration)
        if gap is not None:
            return "drive_smoke_link_unproven", f"the wireless smoke's link record: {gap}"
    if record["verdict"] != "PASS":
        return "drive_smoke_not_passed", f"verdict {record['verdict']!r}"
    display_exit = record.get("display_exit")
    if type(display_exit) is not int:
        return "drive_smoke_display_exit_missing", "the smoke result lacks integer display_exit evidence"
    if display_exit != 0:
        return "drive_smoke_not_passed", f"display_exit {display_exit}"
    for role, digest in (("receiver", receiver_sha256), ("display", display_sha256)):
        if binaries[role]["sha256"] != digest:
            return "drive_smoke_build_mismatch", f"{role} sha256 differs from the smoke's"
    if not isinstance(phone_serial, str) or not SERIAL.fullmatch(phone_serial):
        return "drive_smoke_phone_unverified", "the soak's phone serial is not verified on its port"
    if record["phone_serial"] != phone_serial:
        return "drive_smoke_phone_mismatch", "the smoke ran on a different phone than the soak's"
    if record["configuration"] != setup_configuration(setup):
        return "drive_smoke_configuration", ("the smoke's decode/presentation configuration is not "
                                             f"the soak's ({setup.name})")
    instrumentation = record.get("instrumentation")
    if instrumentation is not None:
        if (not isinstance(instrumentation, dict)
                or set(instrumentation) != {"video_pacing"}
                or not isinstance(instrumentation.get("video_pacing"), bool)):
            return "drive_smoke_malformed", 'instrumentation must be {"video_pacing": bool}'
        if instrumentation["video_pacing"]:
            return "drive_smoke_instrumented", (
                "the smoke ran with --video-pacing instrumentation; default soak admission "
                "requires an uninstrumented smoke")
    elif (isinstance(record.get("video_pacing"), dict)
          and record["video_pacing"].get("available") is True):
        return "drive_smoke_instrumented", (
            "the smoke recorded active video_pacing instrumentation; default soak admission "
            "requires an uninstrumented smoke")
    if record["video_profiles"] != setup.offer:
        return "drive_smoke_profile", f"the smoke's video offer is not the soak's ({setup.name})"
    if setup.name != video_setup.DEFAULT:
        missing = video_setup.gap(record.get("video_setup"), setup.name)
        if missing is not None:
            return "drive_smoke_video_setup_unproven", (
                f"the smoke's logs do not prove its {setup.name} {missing}")
    if duration < DEFAULT_DURATION_S:
        return "drive_smoke_short", f"duration {duration} s < {DEFAULT_DURATION_S} s"
    try:
        finished = datetime.fromisoformat(finished_text)
    except ValueError:
        return "drive_smoke_malformed", "finished_utc is not an ISO-8601 time"
    if finished.tzinfo is None:
        return "drive_smoke_malformed", "finished_utc has no time zone"
    age = (now - finished).total_seconds()
    if age > RECORD_MAX_AGE_S or age < -RECORD_FUTURE_SKEW_S:
        return "drive_smoke_stale", f"finished {age / 3600:.1f} h ago (limit {RECORD_MAX_AGE_S // 3600} h)"
    return None, f"PASS {age / 3600:.1f} h ago on the same phone and receiver/display bytes"


def _check_cli(args) -> int:
    malformed = False
    try:
        record = load_record(Path(args.record).read_text())
    except OSError:
        record = None
    except ValueError:  # not strict JSON (including NaN/Infinity)
        record, malformed = None, True
    # --now exists only for deterministic tests and offline review. The soak
    # launcher never passes it, so live freshness uses the real clock.
    now = datetime.fromisoformat(args.now) if args.now else datetime.now(timezone.utc)
    if now.tzinfo is None:
        now = now.replace(tzinfo=timezone.utc)
    reason, detail = check_record(record, receiver_sha256=args.receiver_sha256,
                                  display_sha256=args.display_sha256,
                                  phone_serial=args.phone_serial, now=now,
                                  transport_name=args.transport, phone_id=args.phone_id,
                                  ap_channel=args.ap_channel, ap_interface=args.ap_interface,
                                  setup_name=args.video_setup)
    if malformed:
        reason, detail = "drive_smoke_malformed", "the result is not strict JSON"
    if reason:
        print(reason)
        print(f"BLOCKED: {reason}: {detail}; run tools/wired-qa/aa_drive_smoke.py run "
              f"on this build first (docs/qualification/wired-perf-runbook.md)", file=sys.stderr)
        return 3
    print(f"drive smoke: {detail}", file=sys.stderr)
    return 0


# ---- Live runner ------------------------------------------------------------

def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def _comms() -> list[str]:
    out = []
    for path in Path("/proc").glob("[0-9]*/comm"):
        try:
            out.append(path.read_text().strip())
        except OSError:
            pass
    return out


class Logger(threading.Thread):
    """Copy one process's output to its log; stamp idr lines and note milestones."""

    def __init__(self, stream, log: Path, stamped, lock, name: str):
        super().__init__(daemon=True)
        self.stream, self.log, self.stamped, self.lock, self.label = stream, log, stamped, lock, name
        self.seen: dict[str, int] = {}
        self.logger_error: str | None = None

    def run(self) -> None:
        with self.log.open("w") as out:
            for line in self.stream:
                now = time.monotonic_ns()
                out.write(line)
                if not line.startswith("{"):
                    if self.logger_error is None and line.startswith("stdout_log errno="):
                        self.logger_error = line.strip()
                    continue
                if line.startswith('{"event":"audio_write_completed"'):
                    self.seen["last_audio"] = now  # media keep-alive (MEDIA_RELAUNCH_SILENCE_S)
                if any(f'{{"event":"{n}"' in line for n in PER_FRAME) and not (
                        "first_paint" not in self.seen and '{"event":"video_presented"' in line):
                    continue  # per-frame lines are analyzed from the log afterwards
                try:
                    event = json.loads(line)
                except ValueError:
                    continue
                name = event.get("event", "")
                if name == "video_presented":
                    self.seen.setdefault("first_paint", event.get("completed_ns", now))
                    continue
                if (transport.diag_kind(event) == "session_state_changed"
                        and event.get("to_state") == "active"):
                    # The wireless receiver's active marker (it logs no "active" line).
                    self.seen.setdefault("diag_active", now)
                if name:
                    self.seen.setdefault(name, now)
                if name.startswith("idr_") or name in WIRELESS_STAMPED:
                    with self.lock:
                        self.stamped.write(json.dumps({"observed_ns": now, "log": self.label,
                                                       "event": event}) + "\n")
                        self.stamped.flush()


# Untimed wireless receiver lines the runner stamps (session re-admission evidence).
WIRELESS_STAMPED = ("wireless_admission", "wireless_admission_expired")
ADB_BIND_TIMEOUT_S = 20.0
HOST_USB_PERIOD_S = 10.0


def _adb(serial: str, *args: str) -> subprocess.CompletedProcess:
    """``adb -s SERIAL`` bounded at 20 s; a timeout or missing adb is a failed result."""
    return moving_map.adb_runner(serial)(*args)


_DEFAULT_ADB = _adb


STOP_SIGNALS = (signal.SIGTERM, signal.SIGINT)


class StopFlag:
    """SIGTERM/SIGINT handler that only records the first signal; it never raises.

    The runner polls it at every wait point and unwinds through its normal
    control flow, so a signal can never skip registering a child or interrupt
    cleanup: a second signal just finds the flag already set.
    """

    def __init__(self) -> None:
        self.signum: int | None = None

    def __call__(self, signum: int, _frame) -> None:
        if self.signum is None:
            self.signum = signum

    def __bool__(self) -> bool:
        return self.signum is not None

    def sleep(self, seconds: float) -> bool:
        """Sleep in short steps; False as soon as a stop is requested."""
        deadline = time.monotonic() + seconds
        while not self:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return True
            time.sleep(min(0.1, remaining))
        return False


def _stop(process) -> None:
    """Stop a child started with start_new_session: its whole process group."""
    if process is None:
        return
    for sig, wait in ((signal.SIGTERM, 8), (signal.SIGKILL, 5)):
        try:
            os.killpg(process.pid, sig)
        except (ProcessLookupError, PermissionError):
            pass
        try:
            process.wait(timeout=wait)
        except subprocess.TimeoutExpired:
            continue
        if sig == signal.SIGTERM:
            try:  # the leader is gone; take any member it left behind too
                os.killpg(process.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
        return


def _spawn(children: list, command: list[str], **kwargs) -> subprocess.Popen:
    """Start a child in its own session and register it for cleanup at once."""
    process = subprocess.Popen(command, start_new_session=True, **kwargs)
    children.append(process)
    return process


def _send_control(fd: int, data: bytes, stop: StopFlag,
                  timeout: float = CONTROL_WRITE_TIMEOUT_S) -> str:
    """aa_moving_map.send_control with this runner's stop flag."""
    return moving_map.send_control(fd, data, lambda: bool(stop), timeout)


def _wait(predicate, timeout: float, stop: StopFlag, *alive) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and not stop:
        if predicate():
            return True
        if any(p.poll() is not None for p in alive):
            return False
        time.sleep(0.1)
    return predicate() and not stop


def _blocked(out: Path, base: dict, reason: str) -> int:
    base.update(verdict="BLOCKED", blocked_on=reason, finished_utc=datetime.now(timezone.utc).isoformat())
    (out / "result.json").write_text(json.dumps(base, indent=2) + "\n")
    print(f"BLOCKED: {reason}", file=sys.stderr)
    return 3


def _run_cli(args) -> int:
    if not moving_map.media_package(args.media_component):
        # The cleanup must be able to stop and verify the player (#137).
        print("usage error: --media-component PKG/ACTIVITY is required, so the media player "
              "can be stopped and verified after the drive", file=sys.stderr)
        return 2
    out = Path(args.out)
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    receiver_bin, display_bin = Path(args.receiver), Path(args.display)
    wireless = args.transport == "wireless"
    # The wireless receiver needs an absolute --store-dir.
    store = Path(args.store).absolute() if wireless else Path(args.store)
    setup = video_setup.SETUPS[getattr(args, "video_setup", video_setup.DEFAULT)]
    offer = args.video_profiles or setup.offer
    base: dict = {"schema": SCHEMA, "transport": args.transport, "duration_s": args.duration,
                  "port": None if wireless else args.port,
                  "video_profiles": offer, "criteria_constants": {
                      "window_s": WINDOW_S,
                      "painted_delivery_min_ratio": PAINTED_DELIVERY_MIN_RATIO,
                      "arrival_fps_min_ratio": ARRIVAL_FPS_MIN_RATIO,
                      "continuous_motion_max_gap_s": CONTINUOUS_MOTION_MAX_GAP_S,
                      "continuous_motion_min_drag_rate_hz": CONTINUOUS_MOTION_MIN_DRAG_RATE_HZ,
                      "continuous_motion_max_drag_gap_s": CONTINUOUS_MOTION_MAX_DRAG_GAP_S,
                      "profile_change_hold_cap_s": HOLD_CAP_S,
                      "profile_change_margin_s": PROFILE_CHANGE_MARGIN_S,
                      "drain_allowance_s": DRAIN_ALLOWANCE_S,
                      "max_frame_paint_latency_s": MAX_FRAME_PAINT_LATENCY_S,
                      "fps_startup_grace_s": FPS_STARTUP_GRACE_S,
                      "waiting_idr_max_s": WAITING_IDR_MAX_S,
                      "av_mean_window_s": AV_MEAN_WINDOW_S, "av_mean_max_abs_ms": AV_MEAN_MAX_ABS_MS,
                      "av_p99_abs_max_ms": AV_P99_ABS_MAX_MS,
                      "av_startup_grace_s": av_contract.AV_STARTUP_GRACE_S,
                      "av_excursion_ms": av_contract.AV_EXCURSION_MS,
                      "av_episode_gap_s": av_contract.AV_EPISODE_GAP_S,
                      "av_episode_max_pairs": av_contract.AV_EPISODE_MAX_PAIRS,
                      "av_max_episodes": av_contract.AV_MAX_EPISODES,
                      "av_hard_cap_ms": av_contract.AV_HARD_CAP_MS,
                      "av_coverage_min": AV_COVERAGE_MIN},
                  "qualified_profile": setup.profile if args.video_profiles is None else None}
    if wireless:
        base["phone_id"] = args.phone_id
        base["ap_interface"] = args.ap_interface
        base["ap_channel"] = (
            args.ap_channel if args.ap_channel is not None else transport.DEFAULT_AP_CHANNEL
        )
    try:
        build_type = require_optimized_build(args.build_dir)
        verify_launched_binaries(args.build_dir, {"receiver": str(receiver_bin),
                                                  "display": str(display_bin)})
    except BuildGuardError as error:
        print(f"error: unoptimized_build: {error}", file=sys.stderr)
        return _blocked(out, base, "unoptimized_build")
    except BuildDirMismatchError as error:
        print(f"error: build_dir_mismatch: {error}", file=sys.stderr)
        return _blocked(out, base, "build_dir_mismatch")
    base["build"] = {"build_dir": str(args.build_dir), "build_type": build_type}
    base["binaries"] = {"receiver": {"path": str(receiver_bin), "sha256": sha256(receiver_bin)},
                        "display": {"path": str(display_bin), "sha256": sha256(display_bin)}}
    if any(name in BUILD_NAMES for name in _comms()):
        return _blocked(out, base, "build_running")
    if any(name in PROCESS_NAMES for name in _comms()):
        return _blocked(out, base, "projection_process_running")
    if wireless:
        # Wireless runs with the phone USB-cabled in non-AOA mode, verified
        # from this host's own USB bus (sysfs) before, during and after.
        base["link"] = {"phone_usb_cabled": True, "adb_bound": False, "adb_bound_after": False,
                        "before": None, "after": None,
                        "phone_power": {"before": None, "after": None},
                        "host_usb": {"before": transport.host_usb_evidence(args.serial),
                                     "during": [], "after": None}}
        refusal = transport.host_usb_refusal(base["link"]["host_usb"]["before"])
        if refusal:
            base["phone_serial"] = args.serial
            return _blocked(out, base, refusal)
    else:
        devices = subprocess.run(["adb", "devices", "-l"], capture_output=True, text=True,
                                 timeout=20).stdout
        line = next((entry for entry in devices.splitlines() if entry.split()[:1] == [args.serial]), "")
        if " device " not in f" {line} " or f"usb:{args.port}" not in line.split():
            return _blocked(out, base, "phone_absent_on_port")
        base["phone_model"] = _adb(args.serial, "shell", "getprop", "ro.product.model").stdout.strip()
    # The soak gate binds to this phone. The record is a local file and must not
    # be committed or exported (runbook, Privacy). Wireless: the cabled adb serial,
    # whose wlan IPv4 must match the receiver's AP session peer before preparation.
    base["phone_serial"] = args.serial
    store_before = sha256(store) if store.exists() else None

    env = os.environ.copy()
    uid = os.getuid()
    env.setdefault("XDG_RUNTIME_DIR", f"/run/user/{uid}")
    env.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path=/run/user/{uid}/bus")
    if args.display_env:
        display, _, xauth = args.display_env.partition(",")
        env["DISPLAY"] = display
        if xauth:
            env["XAUTHORITY"] = xauth
    socket = f"{env['XDG_RUNTIME_DIR']}/aa-drive-smoke-{os.getpid()}"
    diagnostic = ["--video-profiles", args.video_profiles] if args.video_profiles else []
    receiver_video = diagnostic or setup.receiver_flags
    display_video = diagnostic or setup.display_flags
    active_timeout = startup_budget(
        args.transport, getattr(args, "startup_timeout_seconds", None), duration_s=args.duration
    )
    lifetime_ms = str(int((2 * args.duration + READY_TIMEOUT_S + active_timeout
                           + FIRST_PAINT_WAIT_S + 30) * 1000))
    if wireless:
        # The receiver acquires the helper's AP and bootstraps the phone over
        # Bluetooth when the display asks to project; it releases both on stop.
        receiver_cmd = [str(receiver_bin), "--store-dir", str(store.parent),
                        "--phone-id", str(args.phone_id), "--diagnostics",
                        *(["--ap-channel", str(args.ap_channel)] if args.ap_channel else []),
                        "--video-socket", socket + ".video", "--input-socket", socket + ".input",
                        *receiver_video, "--duration-ms", lifetime_ms]
    else:
        receiver_cmd = [str(receiver_bin), "--port", args.port, "--store", str(store),
                        "--require-video-consumer", "--video-socket", socket + ".video",
                        "--input-socket", socket + ".input", *receiver_video,
                        "--duration-ms", lifetime_ms]
    display_cmd = [str(display_bin), "--test-only-autostart", "--test-only-control-stdin",
                   "--video-socket", socket + ".video", "--input-socket", socket + ".input",
                   *display_video]
    base["configuration"] = configuration(receiver_cmd, display_cmd)
    pacing_enabled = bool(getattr(args, "video_pacing", False))
    base["instrumentation"] = {"video_pacing": pacing_enabled}
    run = {"duration_s": args.duration, "transport": args.transport, "video_setup": setup.name,
           "startup_budget_s": active_timeout,
           "receiver_command": receiver_cmd, "display_command": display_cmd,
           "started_utc": datetime.now(timezone.utc).isoformat(), "media_relaunches": 0,
           "video_pacing_enabled": pacing_enabled}
    lock = threading.Lock()
    loggers: list[Logger] = []
    children: list[subprocess.Popen] = []
    stop = StopFlag()
    previous = {sig: signal.signal(sig, stop) for sig in STOP_SIGNALS}
    stamped = (out / "idr-events.jsonl").open("w")
    rec_pacing_path: Path | None = None
    disp_pacing_path: Path | None = None
    if pacing_enabled:
        for _ in range(8):
            cand_rec, cand_disp = video_pacing.fresh_log_paths(
                out, f"{os.getpid()}-{secrets.token_hex(6)}")
            if not os.path.lexists(cand_rec) and not os.path.lexists(cand_disp):
                rec_pacing_path, disp_pacing_path = cand_rec, cand_disp
                break
        if rec_pacing_path is not None and disp_pacing_path is not None:
            run["video_pacing_logs"] = {"receiver": rec_pacing_path.name,
                                        "display": disp_pacing_path.name}
            run["video_pacing_not_before_ns"] = os.fstat(stamped.fileno()).st_mtime_ns

    # Both transports talk to the phone over USB `adb -s SERIAL`. In wireless
    # mode no workload command is sent until the AP session peer is proven to
    # match this phone's wlan IPv4 address.
    workload: moving_map.MovingMap | None = None

    def phone_adb(*a: str) -> subprocess.CompletedProcess:
        if _adb is _DEFAULT_ADB:
            cancel = lambda: bool(stop) and (workload is None or not workload.is_closed)
            return moving_map.adb_runner(args.serial, cancel=cancel)(*a)
        return _adb(args.serial, *a)

    workload = moving_map.MovingMap(phone_adb, media_uri=args.media_uri,
                                    media_type=args.media_type,
                                    media_component=args.media_component, geo_uri=args.geo_uri,
                                    usb_reset=not wireless)
    usb_sampler: transport.HostUsbSampler | None = None

    def bind_phone(receiver: subprocess.Popen) -> bool:
        """Wireless: prove the receiver's AP session peer belongs to this cabled phone."""
        interface = args.ap_interface
        deadline, reason = time.monotonic() + ADB_BIND_TIMEOUT_S, "adb_unreachable"
        bind_adb = transport.deadline_adb(args.serial, deadline, cancel=lambda: bool(stop))
        while not stop and time.monotonic() < deadline:
            if receiver.poll() is not None:
                # A receiver crash is a product failure, not an adb harness block.
                run["failure"] = "receiver exited before adb was bound"
                return False
            matched, reason = transport.verify_bound_session(
                receiver.pid, interface, bind_adb, deadline=deadline)
            if matched:
                base["link"]["adb_bound"] = True
                base["link"]["before"] = transport.link_snapshot(phone_adb)
                base["link"]["phone_power"]["before"] = transport.phone_power_snapshot(phone_adb)
                base["phone_model"] = phone_adb("shell", "getprop", "ro.product.model").stdout.strip()
                return True
            stop.sleep(min(1.0, deadline - time.monotonic()))
        run["adb_failure"] = reason
        return False

    def drive() -> None:
        nonlocal usb_sampler
        if not wireless and (not workload.prepare_phone(stop.sleep, stopped=lambda: bool(stop)) or stop):
            return
        if wireless:
            usb_sampler = transport.HostUsbSampler(args.serial, period_s=HOST_USB_PERIOD_S)
            usb_sampler.start()
            run["usb_sampler_origin_ns"] = usb_sampler.origin_ns
        receiver_env = dict(env)
        receiver_env.pop("AA_RECEIVER_PACING_LOG", None)
        receiver_env.pop("AA_DISPLAY_PACING_LOG", None)
        display_env = dict(env)
        display_env.pop("AA_RECEIVER_PACING_LOG", None)
        display_env.pop("AA_DISPLAY_PACING_LOG", None)
        if pacing_enabled and rec_pacing_path is not None and disp_pacing_path is not None:
            receiver_env["AA_RECEIVER_PACING_LOG"] = str(rec_pacing_path)
            display_env["AA_DISPLAY_PACING_LOG"] = str(disp_pacing_path)
        receiver = _spawn(children, receiver_cmd, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, env=receiver_env, text=True)
        loggers.append(Logger(receiver.stdout, out / "receiver.log", stamped, lock, "receiver"))
        loggers[-1].start()
        rx = loggers[0].seen
        if not _wait(lambda: "ready" in rx, READY_TIMEOUT_S, stop, receiver):
            run["failure"] = "receiver not ready"
            return
        display = _spawn(children, display_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, env=display_env, text=True)
        control = display.stdin.fileno()
        os.set_blocking(control, False)  # writes go through aa_moving_map.send_control only
        loggers.append(Logger(display.stdout, out / "display.log", stamped, lock, "display"))
        loggers[-1].start()
        dx = loggers[1].seen
        marker = "diag_active" if wireless else "active"
        # Wired keeps READY_TIMEOUT_S (25 s); wireless uses its derived admission/bootstrap budget.
        if not _wait(lambda: marker in rx, active_timeout, stop, receiver, display):
            run["failure"] = "no active session within the startup budget"
            return
        run["active_ns"] = rx[marker]
        run["active_marker"] = marker
        if wireless:
            if not bind_phone(receiver) or stop:
                return
            if not workload.prepare_phone(stop.sleep, stopped=lambda: bool(stop)) or stop:
                return
            run["drive_from_ns"] = time.monotonic_ns()
            dx.pop("first_paint", None)  # the drive is the first paint after preparation
        _wait(lambda: "first_paint" in dx, FIRST_PAINT_WAIT_S, stop, receiver, display)
        span = int(args.duration * 1e9) + int(DRAIN_ALLOWANCE_S * 1e9)
        drive_start = dx.get("first_paint", time.monotonic_ns())
        end = drive_start + span
        phase_start_ns, phase_end_ns = moving_map.continuous_motion_bounds_ns(
            drive_start, args.duration)
        scored_end = phase_end_ns

        def input_stopped() -> bool:
            return bool(stop) or time.monotonic_ns() >= scored_end

        def input_sleep(seconds: float) -> bool:
            remaining = (scored_end - time.monotonic_ns()) / 1e9
            if remaining <= 0:
                return False
            return stop.sleep(min(seconds, remaining)) and time.monotonic_ns() < scored_end

        print(f"drive smoke: active, window {args.duration} s", file=sys.stderr, flush=True)
        while (not stop and time.monotonic_ns() < end
               and receiver.poll() is None and display.poll() is None):
            if "first_paint" in dx and dx["first_paint"] != drive_start:
                drive_start = dx["first_paint"]
                end = max(end, drive_start + span)
                phase_start_ns, phase_end_ns = moving_map.continuous_motion_bounds_ns(
                    drive_start, args.duration)
                scored_end = phase_end_ns
            now_ns = time.monotonic_ns()
            if now_ns >= scored_end:
                # Scored drive and continuous-motion phase are over; let the drain
                # tail run (>= 1.0 s) without issuing further drags past phase_end_ns.
                remaining_s = (end - now_ns) / 1e9
                if remaining_s > 0:
                    stop.sleep(min(0.1, remaining_s))
                continue
            continuous = phase_end_ns > phase_start_ns and phase_start_ns <= now_ns < phase_end_ns
            # Drag the map once a second (continuously during the final phase)
            # and keep media playing for the whole drive; coverage still judges gaps.
            outcome = workload.step(control, last_audio_ns=rx.get("last_audio"),
                                    since_ns=run["active_ns"], stopped=input_stopped,
                                    sleep=input_sleep, continuous=continuous)
            if outcome == "stalled":
                run["failure"] = "display control input stalled"
                break
            if outcome == "closed":
                run["failure"] = "display control input closed"
                break
            if outcome == "phone_failed":
                break  # workload.phone_failure: BLOCKED below
            if not continuous:
                time.sleep(0.1)
        if phase_end_ns > phase_start_ns:
            run["continuous_motion_phase"] = {
                "start_ns": phase_start_ns,
                "end_ns": phase_end_ns,
                "duration_s": (phase_end_ns - phase_start_ns) / 1e9,
                "drags": workload.continuous_drags,
                "drag_ns": [t for t in workload.drag_ns
                            if phase_start_ns <= t <= phase_end_ns],
            }
        if "first_paint" in dx:
            run["first_paint_ns"] = dx["first_paint"]
        run["window_end_ns"] = time.monotonic_ns()
        run["receiver_alive_at_end"] = receiver.poll() is None
        run["display_alive_at_end"] = display.poll() is None

    try:
        drive()
    finally:
        # The single cleanup, reached by normal flow (signals only set the flag)
        # or by an exception: every registered child's group, then the phone.
        # Wireless verifies the AP session binding and captures link/power state
        # within one short shared deadline while the session is still up, and
        # restores media without touching USB.
        if wireless:
            if base["link"]["adb_bound"]:
                probe_deadline = time.monotonic() + transport.TEARDOWN_PROBE_BUDGET_S
                probe_adb = transport.deadline_adb(args.serial, probe_deadline)
                ok, reason = False, "adb_session_peer_unknown"
                receiver_proc = children[0] if children else None
                try:
                    if receiver_proc is not None and receiver_proc.poll() is None:
                        ok, reason = transport.verify_bound_session(
                            receiver_proc.pid, args.ap_interface, probe_adb,
                            deadline=probe_deadline)
                    base["link"]["adb_bound_after"] = ok
                    base["link"]["after"] = transport.link_snapshot(probe_adb)
                    base["link"]["phone_power"]["after"] = transport.phone_power_snapshot(probe_adb)
                except Exception as exc:  # pragma: no cover - defensive: never skip restore
                    ok, reason = False, f"probe_error:{exc}"
                    base["link"]["adb_bound_after"] = False
                run["cleanup_failures"] = workload.restore_phone()
                if not ok:
                    run["cleanup_failures"].append(f"adb_binding_after: {reason}")
            else:
                run["cleanup_failures"] = []
        for process in reversed(children):
            _stop(process)
        for logger in loggers:
            logger.join(timeout=5)
        stamped.close()
        if wireless:
            during_samples = usb_sampler.stop() if usb_sampler is not None else []
            first_refusal = usb_sampler.first_refusal if usb_sampler is not None else None
            host = base["link"]["host_usb"]
            host["during"] = during_samples
            sampler_origin_ns = usb_sampler.origin_ns if usb_sampler is not None else None
            win_start_ns = run.get("first_paint_ns") or run.get("drive_from_ns")
            win_end_ns = (win_start_ns + int(args.duration * 1e9)
                          if win_start_ns is not None else run.get("window_end_ns"))
            if sampler_origin_ns is not None and win_start_ns is not None and win_end_ns is not None:
                host["window_start_s"] = round(max(0.0, (win_start_ns - sampler_origin_ns) / 1e9), 3)
                host["window_end_s"] = round(
                    max(host["window_start_s"], (win_end_ns - sampler_origin_ns) / 1e9), 3)
            else:
                host["window_start_s"] = None
                host["window_end_s"] = None
            host["after"] = transport.host_usb_evidence(args.serial)
            after_refusal = transport.host_usb_refusal(host["after"])
            if first_refusal:
                run["cleanup_failures"].append(f"{first_refusal}_during: {first_refusal}")
            elif after_refusal:
                run["cleanup_failures"].append(f"{after_refusal}_after: {after_refusal}")
        else:
            # Media stopped and verified first, USB mode last (it re-enumerates USB).
            run["cleanup_failures"] = workload.restore_phone()
        base["cleanup_failures"] = run["cleanup_failures"]  # in every result, BLOCKED too
        for failure in run["cleanup_failures"]:
            print(f"drive smoke: cleanup failure: {failure}", file=sys.stderr)
        run["media_relaunches"] = workload.media_relaunches
        run["phone_failure"] = workload.phone_failure
    receiver = children[0] if children else None
    display = children[1] if len(children) > 1 else None
    if stop:
        print(f"drive smoke: interrupted by {signal.Signals(stop.signum).name}; cleaned up",
              file=sys.stderr, flush=True)
        run["interrupted"] = signal.Signals(stop.signum).name
        (out / "run.json").write_text(json.dumps(run, indent=2) + "\n")
        _blocked(out, base, "interrupted")
        for sig, handler in previous.items():
            signal.signal(sig, handler)
        return 128 + stop.signum
    if loggers and loggers[0].logger_error:
        run["logger_error"] = loggers[0].logger_error
    run.update(receiver_exit=receiver.returncode if receiver else None,
               display_exit=display.returncode if display else None)
    (out / "run.json").write_text(json.dumps(run, indent=2) + "\n")
    if run.get("adb_failure"):
        # Wireless: the receiver's AP session peer could not be matched to this
        # cabled phone's wlan IPv4 over USB adb. Fail closed.
        reason = run["adb_failure"].split(":")[0]
        print(f"drive smoke: {run['adb_failure']}", file=sys.stderr)
        for sig, handler in previous.items():
            signal.signal(sig, handler)
        return _blocked(out, base, reason)
    if workload.phone_failure is not None:
        # A required phone command (setup or media relaunch) failed: the harness
        # lost the phone, so the drive was not the one the gate asks for.
        # BLOCKED (nothing qualifying was measured), never a PASS or a FAIL.
        print(f"drive smoke: phone command failed: {workload.phone_failure}", file=sys.stderr)
        base["phone_failure"] = workload.phone_failure
        for sig, handler in previous.items():
            signal.signal(sig, handler)
        return _blocked(out, base, "phone_command_failed")
    # analyze() fails a PASS on a nonzero or missing receiver/display exit and on a latched
    # logger error, reading the run.json written just above.
    result = {**base, **analyze_dir(out), "finished_utc": datetime.now(timezone.utc).isoformat()}
    result["media_relaunches"] = run["media_relaunches"]
    result["cleanup_failures"] = run["cleanup_failures"]
    if run.get("failure"):
        result["failure"] = run["failure"]
        if result["verdict"] == "PASS":  # a runner-detected failure never passes
            result["verdict"] = "FAIL"
    store_after = sha256(store) if store.exists() else None
    result["trust_store_unchanged"] = store_before == store_after
    if not result["trust_store_unchanged"]:
        result["verdict"] = "FAIL"
    cleanup = moving_map.cleanup_gaps(run["cleanup_failures"])
    if cleanup and result["verdict"] == "PASS":
        # The phone was not shown restored (the player still running, or USB not
        # reset): never a PASS, so the soak gate refuses it. A FAIL stays a FAIL.
        result.update(verdict="BLOCKED", blocked_on=",".join(cleanup))
    if wireless and result["verdict"] == "PASS":
        host = (result.get("link") or {}).get("host_usb") if isinstance(result.get("link"), dict) else None
        gap = transport.link_gap(
            result.get("link"),
            window_seconds=args.duration,
            window_start_s=host.get("window_start_s") if isinstance(host, dict) else None,
            window_end_s=host.get("window_end_s") if isinstance(host, dict) else None,
        )
        if gap:
            result.update(verdict="BLOCKED", blocked_on=gap)
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    _print_summary(result)
    for sig, handler in previous.items():
        signal.signal(sig, handler)
    return {"PASS": 0, "BLOCKED": 3}.get(result["verdict"], 1)


def _print_summary(result: dict) -> None:
    print(f"drive smoke: {result['verdict']}")
    for c in result.get("criteria", []):
        state = {True: "pass", False: "FAIL", None: "n/a"}[c["passed"]]
        extra = {k: v for k, v in c.items() if k in (
            "min_delivery_ratio", "delivery_min_ratio", "min_arrival_fps", "arrival_floor_fps",
            "continuous_motion_max_gap_s", "continuous_motion_max_gap_limit_s",
            "min_fps", "longest_s", "pairs", "reason", "windows", "clauses",
            "coverage", "abs_p99_ms", "abs_max_ms", "worst_window_mean_ms",
            "judged_windows", "estimate_min_ms", "estimate_max_ms")}
        print(f"  {state:4} {c['name']} {json.dumps(extra)}")
    startup_wait = result.get("measured", {}).get("startup_keyframe_wait_s")
    if startup_wait is not None:
        print(f"  info startup_keyframe_wait_s {startup_wait:.3f}")
    if "video_pacing" in result:
        print(f"  {video_pacing.format_summary(result.get('video_pacing'))}")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    run = sub.add_parser("run", help="drive the smoke on the phone (live)")
    run.add_argument("--serial", required=True,
                     help="the phone's USB adb serial (wired and wireless)")
    run.add_argument("--transport", choices=transport.TRANSPORTS, default=transport.DEFAULT_TRANSPORT,
                     help="session transport (default wired); a result counts only for its own")
    run.add_argument("--phone-id", type=int,
                     help="wireless: the approved wireless phone id in the trust store")
    run.add_argument("--ap-interface",
                     help="wireless: the helper's AP interface (the one ap.conf names, e.g. wlan0); "
                          "required, since ap.conf is root-only and never read")
    run.add_argument("--ap-channel", type=int, choices=transport.AP_CHANNELS,
                     help="wireless: the AP channel ap.conf names (the receiver's default is 36)")
    run.add_argument("--startup-timeout-seconds", type=float, default=None,
                     help=f"wireless: extend the startup budget past its derived "
                          f"{int(WIRELESS_STARTUP_BUDGET_S)} s floor (never shorten; wired stays "
                          f"{int(READY_TIMEOUT_S)} s)")
    run.add_argument("--port", default=os.environ.get("AA_PERF_PORT", "1-2.1"),
                     help="USB port context the phone is on (default 1-2.1)")
    run.add_argument("--build-dir", default=os.environ.get("AA_BUILD_DIR"),
                     help="optimized build directory that produced the binaries")
    run.add_argument("--receiver", help="default: <build-dir>/aa-wired-receiver, or "
                     "aa-wireless-receiver with --transport wireless")
    run.add_argument("--display", help="default: <build-dir>/aa-dummy-display")
    run.add_argument("--store", default=str(Path.home() / ".local/state/android-auto-receiver/"
                                            "approved-phones.json"))
    run.add_argument("--duration", type=int, default=DEFAULT_DURATION_S)
    run.add_argument("--display-env", help="DISPLAY[,XAUTHORITY] of the owner's session")
    video = run.add_mutually_exclusive_group()
    video.add_argument("--video-profiles",
                       help="diagnostic override; such a run never satisfies the gate")
    video.add_argument("--video-setup", choices=video_setup.SETUPS, default=video_setup.DEFAULT,
                       help="named video setup to qualify; the soak stages must use the same one")
    run.add_argument("--geo-uri", default="geo:0,0?q=Atlanta")
    run.add_argument("--media-uri", required=True,
                     help="media to play on the phone for the whole drive (A/V coverage is gated)")
    run.add_argument("--media-type")
    run.add_argument("--media-component", required=True,
                     help="explicit PKG/ACTIVITY for --media-uri; required: the cleanup stops "
                          "and verifies exactly this player")
    run.add_argument("--out", required=True, help="new private directory for logs and result.json")
    run.add_argument("--video-pacing", action="store_true",
                     help="opt-in: collect receiver/display pacing logs and attach a non-gating "
                          "video_pacing summary (off by default to keep qualification runs uninstrumented)")
    analyze_p = sub.add_parser("analyze", help="re-analyze a run directory")
    analyze_p.add_argument("dir")
    check = sub.add_parser("check", help="soak gate: is there a fresh PASS for these bytes?")
    check.add_argument("--record", required=True)
    check.add_argument("--receiver-sha256", required=True)
    check.add_argument("--display-sha256", required=True)
    check.add_argument("--phone-serial", required=True,
                       help="the soak phone's serial, verified on its port; empty if it could not be")
    check.add_argument("--now", help="ISO-8601 time; tests and offline review only, never live")
    check.add_argument("--transport", choices=transport.TRANSPORTS, default=transport.DEFAULT_TRANSPORT,
                       help="the soak's transport; a smoke of another transport is refused")
    check.add_argument("--phone-id", type=int, help="wireless: the soak's approved phone id")
    check.add_argument("--ap-interface", help="wireless: the stage's AP interface")
    check.add_argument("--ap-channel", type=int, choices=transport.AP_CHANNELS,
                       help="wireless: the stage's AP channel (default 36)")
    check.add_argument("--video-setup", choices=video_setup.SETUPS, default=video_setup.DEFAULT,
                       help="the stage's video setup; a smoke of another setup is refused")
    args = parser.parse_args(argv)
    if args.command == "check":
        return _check_cli(args)
    if args.command == "analyze":
        result = analyze_dir(Path(args.dir))
        if result["verdict"] == "PASS":
            _print_summary({**result, "verdict": "OFFLINE_ONLY"})
            return 0
        _print_summary(result)
        return 1
    if args.duration <= 0:
        parser.error("--duration must be positive")
    if not args.build_dir:
        parser.error("--build-dir (or AA_BUILD_DIR) is required: the smoke qualifies a Release build")
    try:
        startup_budget(args.transport, args.startup_timeout_seconds, duration_s=args.duration)
    except ValueError as error:
        parser.error(str(error))
    if args.transport == "wireless":
        if not args.phone_id or args.phone_id <= 0:
            parser.error("--transport wireless needs --phone-id (the approved wireless phone)")
        if not transport.valid_interface(args.ap_interface):
            parser.error("--transport wireless needs --ap-interface IFACE (the helper's AP "
                         "interface; its ap.conf is root-only and the harness never reads it)")
        if Path(args.store).name != "approved-phones.json":
            parser.error("--transport wireless: --store must name <dir>/approved-phones.json "
                         "(the wireless receiver takes the directory)")
    args.receiver = args.receiver or str(Path(args.build_dir) / transport.RECEIVER_BINARY[args.transport])
    args.display = args.display or str(Path(args.build_dir) / "aa-dummy-display")
    return _run_cli(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
