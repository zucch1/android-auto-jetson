#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Collector sampling-gap regressions on a virtual clock; no hardware or sleeps."""
from __future__ import annotations

import argparse
import dataclasses
import json
import os
import random
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
import aa_projection_collect as collector
import aa_perf_report as reporter
import test_build_guard as launcher_fixture
from aa_measurement_coverage import Sample
from test_v2_coverage import synthetic

NS = 1_000_000_000


class Process:
    pid = os.getpid()

    def __init__(self, command=(), *, stdout=None, **kwargs) -> None:
        self.command = list(command)
        self.returncode = None
        if command and command[0] == "receiver":
            stdout.write(json.dumps({"event": "ready", "state": "negotiating"}) + "\n")
            stdout.flush()

    def poll(self) -> int | None:
        return self.returncode

    def terminate(self) -> None:
        self.returncode = 0

    def kill(self) -> None:
        self.returncode = -9

    def wait(self, timeout: float) -> None:
        if self.returncode is None:
            raise subprocess.TimeoutExpired("fixture", timeout)


def progress_sample(second: int, av_pairs: int) -> Sample:
    return Sample(t_ns=second * NS, receiver_rss_mb=None, receiver_cpu_ticks=None,
                  thermal_zones=(), projection_active=True,
                  video_units=second + 1, audio_chunks=second + 1,
                  video_presentations=second + 1, audio_writes=second + 1,
                  av_pairs=av_pairs)


