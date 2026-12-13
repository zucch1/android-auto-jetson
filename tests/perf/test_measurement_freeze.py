#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Run: python3 -B tests/perf/test_measurement_freeze.py (synthetic HOST only)."""
from __future__ import annotations

import json
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
from unittest.mock import patch

import test_startup_repair as helper
from test_startup_repair import collector, SECOND, ROOT


def batch(stamp: int, *, latency: int = 10, av: int = 1) -> list[dict]:
    return [{"event": "video_sent", "units": stamp // SECOND},
            {"event": "audio_chunks", "count": stamp // SECOND},
            {"event": "audio_write_completed", "scheduled_ns": stamp,
             "scheduled_end_ns": stamp + 20_000_000, "completed_ns": stamp},
            {"event": "video_presented", "scheduled_ns": stamp,
             "completed_ns": stamp + av * 1_000_000},
            {"event": "media_timing", "audio_latency_ms": latency, "audio_scheduling_skew_ms": 2},
            {"event": "decode_stats", "dropped": 3}]


def virtual(mode: str) -> dict:
    """Use existing clock/process seams; leave parsing and reporting real."""
    helper.reset()
    parsers = []

    class Parser(collector.EventParser):
        def __init__(self, receiver_log: str | None = None) -> None:
            super().__init__(receiver_log)
            parsers.append(self)

    class Process(helper.Process):
        def drain(self) -> None:
            helper.clock[0] += SECOND
            late = batch(5 * SECOND, latency=250, av=80)
            late += [{"event": "active", "startup_ms": 999},
                     {"event": "video_sent", "units": 999},
                     {"event": "audio_chunks", "count": 888},
                     {"event": "media_timing", "audio_scheduling_skew_ms": 300},
                     {"event": "decode_stats", "dropped": 77}]
            if mode == "split":
                late = [{"event": "video_presented", "scheduled_ns": SECOND,
                         "completed_ns": SECOND + 80_000_000}]
            if mode in {"err", "exit7", "crash", "display", "owned_display", "forced", "unreaped", "startup"}:
                late = []
            if mode in {"malformed", "breach", "whole"}:
                late += [{"event": "media_timing", "audio_latency_ms": "bad", "av_sync_ms": "bad"}]
            if mode == "err":
                late += [{"event": "err", "code": "shutdown-diagnostic"}]
            if mode in {"healthy_display", "display_in_window"}:
                # A clean managed-display run: the receiver drains its usual
                # shutdown records, then its single terminal completion record.
                late.append({"event": "log_complete", "runtime_dropped": 0, "state_overflow": 0,
                             "media_rate_limited": 0, "media_backpressure": 0,
                             "shutdown_dropped": 0, "max_delivery_lag_ms": 1})
            if mode in {"in_window", "unstamped"}:
                # #90 review 4: one in-window 250 ms sample delivered only now.
                late = [{"event": "media_timing", "audio_latency_ms": 250}]
            if mode != "baseline":
                for event in late:
                    # Shutdown records carry the receiver's emission stamp: after
                    # the window, except the in-window sample (or none at all).
                    if mode == "in_window":
                        event = event | {"emit_ns": 2 * SECOND}
                    elif mode != "unstamped":
                        event = event | {"emit_ns": helper.clock[0]}
                    self.stdout.write(json.dumps(event) + "\n")
                self.stdout.flush()
            if mode == "whole":
                parser = parsers[0]
                parser.metrics.update({key: 999 for key in parser.metrics})
                parser.invalid_telemetry.append("late-invalid")
                video = parser.video_measurements
                video.capacity_lost = True
                video.ipc_matched = video.receive_bytes = video.unmatched = 999
                video.ipc_samples.append(999)
                video.decode_samples.append(999)
                endpoint = collector.IpcEndpoint((7, 8, 999, 999, 999), 0, SECOND, 1024)
                video.sends[endpoint.key] = endpoint
                video.receives[endpoint.key] = endpoint

        def terminate(self) -> None:
            if self is helper.spawn[0]:
                self.drain()
            elif mode in {"healthy_display", "display_in_window"}:
                # The real ProjectionWidget stamps video_presented with its own
                # completed_ns and no emit_ns; frames painted after the cutoff
                # are read only now, then the writer's completion record.
                done = (helper.clock[0] + 1_000_000 if mode == "healthy_display"
                        else 3 * SECOND + 500_000_000)
                for event in ({"event": "video_presented", "frame": 9, "scheduled_ns": done - 1_000_000,
                               "completed_ns": done, "count": 9},
                              {"event": "telemetry_complete"}):
                    self.stdout.write(json.dumps(event) + "\n")
                self.stdout.flush()
            if mode not in {"forced", "unreaped"}:
                self.returncode = (-15 if mode == "owned_display" and self is helper.spawn[1]
                                   else 7 if mode == "exit7" else 0)

        def kill(self) -> None:
            if mode != "unreaped":
                self.returncode = -9

        def wait(self, timeout: float) -> None:
            if mode in {"wait", "crash", "display"} and self.returncode is None:
                self.drain()
                self.returncode = 7 if mode == "crash" else 0
                if mode == "display":
                    helper.spawn[1].returncode = 0
            super().wait(timeout)

    events = {}
    for second in range(1, 5):
        breach = mode == "breach" or (mode == "startup" and second == 1)
        lines = batch(second * SECOND, latency=250 if breach else 10, av=80 if breach else 1)
        if mode == "split":
            lines = [event for event in lines if event["event"] != "video_presented"]
        if mode != "inactive" and not (mode == "startup" and second == 1):
            lines += [{"event": "active", "startup_ms": 1}]
        if mode in {"display", "owned_display", "healthy_display", "display_in_window"}:
            lines += [helper.READY]
        events[second * SECOND] = [("receiver", json.dumps(event)) for event in lines]
    with (patch.object(collector, "EventParser", Parser),
          patch.object(collector, "_rss_mb", return_value=10.0),
          patch.object(collector, "_cpu_ticks", return_value=0)):
        managed = mode in {"display", "owned_display", "healthy_display", "display_in_window"}
        return helper.run_collect(helper.args_ns(display="display" if managed else None,
            no_display=not managed, duration_seconds=3, interval=1,
            startup_timeout_seconds=4), events, Process)


def not_qualifying(doc: dict) -> bool:
    """BLOCKED, or (v3) a FAIL whose only violations are signed A/V metrics.

    Collector fixtures emit no continuous audio, so under the v3 contract their
    A/V coverage is a measured FAIL (#137); every other gate must still behave
    exactly as it did under v2.
    """
    return doc["verdict"] == "BLOCKED" or (
        doc["verdict"] == "FAIL" and bool(doc["violations"])
        and all(v["metric"].startswith("av_") for v in doc["violations"]))


def test_drain_cannot_mutate_any_measurement_field() -> None:
    # Given identical samples, compare termination, grace-wait and malformed drains.
    baseline = virtual("baseline")
    fields = ("events", "invalid_telemetry", "video_telemetry", "samples", "video_evidence", "av_series",
              "active_projection_seconds", "startup_wait_seconds", "projection_failure")
    for mode in ("late", "wait", "malformed", "whole"):
        # When the actual collector seals then drains, all measurement exports stay equal.
        capture = virtual(mode)
        # The wireless audio gate evidence is the one deliberate exception
        # (#417 review round 6): the earliest media_timing at or after the
        # window end is its authoritative window-end reading, read after the
        # seal. It may only add proof (erring toward FAIL), never remove it.
        gate, base_gate = capture["events"].pop("audio_gate"), dict(baseline["events"]).pop("audio_gate")
        assert all(gate["proven"][key] >= value for key, value in base_gate["proven"].items()), mode
        capture["events"]["audio_gate"] = base_gate
        assert {key: capture[key] for key in fields} == {key: baseline[key] for key in fields}, mode
        assert not_qualifying(helper.result(capture, "3s")), mode


def test_late_activation_and_backdated_pair_cannot_heal() -> None:
    # Given no eligible active window or no video counterpart before cutoff.
    for mode in ("inactive", "split"):
        # When late active/counters/pairs are drained, absence remains absence.
        capture = virtual(mode)
        assert capture["active_projection_seconds"] == 0
        if mode == "inactive":
            assert capture["events"]["startup_ms"] is None
            assert capture["events"]["video_units"] == 4
        else:
            assert capture["events"]["av_sync_ms"] is None
        assert not_qualifying(helper.result(capture, "3s"))


def test_lifecycle_failures_remain_live() -> None:
    # Given late lifecycle failures, including successful unexpected display exit.
    for mode, metric in (("err", "terminal_errors"), ("exit7", "receiver_exit_code"),
                         ("crash", "crashes"), ("display", "display_survived"),
                         ("forced", "terminal_errors"), ("unreaped", "terminal_errors"),
                         ("breach", "audio_latency_ms")):
        # When cleanup completes, unchanged reporter FAIL precedence still applies.
        capture = virtual(mode)
        doc = helper.result(capture, "3s")
        assert doc["verdict"] == "FAIL", (mode, doc)
        assert metric in {item["metric"] for item in doc["violations"]}, mode
        if mode == "crash":
            assert capture["crashes"] == 1 and not capture["receiver_stopped_by_collector"]
        if mode == "exit7":
            assert capture["receiver_exit_code"] == 7 and capture["crashes"] == 0
        if mode in {"forced", "unreaped"}:
            assert capture["terminal_errors"] == [{"event": "err", "code": "receiver_cleanup_" +
                ("forced_kill" if mode == "forced" else "unreaped")}]
    owned = virtual("owned_display")
    assert owned["display_survived"] is True and owned["crashes"] == 0
    # #174: the shipped display traps SIGTERM and exits 0; an untrapped -15
    # return code is now a display_exit_code violation, while a healthy display
    # exiting 0 has no display_exit_code violation.
    assert owned["display_exit_code"] == -15
    assert "display_exit_code" in {v["metric"] for v in helper.result(owned, "3s")["violations"]}
    healthy = virtual("healthy_display")
    assert healthy["display_survived"] is True and healthy["display_exit_code"] == 0
    assert all(v["metric"].startswith("av_") for v in helper.result(healthy, "3s")["violations"])


def test_admitted_startup_peaks_are_not_reset_at_active_start() -> None:
    # Given startup-only breaches followed by lower active observations.
    capture = virtual("startup")
    # Then sealing retains cumulative peaks without subtracting at active start.
    assert capture["startup_wait_seconds"] == 2
    assert capture["events"]["audio_latency_ms"] == 250
    assert capture["events"]["av_sync_ms"] == 80
    assert helper.result(capture, "3s")["verdict"] == "FAIL"


def fixture(mode: str) -> None:
    """Finite real receiver child; only its SIGTERM handler emits late input."""
    def emit(events: list[dict]) -> None:
        for event in events:
            print(json.dumps(event), flush=True)

    def stop(signum, frame) -> None:
        emit([{"event": "sigterm_hook", "observed_ns": collector.time.monotonic_ns()}])
        if mode in {"late", "av75"}:
            emit(batch(5 * SECOND, latency=250, av=75 if mode == "av75" else 80))
            emit([{"event": "media_timing", "audio_scheduling_skew_ms": 300},
                  {"event": "decode_stats", "dropped": 77},
                  {"event": "video_sent", "units": 999}, {"event": "audio_chunks", "count": 888}])
        if mode == "err":
            emit([{"event": "err", "code": "shutdown-diagnostic"}])
        raise SystemExit(7 if mode == "exit7" else 0)

    signal.alarm(6)
    if mode != "signal":
        signal.signal(signal.SIGTERM, stop)
    emit(batch(SECOND, latency=250 if mode == "runtime" else 10))
    signal.pause()


def test_real_cli_shutdown() -> None:
    # Given a bounded executable HOST child in a private directory, no active claim.
    for mode in ("baseline", "late", "av75", "runtime", "err", "exit7", "signal"):
        with tempfile.TemporaryDirectory(prefix="perf-freeze-cli-") as tmp:
            receiver = Path(tmp) / "receiver"
            receiver.write_text("#!/bin/sh\nset -eu\nexec " + shlex.join(
                [sys.executable, "-B", str(Path(__file__).resolve()), "--fixture", mode]) + "\n")
            receiver.chmod(0o755)
            command = [sys.executable, "-B", str(ROOT / "tools/perf/aa_projection_collect.py"),
                       "--receiver", str(receiver), "--port", "synthetic-host", "--no-display",
                       "--duration-seconds", "1", "--startup-timeout-seconds", "1",
                       "--interval", "0.1", "--state-dir", tmp,
                       # Synthetic fixture receiver, not a CMake build: skip the build guard.
                       "--allow-unoptimized-build"]
            # When the real CLI reaches cutoff and sends SIGTERM, it must reap the child.
            with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
                try:
                    stdout, stderr = proc.communicate(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    proc.communicate(timeout=12)
                    raise
            assert proc.returncode == 0, stderr
            # The synthetic receiver is not a CMake build, so the build guard's
            # override notice and its build record are the only expected stderr
            # lines; no other diagnostics may appear.
            noise = [line for line in stderr.splitlines()
                     if not line.startswith(("warning: unoptimized_build:",
                                             "build: CMAKE_BUILD_TYPE="))]
            assert not noise, noise
            capture = json.loads(stdout)
            doc = helper.result(capture, "1s")
            log = [json.loads(line) for line in (Path(tmp) / "receiver.log").read_text().splitlines()]
            if mode != "signal":
                marker = next(event["observed_ns"] for event in log if event["event"] == "sigterm_hook")
                assert marker > capture["monotonic_origin_ns"] + capture["samples"][-1]["t_ns"]
            if mode in {"late", "av75"}:
                assert any(event.get("audio_latency_ms") == 250 for event in log)
                assert any(event.get("units") == 999 for event in log)
                assert any(event.get("count") == 888 for event in log)
                assert any(event.get("completed_ns") == 5 * SECOND +
                           (75 if mode == "av75" else 80) * 1_000_000 for event in log)
            expected = (250 if mode == "runtime" else 10, 1, 2, 3)
            actual = tuple(capture["events"][key] for key in
                           ("audio_latency_ms", "av_sync_ms", "audio_scheduling_skew_ms", "frame_drops"))
            assert actual == expected, (mode, actual)
            assert capture["events"]["video_units"] == capture["events"]["audio_chunks"] == 1
            assert capture["active_projection_seconds"] == 0
            if mode in {"baseline", "late", "av75"}:
                assert not_qualifying(doc), (mode, doc["verdict"])
            else:
                assert doc["verdict"] == "FAIL", mode
            assert doc["qualification_status"] == "INCOMPLETE"
            print("CLI", mode, actual, doc["verdict"], flush=True)



def test_late_in_window_sample_counts_at_its_emission_time() -> None:
    # Given: a 250 ms sample emitted inside the window but read only at drain.
    capture = virtual("in_window")
    # Then: it is counted (its emission time is inside the window), never
    # silently replaced by the in-window 10 ms samples.
    assert capture["events"]["audio_latency_ms"] == 250, capture["events"]
    # And: the same sample without an emission stamp makes the metric invalid.
    capture = virtual("unstamped")
    assert {"audio_latency_ms", "late_in_window_telemetry"} <= set(capture["invalid_telemetry"]), \
        capture["invalid_telemetry"]


def test_post_window_display_frames_leave_a_healthy_capture_valid() -> None:
    # Given: a clean managed-display run whose display paints frames after the
    # window closed; ProjectionWidget stamps them with completed_ns only.
    capture = virtual("healthy_display")
    # Then: those frames are outside the measurement, so nothing is invalid
    # and the capture qualifies exactly as its in-window evidence says.
    assert capture["invalid_telemetry"] == [], capture["invalid_telemetry"]
    assert capture["events"]["av_sync_ms"] == 1, capture["events"]
    assert helper.result(capture, "3s")["metrics"]["av_sync_ms"]["value"] == 1
    # And at the gate: a soak whose evidence passes v3 still PASSes with this
    # capture's validity verdict (the fixture above has no continuous audio).
    import test_v3_av_contract as v3
    soak = v3.v3(1800)
    soak["invalid_telemetry"] = capture["invalid_telemetry"]
    doc = v3.result(soak)
    assert doc["verdict"] == "PASS", (doc["violations"], doc["blocked_on"])
    # And: a frame painted inside the window but read only at shutdown cannot
    # join the frozen A/V pairing, so A/V stays fail-closed.
    capture = virtual("display_in_window")
    assert {"av_sync_ms", "late_in_window_telemetry"} <= set(capture["invalid_telemetry"]), \
        capture["invalid_telemetry"]


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--fixture":
        fixture(sys.argv[2])
    else:
        tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
        for test in tests:
            test()
        print(f"PASS {len(tests)} measurement freeze tests")