def run_gap(*, jumps: tuple[tuple[float, float], ...] = ((5, 30),), mode: str = "healthy",
            duration: int = 10, stop_after: int | None = None, interval: int = 1,
            extra_stamps: tuple[int, ...] = (), silent_after: dict[str, int] | None = None,
            display_crash_at: int | None = None, log_root: Path | None = None,
            disk_stall_at: int | None = None) -> dict:
    """Freeze collector sleeps while the receiver logs on its own clock.

    ``catchup`` holds the frozen window's lines in a userspace buffer until 0.5 s
    after the first post-gap sample. ``silence`` logs only the first and last
    seconds of that window. ``never`` stops logging at the gap. ``silent_after``
    ends one program's log (its name) after that second while the other goes on.
    From ``disk_stall_at`` on, a display write to a log outside RAM (/dev/shm)
    never lands; ``log_root`` is where the run's log directory is made.
    """
    clock = [0]
    prev_clock = [0]
    logs: dict[str, object] = {}
    processes: dict[str, Process] = {}
    jump_index = [0]
    last_second = [0]
    backlog: list[tuple[str, dict]] = []
    gap_start, gap_seconds = jumps[0] if jumps else (0, 0)
    gap_end = gap_start + gap_seconds
    catchup_ns = round((gap_end + 0.5) * NS)
    if mode == "never":
        stop_after = gap_start

    class LoggingProcess(Process):
        def __init__(self, command=(), *, stdout=None, **kwargs) -> None:
            super().__init__(command, stdout=stdout, **kwargs)
            logs[command[0]] = stdout
            processes[command[0]] = self

    def write(name: str, event: dict) -> None:
        if (disk_stall_at is not None and name == "display" and clock[0] > disk_stall_at * NS
                and not Path(logs[name].name).is_relative_to("/dev/shm")):
            return
        logs[name].write(json.dumps(event) + "\n")
        logs[name].flush()

    def blocked_writing(_pid: int, path: Path) -> bool:
        return (disk_stall_at is not None and clock[0] > disk_stall_at * NS
                and not path.is_relative_to("/dev/shm"))

    def emit_stamp(stamp: int, *, second: int | None = None) -> None:
        if stamp < NS or (stop_after is not None and stamp > stop_after * NS):
            return
        if second is not None:
            if mode == "silence" and gap_start + 1 < second < gap_end:
                return
            if mode == "trailing" and gap_end - 7 < second < gap_end + 1:
                return  # healthy until 31 s, then silent for 8 s past the gap, resumes at 40 s
            if mode == "trailing_stall" and gap_end - 7 < second < gap_end + 4:
                return  # healthy until 31 s, silent 12 s (32..42 s), resumes at 43 s before sample at 44 s
            if mode == "trailing_early" and (gap_end - 8 < second <= gap_end + 5 or second == gap_end + 12):
                return  # healthy until 31 s, silent on integer seconds 32..44 and at 51 s
        events = (
            ("receiver", {"event": "active", "startup_ms": 1000}),
            ("receiver", {"event": "video_sent", "units": stamp}),
            ("receiver", {"event": "audio_chunks", "count": stamp}),
            ("receiver", {"event": "audio_write_completed", "scheduled_ns": stamp,
                           "scheduled_end_ns": stamp + 20_000_000, "completed_ns": stamp}),
            ("display", {"event": "video_presented", "frame": stamp,
                          "scheduled_ns": stamp, "completed_ns": stamp + 1000}),
        )
        events = tuple((name, event) for name, event in events
                       if stamp <= (silent_after or {}).get(name, stamp // NS + 1) * NS)
        if mode == "catchup" and second is not None and gap_start < second <= gap_end:
            backlog.extend(events)
        else:
            for name, event in events:
                write(name, event)

    def advance(target: int) -> None:
        start_ns = prev_clock[0]
        clock[0] = target
        prev_clock[0] = target
        pending: list[tuple[int, int | None]] = [
            (second * NS, second) for second in range(last_second[0] + 1, target // NS + 1)
        ]
        for stamp in extra_stamps:
            if start_ns < stamp <= target:
                pending.append((stamp, None))
        for stamp, second in sorted(pending, key=lambda item: item[0]):
            emit_stamp(stamp, second=second)
        last_second[0] = max(last_second[0], target // NS)
        if display_crash_at is not None and target >= display_crash_at * NS:
            processes["display"].returncode = -11
        if backlog and target >= catchup_ns:
            for name, event in backlog:
                write(name, event)
            backlog.clear()

    def sleep(seconds: float) -> None:
        if (jump_index[0] < len(jumps)
                and clock[0] >= round(jumps[jump_index[0]][0] * NS)):
            _, seconds_gap = jumps[jump_index[0]]
            jump_index[0] += 1
            advance(clock[0] + round(seconds_gap * NS))
        else:
            advance(clock[0] + round(seconds * NS))

    with tempfile.TemporaryDirectory(prefix="perf-collector-gap-", dir=log_root) as tmp:
        args = argparse.Namespace(receiver="receiver", display="display", port="fixture",
                                  no_display=False, duration_seconds=duration, interval=interval,
                                  startup_timeout_seconds=6, store=None, video_socket=None,
                                  input_socket=None, state_dir=tmp)
        with (patch.object(collector.time, "monotonic_ns", side_effect=lambda: clock[0]),
              patch.object(collector.time, "sleep", side_effect=sleep),
              patch.object(collector.subprocess, "Popen", LoggingProcess),
              patch.object(collector, "_display_connected", return_value=True),
              patch.object(collector, "_thermal_zones", return_value=()),
              patch.object(collector, "_target_hardware_state", return_value={}),
              patch.object(collector, "_blocked_writing", side_effect=blocked_writing)):
            return collector.collect(args)


def report(capture: dict) -> dict:
    return reporter.build_result(json.loads(json.dumps(capture)), duration_requested=None,
                                 now="2026-11-11T00:00:00Z", capture_path=None,
                                 capture_sha256=None)


class MainProgress:
    """origin/main's ProjectionProgress.observe, verbatim, as the no-gap oracle."""

    def __init__(self) -> None:
        self.started_ns = None
        self.last_ns = 0
        self.previous = {}
        self.advanced_ns = {}
        self.failure = None

    def observe(self, sample: Sample) -> None:
        if self.failure:
            return
        stamp = sample.t_ns
        counters = {key: value for key, value in zip(collector._PROGRESS_KEYS, (
            sample.video_units, sample.audio_chunks, sample.video_presentations,
            sample.audio_writes, sample.av_pairs)) if value is not None}
        valid = (len(counters) == len(collector._PROGRESS_KEYS) and type(stamp) is int
                 and stamp >= 0 and all(type(value) is int and value >= 0
                                        for value in counters.values()))
        if not valid:
            if self.started_ns is not None:
                self.failure = "missing_progress"
            return
        if self.started_ns is None:
            if not sample.projection_active or not all(counters.values()):
                return
            self.started_ns = stamp
            self.previous = counters
            self.advanced_ns = {key: stamp for key in counters}
        else:
            if stamp <= self.last_ns or stamp - self.last_ns > 10 * NS:
                self.failure = "sampling_gap"
            if not sample.projection_active:
                self.failure = "projection_inactive"
            for key, value in counters.items():
                if value < self.previous[key]:
                    self.failure = "counter_reset:" + key
                # Check age before accepting a resumed stream: a late recovery cannot heal a freeze.
                if stamp - self.advanced_ns[key] > 10 * NS:
                    self.failure = "media_stalled:" + key
                if value > self.previous[key]:
                    self.advanced_ns[key] = stamp
            self.previous = counters
        self.last_ns = stamp


def state(progress) -> tuple:
    return (progress.started_ns, progress.last_ns, progress.failure,
            dict(progress.previous), dict(progress.advanced_ns))


def no_gap_late_recovery() -> None:
    # av_pairs last advances at 5 s, is silent for 13 s, then resumes. Main reports
    # the stall before accepting the resume; so must this.
    progress = collector.ProjectionProgress()
    for second, pairs in ((0, 1), (5, 2), (10, 2), (14, 2), (18, 3)):
        progress.observe(progress_sample(second, pairs))
    assert progress.failure == "media_stalled:av_pairs", progress.failure
    assert progress.interferences == []


def no_gap_matches_main() -> None:
    # Differential: for any sequence with no sampling gap over 10 s, behaviour (the
    # verdict and every piece of state) is identical to origin/main, whatever
    # receiver evidence is passed alongside.
    rng = random.Random(90)
    junk = {key: {"event_count": 99, "first_event_ns": 1, "last_event_ns": 2,
                  "max_silence_ns": 0} for key in collector._PROGRESS_KEYS}
    for _ in range(3000):
        mine, oracle = collector.ProjectionProgress(), MainProgress()
        stamp = 0
        pairs = {key: 0 for key in collector._PROGRESS_KEYS}
        for _ in range(rng.randrange(2, 14)):
            stamp += rng.choice((0, 1, 2, 4900, 5000, 5100, 6000, 7500, 9000, 10000)) * 1_000_000
            for key in pairs:
                if rng.random() < 0.55:
                    pairs[key] += rng.choice((1, 1, 2))
                elif rng.random() < 0.02:
                    pairs[key] -= 1
            sample = Sample(t_ns=stamp, receiver_rss_mb=None, receiver_cpu_ticks=None,
                            thermal_zones=(), projection_active=rng.random() > 0.03, **pairs)
            oracle.observe(sample)
            mine.observe(sample, junk if rng.random() < 0.5 else None)
            assert state(mine) == state(oracle), (state(mine), state(oracle), stamp)


def evidence(first: float, last: float, silence: float, count: int = 20) -> dict:
    return {"event_count": count, "first_event_ns": int(first * NS),
            "last_event_ns": int(last * NS), "max_silence_ns": int(silence * NS)}


def gap_decision() -> None:
    def gap(counters_after: int, logged: dict | None) -> collector.ProjectionProgress:
        progress = collector.ProjectionProgress()
        progress.observe(progress_sample(0, 1))
        progress.observe(progress_sample(5, 2))
        progress.observe(progress_sample(39, counters_after), logged)
        return progress

    every = lambda item: {key: item for key in collector._PROGRESS_KEYS}
    # Without receiver evidence a long gap keeps main's verdict, even though every
    # counter advanced by one: one increment cannot place progress inside the gap.
    oracle = MainProgress()
    for second, pairs in ((0, 1), (5, 2), (39, 3)):
        oracle.observe(progress_sample(second, pairs))
    assert oracle.failure is not None and gap(3, None).failure == oracle.failure
    assert gap(3, every(evidence(0, 0, 34, count=0))).failure.startswith("media_stalled:")
    # Receiver-clock events with no silence over 10 s through the window: continue.
    good = gap(900, every(evidence(6, 39, 3)))
    assert good.failure is None and len(good.interferences) == 1
    assert good.interferences[0]["gap_seconds"] == 34
    assert good.interferences[0]["projection_failure"] is None
    # The same counters with a 20 s logged silence inside the window: a stall.
    silent = gap(900, every(evidence(6, 39, 20, count=4)))
    assert silent.failure.startswith("media_stalled:"), silent.failure
    assert silent.interferences[0]["projection_failure"] == silent.failure
    # A trailing silence (last event long before the window ends) is also a stall.
    assert gap(900, every(evidence(6, 20, 19))).failure.startswith("media_stalled:")
    # No events at all in the window, even with the counter advanced by one and
    # evidence that claims no silence.
    assert gap(3, every(evidence(0, 0, 34, count=0))).failure.startswith("media_stalled:")
    assert gap(3, every(evidence(0, 0, 0, count=0))).failure.startswith("media_stalled:")
    # Logged events without the counters having moved are not progress either.
    assert gap(2, every(evidence(6, 39, 3))).failure.startswith("media_stalled:")
    # One stream silent is enough, and it names that stream.
    uneven = every(evidence(6, 39, 3))
    uneven["audio_writes"] = evidence(6, 12, 27)
    assert gap(900, uneven).failure == "media_stalled:audio_writes"


def gap_progress() -> None:
    capture = run_gap()
    assert capture["projection_failure"] is None, capture
    assert capture["observed_duration_seconds"] == 35, capture["observed_duration_seconds"]
    assert len(capture["interference"]) == 1
    gap = capture["interference"][0]
    assert gap["classification"] == "host_interference" and gap["gap_seconds"] == 30
    assert gap["projection_failure"] is None
    for stream in collector._PROGRESS_KEYS:
        logged = gap["logged_progress"][stream]
        assert logged["event_count"] >= 29, (stream, logged)
        assert logged["max_silence_ns"] <= collector._MEDIA_STALL_SECONDS * NS
    doc = report(capture)
    assert doc["run_status"]["projection_failure"] is None, doc["run_status"]
    assert doc["run_status"]["interference"] == capture["interference"]
    assert "coverage:sampling" in doc["named_gaps"], doc["named_gaps"]
    assert doc["verdict"] != "PASS"
    assert any("host interference" in note for note in doc["notes"])


def gap_logged_silence() -> None:
    capture = run_gap(mode="silence")
    assert capture["projection_failure"].startswith("media_stalled:"), capture
    gap = capture["interference"][0]
    assert gap["projection_failure"] == capture["projection_failure"]
    assert max(item["max_silence_ns"] for item in gap["logged_progress"].values()) > 10 * NS
    doc = report(capture)
    assert doc["run_status"]["projection_failure"] == capture["projection_failure"]
    assert doc["verdict"] == "FAIL"


def gap_log_catches_up() -> None:
    capture = run_gap(mode="catchup")
    assert capture["projection_failure"] is None, capture
    assert len(capture["interference"]) == 1
    # The grace ended as soon as the delayed lines arrived, well before its bound.
    assert capture["interference"][0]["gap_seconds"] < 30 + collector._COLLECTOR_LOG_GRACE_SECONDS
    assert report(capture)["run_status"]["projection_failure"] is None


def gap_log_never_catches_up() -> None:
    capture = run_gap(mode="never")
    assert capture["projection_failure"].startswith("media_stalled:"), capture
    gap = capture["interference"][0]
    # Reported after the bounded grace: not at the first post-gap read, not later.
    assert 0 < collector._COLLECTOR_LOG_GRACE_SECONDS <= collector._MEDIA_STALL_SECONDS / 2
    assert (collector._COLLECTOR_LOG_GRACE_SECONDS
            <= gap["gap_seconds"] - 30 <= collector._COLLECTOR_LOG_GRACE_SECONDS + 1), gap
    assert report(capture)["run_status"]["projection_failure"] == capture["projection_failure"]


def stall_after_gap() -> None:
    # The gap is healthy; the receiver then freezes for real and is still reported.
    capture = run_gap(duration=60, stop_after=45)
    assert capture["projection_failure"].startswith("media_stalled:"), capture
    assert len(capture["interference"]) == 1
    assert capture["interference"][0]["projection_failure"] is None
    assert 45 + 10 < capture["observed_duration_seconds"] <= 45 + 16
    assert report(capture)["run_status"]["projection_failure"] == capture["projection_failure"]


def gap_trailing_silence() -> None:
    def after_gap(*samples: tuple[int, int], logged_for) -> collector.ProjectionProgress:
        progress = collector.ProjectionProgress()
        progress.observe(progress_sample(0, 1))
        progress.observe(progress_sample(5, 2))
        # t=39 s recovery: continuous events through 31 s, 8 s of trailing silence.
        gap = {key: evidence(6, 31, 5) for key in collector._PROGRESS_KEYS}
        progress.observe(progress_sample(39, 3), gap)
        assert progress.failure is None, progress.failure
        for second, pairs in samples:
            progress.observe(progress_sample(second, pairs), logged_for(second))
        return progress

    every = lambda item: {key: item for key in collector._PROGRESS_KEYS}
    # (a) Healthy: events resume at 39.5 and 43 s; the next sample at 44 s sees the
    # counter up. No receiver silence exceeded 10 s (8.5, 3.5, 1 s): no stall.
    healthy = after_gap((44, 4), logged_for=lambda _: every(evidence(39.5, 43, 8.5, count=2)))
    assert healthy.failure is None, healthy.failure
    # ...and later ordinary sampling is judged from the collector sample time (44 s)
    # where continuity was confirmed: with no further progress the age passes 10 s at 55 s.
    healthy.observe(progress_sample(54, 4))
    assert healthy.failure is None, healthy.failure
    healthy.observe(progress_sample(55, 4))
    assert healthy.failure.startswith("media_stalled:"), healthy.failure
    # Two consecutive healthy post-gap samples (event at 39.5 s seen at 44 s, next
    # sample 7 s later at 51 s with increased counter) must not false-stall.
    two_step = after_gap((44, 4), logged_for=lambda _: every(evidence(39.5, 39.5, 8.5, count=1)))
    two_step.observe(progress_sample(51, 5))
    assert two_step.failure is None, two_step.failure
    two_step.observe(progress_sample(61, 5))
    assert two_step.failure is None, two_step.failure
    two_step.observe(progress_sample(62, 5))
    assert two_step.failure.startswith("media_stalled:"), two_step.failure
    # (b) A real stall starting in the trailing part and continuing: events end at 31 s.
    nothing = every(evidence(0, 0, 13, count=0))
    assert after_gap((40, 3), logged_for=lambda _: nothing).failure is None  # 9 s: not yet
    assert after_gap((44, 3), logged_for=lambda _: nothing).failure.startswith("media_stalled:")
    # Same at 44 s even if the counter ticked once (no logged event backs it).
    assert after_gap((44, 4), logged_for=lambda _: nothing).failure.startswith("media_stalled:")
    # No evidence at all: main's rule (13 s since the last accepted event) applies.
    assert after_gap((44, 4), logged_for=lambda _: None).failure.startswith("media_stalled:")
    # A logged silence over 10 s after the gap is a stall even with events resumed.
    late = after_gap((44, 4), logged_for=lambda _: every(evidence(42, 43, 11, count=2)))
    assert late.failure.startswith("media_stalled:")
    # Stalled across two ordinary samples: still reported once age passes 10 s.
    stuck = after_gap((40, 3), (44, 3), logged_for=lambda _: nothing)
    assert stuck.failure.startswith("media_stalled:")


def gap_trailing_silence_collect() -> None:
    capture = run_gap(mode="trailing", jumps=((5, 34),), duration=50, interval=5)
    assert capture["projection_failure"] is None, capture
    assert len(capture["interference"]) == 1
    assert [item["t_ns"] for item in capture["progress_evidence"]] == [39 * NS, 44 * NS]
    doc = report(capture)
    assert doc["run_status"]["projection_failure"] == capture["projection_failure"]
    assert doc["run_status"]["interference"] == capture["interference"]

    # Post-gap short (8 s) interference while still event-anchored also persists evidence
    # separately from interference and replays with full parity.
    short_after = run_gap(mode="trailing", jumps=((5, 34), (39, 8)), duration=55, interval=5)
    assert short_after["projection_failure"] is None, short_after
    assert [gap["gap_seconds"] for gap in short_after["interference"]] == [34, 8]
    assert "logged_progress" not in short_after["interference"][1]
    assert [item["t_ns"] for item in short_after["progress_evidence"]] == [39 * NS, 47 * NS]
    assert report(short_after)["run_status"]["projection_failure"] is None

    # A real stall: events end at 31 s; reported by the sample at 44 s, not before.
    stalled = run_gap(jumps=((5, 34),), duration=50, stop_after=31, interval=5)
    assert stalled["projection_failure"].startswith("media_stalled:"), stalled
    assert 44 - 5 <= stalled["observed_duration_seconds"] <= 44, stalled["observed_duration_seconds"]
    assert report(stalled)["run_status"]["projection_failure"] == stalled["projection_failure"]

    # A real stall where events resume at 43 s (12 s silence > 10 s) before the 44 s sample:
    # both live collector and offline report still fail with media_stalled.
    resumed_stall = run_gap(mode="trailing_stall", jumps=((5, 34),), duration=50, interval=5)
    assert resumed_stall["projection_failure"].startswith("media_stalled:"), resumed_stall
    assert [item["t_ns"] for item in resumed_stall["progress_evidence"]] == [39 * NS, 44 * NS]
    assert report(resumed_stall)["run_status"]["projection_failure"] == resumed_stall["projection_failure"]


def gap_reanchor_two_post_gap_samples() -> None:
    # Reviewer timeline: gap at t=39 (last event at 31 s); event at 39.5 s seen at
    # t=44 (continuity valid, transition back to collector-time anchoring); events
    # continue at 45..50 s; sample at t=51 (7 s after t=44) sees counter increased.
    # Neither live capture nor offline replay may report media_stalled.
    capture = run_gap(
        mode="trailing_early",
        jumps=((5, 34), (44, 7)),
        duration=46,
        interval=5,
        extra_stamps=(39_500_000_000,),
    )
    assert [sample["t_ns"] for sample in capture["samples"]] == [
        5 * NS, 39 * NS, 44 * NS, 51 * NS,
    ], [sample["t_ns"] for sample in capture["samples"]]
    assert capture["samples"][3]["av_pairs"] > capture["samples"][2]["av_pairs"]
    assert capture["projection_failure"] is None, capture
    assert [item["t_ns"] for item in capture["progress_evidence"]] == [39 * NS, 44 * NS]
    assert capture["progress_evidence"][0]["logged_progress"]["audio_writes"]["last_event_ns"] == 31 * NS
    assert capture["progress_evidence"][1]["logged_progress"]["audio_writes"]["last_event_ns"] == 39_500_000_000
    doc = report(capture)
    assert doc["run_status"]["projection_failure"] is None, doc["run_status"]

    # True silence > 10 s immediately after the t=44 transition must still stall in both.
    stall_after_44 = run_gap(
        mode="trailing_early",
        jumps=((5, 34), (44, 7)),
        duration=55,
        stop_after=40,
        interval=5,
        extra_stamps=(39_500_000_000,),
    )
    assert stall_after_44["projection_failure"].startswith("media_stalled:"), stall_after_44
    assert (report(stall_after_44)["run_status"]["projection_failure"]
            == stall_after_44["projection_failure"])

    # True silence > 10 s after the second post-gap sample (t=51) must also stall in both.
    stall_after_51 = run_gap(
        mode="trailing_early",
        jumps=((5, 34), (44, 7)),
        duration=65,
        stop_after=50,
        interval=5,
        extra_stamps=(39_500_000_000,),
    )
    assert stall_after_51["projection_failure"].startswith("media_stalled:"), stall_after_51
    assert (report(stall_after_51)["run_status"]["projection_failure"]
            == stall_after_51["projection_failure"])


def repeated_short_gaps() -> None:
    # Gaps over the interference threshold but under the stall threshold are all
    # recorded and need no log evidence; the ordinary age check still runs.
    capture = run_gap(jumps=((5, 8), (17, 8), (29, 9)), duration=40)
    assert capture["projection_failure"] is None, capture
    assert capture["progress_evidence"] == []
    assert [gap["gap_seconds"] for gap in capture["interference"]] == [8, 8, 9]
    assert all("logged_progress" not in gap for gap in capture["interference"])
    doc = report(capture)
    assert len(doc["run_status"]["interference"]) == 3
    # Gaps at or under the threshold are ordinary sampling, not interference.
    quiet = run_gap(jumps=((5, 6),), duration=20)
    assert quiet["interference"] == [] and quiet["progress_evidence"] == []
    assert quiet["projection_failure"] is None
    assert "interference" not in report(quiet)["run_status"]


def repeated_long_gaps() -> None:
    capture = run_gap(jumps=((5, 20), (40, 25)), duration=70)
    assert capture["projection_failure"] is None, capture
    assert len(capture["interference"]) == 2
    assert all("logged_progress" in gap for gap in capture["interference"])
    assert report(capture)["run_status"]["projection_failure"] is None


def old_capture_replay() -> None:
    # A capture written before #90 has no interference or progress_evidence: its long
    # gap replays with main's verdict, and the result stays schema-valid.
    capture = run_gap()
    capture.pop("interference")
    capture.pop("progress_evidence")
    doc = report(capture)
    assert doc["run_status"]["projection_failure"] is not None, doc["run_status"]
    assert doc["verdict"] == "FAIL"
    assert doc["run_status"]["interference"][0]["gap_seconds"] == 30
    clean = run_gap(jumps=((5, 3),), duration=10)
    clean.pop("interference")
    clean.pop("progress_evidence")
    assert report(clean)["run_status"]["projection_failure"] is None

    # A capture written at 2511ac4 has interference[*].logged_progress but no
    # progress_evidence field: >10 s gap evidence still loads from interference.
    legacy_gap = run_gap()
    legacy_gap.pop("progress_evidence")
    assert report(legacy_gap)["run_status"]["projection_failure"] is None

    # Malformed progress_evidence fails closed with ContractError.
    bad = run_gap()
    bad["progress_evidence"] = [{"t_ns": True, "logged_progress": {}}]
    try:
        report(bad)
    except reporter.ContractError:
        pass
    else:
        raise AssertionError("expected ContractError on malformed progress_evidence")


def not_qualifying(doc: dict) -> bool:
    """BLOCKED, or (v3) a FAIL whose only violations are signed A/V metrics.

    Collector fixtures emit no continuous audio, so under the v3 contract their
    A/V coverage is a measured FAIL (#137); every other gate must still behave
    exactly as it did under v2.
    """
    return doc["verdict"] == "BLOCKED" or (
        doc["verdict"] == "FAIL" and bool(doc["violations"])
        and all(v["metric"].startswith("av_") for v in doc["violations"]))


def gap_33_7s_healthy_continues() -> None:
    # Issue #90 exact timeline: a 33.7 s collector self-gap with healthy receiver
    # counters during and after it records host interference, does not stop the
    # receiver early for staleness, and never yields a clean qualification PASS.
    capture = run_gap(jumps=((5, 33.7),), duration=50, interval=5)
    assert capture["projection_failure"] is None, capture
    assert capture["crashes"] == 0, capture
    assert capture["active_projection_seconds"] == 50.0, capture["active_projection_seconds"]
    assert len(capture["interference"]) == 1, capture["interference"]
    gap = capture["interference"][0]
    assert gap["reason"] == "collector_sampling_gap", gap
    assert gap["classification"] == "host_interference", gap
    assert gap["gap_seconds"] == 33.7, gap
    assert gap["gap_ns"] == 33_700_000_000, gap
    assert gap["projection_failure"] is None, gap
    doc = report(capture)
    assert not_qualifying(doc), doc["verdict"]
    assert doc["qualification_status"] == "INCOMPLETE", doc["qualification_status"]
    assert "coverage:sampling" in doc["named_gaps"], doc["named_gaps"]
    assert doc["run_status"]["projection_failure"] is None, doc["run_status"]
    assert doc["run_status"]["interference"] == capture["interference"]
    assert any("33.7 s" in note and "host interference" in note for note in doc["notes"]), doc["notes"]


def real_media_stall_on_time() -> None:
    # Real media stall with on-time 5 s sampling: no interference is recorded,
    # _MEDIA_STALL_SECONDS (10 s) still stops the run at t=25 s with media_stalled.
    capture = run_gap(jumps=(), duration=30, stop_after=10, interval=5)
    assert capture["interference"] == [], capture["interference"]
    assert capture["projection_failure"].startswith("media_stalled:"), capture
    assert capture["observed_duration_seconds"] == 25, capture["observed_duration_seconds"]
    assert capture["active_projection_seconds"] == 20, capture["active_projection_seconds"]
    doc = report(capture)
    assert doc["verdict"] == "FAIL", doc["verdict"]
    assert doc["run_status"]["projection_failure"] == capture["projection_failure"]
    assert "interference" not in doc["run_status"], doc["run_status"]


def gap_33_7s_followed_by_real_stall() -> None:
    # A 33.7 s collector self-gap survives with interference recorded; a subsequent
    # real media stall at t=45 s still triggers media_stalled and stops the run.
    capture = run_gap(jumps=((5, 33.7),), duration=70, stop_after=45, interval=5)
    assert len(capture["interference"]) == 1, capture["interference"]
    gap = capture["interference"][0]
    assert gap["reason"] == "collector_sampling_gap", gap
    assert gap["classification"] == "host_interference", gap
    assert gap["gap_seconds"] == 33.7, gap
    assert gap["projection_failure"] is None, gap
    assert capture["projection_failure"].startswith("media_stalled:"), capture
    assert capture["observed_duration_seconds"] == 63.7, capture["observed_duration_seconds"]
    doc = report(capture)
    assert doc["verdict"] == "FAIL", doc["verdict"]
    assert doc["run_status"]["projection_failure"] == capture["projection_failure"]
    assert doc["run_status"]["interference"] == capture["interference"]


def launcher_state_dir() -> Path:
    """The --state-dir the real launcher gives the collector on the target."""
    with tempfile.TemporaryDirectory(prefix="live-log-dir-") as directory:
        root = Path(directory)
        stub_dir, log = launcher_fixture.stub_ssh(root)
        env = {"PATH": f"{stub_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local", "AA_DISPLAY": ":0",
               "STUB_CAPTURE": str(launcher_fixture.live_capture(root)),
               "STUB_CACHE": str(launcher_fixture.release(root) / "CMakeCache.txt"),
               "STUB_RECEIVER_SHA": "a" * 64, "STUB_DISPLAY_SHA": "b" * 64}
        run = subprocess.run(
            ["bash", str(launcher_fixture.SHELL), "--mode", "wired", "--duration", "1s",
             "--out", str(root / "result.json"), "--phone-serial", "TESTPHONE01",
             "--drive-smoke", str(launcher_fixture.drive_smoke_record(root)),
             "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play",
             "--build-dir", str(root / "build-release")],
            capture_output=True, text=True, timeout=60, env=env, check=False)
        commands = log.read_text(encoding="utf-8")
        assert "--state-dir '" in commands, run.stderr
        return Path(commands.split("--state-dir '")[1].split("'")[0])


def disk_stall_during_a_healthy_stage() -> None:
    # 2026-12-23 (#90): the target's disk stalls at 5 s and blocks the display's
    # log writer, while the display paints and the receiver logs on. With the
    # logs on that disk the healthy run is lost...
    on_disk = run_gap(jumps=(), duration=30, disk_stall_at=5, log_root=Path("/tmp"))
    assert on_disk["projection_failure"] == "host_interference:display_log_blocked", on_disk
    gap = on_disk["interference"][0]
    assert gap["classification"] == "host_interference" and gap["gap_seconds"] > 10, gap
    doc = report(on_disk)
    assert doc["run_status"]["projection_failure"] == on_disk["projection_failure"], doc["run_status"]
    assert doc["verdict"] == "FAIL", doc["verdict"]
    assert any("could not write its log" in note for note in doc["notes"]), doc["notes"]
    # One sample without the blocked write, or a capture that never recorded it,
    # and it is a media stall again.
    for blocked in (on_disk["display_log_blocked_ns"][:-1], on_disk["display_log_blocked_ns"][1:], None):
        doubtful = report({**on_disk, "display_log_blocked_ns": blocked})
        assert doubtful["run_status"]["projection_failure"].startswith("media_stalled:"), blocked
        assert doubtful["verdict"] == "FAIL", blocked
    # ...and where the launcher really puts them, the same stall does not reach them.
    capture = run_gap(jumps=(), duration=30, disk_stall_at=5, log_root=launcher_state_dir().parent)
    assert capture["projection_failure"] is None, capture["projection_failure"]
    assert capture["display_survived"] and capture["active_projection_seconds"] >= 30, capture


def real_stalls_stay_media_failures() -> None:
    # Even with the logs on a disk, a log that ends while nothing is stuck in
    # write() is the program's own doing.
    # The display hung or stopped painting; the receiver stopped sending while
    # the display is alive; the link died and both fell silent.
    for silent in ({"display": 5}, {"receiver": 5}, {"display": 5, "receiver": 5}):
        capture = run_gap(jumps=(), duration=30, silent_after=silent, log_root=Path("/tmp"))
        assert capture["projection_failure"].startswith("media_stalled:"), (silent, capture)
        assert capture["interference"] == [], (silent, capture["interference"])
        assert capture["active_projection_seconds"] < 30, (silent, capture)
        assert report(capture)["verdict"] == "FAIL", silent
    # The disk stalls the display's log and the receiver stops sending as well.
    both = run_gap(jumps=(), duration=30, silent_after={"receiver": 8}, disk_stall_at=5,
                   log_root=Path("/tmp"))
    assert both["projection_failure"].startswith("media_stalled:"), both
    assert both["interference"] == [], both["interference"]
    # The disk block must cover the whole stall, in one session. Each case is
    # (presentations, pairs) at 0, 5, 10, 15 and 20 s, with the log blocked from 15 s.
    def judged(counts, blocked=(15, 20), last_active=True) -> str | None:
        samples = [dataclasses.replace(progress_sample(second, pairs), video_presentations=shown)
                   for second, (shown, pairs) in zip(range(0, 25, 5), counts)]
        samples[-1] = dataclasses.replace(samples[-1], projection_active=last_active)
        samples[-1] = dataclasses.replace(samples[-1], t_ns=samples[-1].t_ns + NS // 10)
        progress = collector.ProjectionProgress.replay(samples)
        progress.judge_display_log(samples, [*(s * NS for s in blocked), samples[-1].t_ns])
        return progress.failure
    held = ((1, 1), (6, 6), (11, 11), (11, 11), (11, 11))
    assert judged(held) == "host_interference:display_log_blocked", judged(held)
    # Pairs had stopped at 5 s, before the disk did; the session ended; a counter restarted.
    assert judged(((1, 1), (6, 6), (11, 6), (11, 6), (11, 6))) == "media_stalled:av_pairs"
    assert judged(held, last_active=False) == "media_stalled:av_pairs"
    assert judged((*held[:4], (5, 11))) == "media_stalled:av_pairs"
    # The display crashed: the run ends at once and is never excused.
    crashed = run_gap(jumps=(), duration=30, silent_after={"display": 5}, display_crash_at=6)
    assert crashed["display_survived"] is False and crashed["display_exit_code"] == -11, crashed
    assert crashed["interference"] == [] and report(crashed)["verdict"] == "FAIL", crashed


def blocked_write_is_seen_in_proc() -> None:
    # A real process stuck in write() on its log (a full pipe stands in for the
    # disk), then the same process asleep outside write(), as a hung display is.
    with tempfile.TemporaryDirectory(prefix="perf-blocked-write-") as directory:
        log, other = Path(directory) / "display.log", Path(directory) / "other.log"
        os.mkfifo(log)
        other.touch()
        reader = os.open(log, os.O_RDONLY | os.O_NONBLOCK)
        try:
            with open(log, "wb", buffering=0) as stdout:
                child = subprocess.Popen(
                    [sys.executable, "-c", "import os,time\nos.write(1, b'x' * (1 << 21))\ntime.sleep(60)"],
                    stdout=stdout)
            try:
                give_up = time.monotonic() + 20
                while not collector._blocked_writing(child.pid, log):
                    assert child.poll() is None and time.monotonic() < give_up
                    time.sleep(0.02)
                assert not collector._blocked_writing(child.pid, other)
                read = 0
                while read < 1 << 21:
                    assert time.monotonic() < give_up
                    try:
                        read += len(os.read(reader, 1 << 16))
                    except BlockingIOError:
                        time.sleep(0.01)
                while collector._blocked_writing(child.pid, log):
                    assert time.monotonic() < give_up
                    time.sleep(0.02)
            finally:
                child.kill()
                child.wait()
            assert not collector._blocked_writing(child.pid, log)
        finally:
            os.close(reader)


CASES = {name: globals()[name] for name in (
    "no_gap_late_recovery", "no_gap_matches_main", "gap_decision", "gap_progress",
    "gap_logged_silence", "gap_trailing_silence", "gap_trailing_silence_collect",
    "gap_reanchor_two_post_gap_samples", "gap_log_catches_up", "gap_log_never_catches_up",
    "stall_after_gap", "repeated_short_gaps", "repeated_long_gaps", "old_capture_replay",
    "gap_33_7s_healthy_continues", "real_media_stall_on_time", "gap_33_7s_followed_by_real_stall",
    "disk_stall_during_a_healthy_stage", "real_stalls_stay_media_failures",
    "blocked_write_is_seen_in_proc")}


if __name__ == "__main__":
    for name in sys.argv[1:] or list(CASES):
        CASES[name]()
        print("PASS collector-gap-" + name)
