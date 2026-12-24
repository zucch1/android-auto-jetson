# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B -m unittest discover -s tests/wired_qa -v
"""#137 drive smoke: analyzer, pass/fail logic and the soak gate, on fixture logs.

The fixture lines copy the shape of the live receiver/display logs (2026-11-16
A26 runs) with synthetic times; they carry no phone identifiers.
"""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SMOKE = ROOT / "tools" / "wired-qa" / "aa_drive_smoke.py"
LAUNCHER = ROOT / "tools" / "perf" / "aa-projection-perf.sh"
COLLECTOR = ROOT / "tools" / "perf" / "aa_projection_collect.py"
PERF_FAKE_RECEIVER = ROOT / "tests" / "perf" / "fixtures" / "wired_perf" / "fake_receiver.py"
sys.path.insert(0, str(SMOKE.parent))
import aa_drive_smoke as smoke  # noqa: E402

S = 10**9
ACTIVE = 1_000 * S
LOG_COMPLETE = {"event": "log_complete", "runtime_dropped": 0, "state_overflow": 0,
                "media_rate_limited": 0, "media_backpressure": 0, "shutdown_dropped": 0,
                "max_delivery_lag_ms": 1}


class Run:
    """Writes one runner output directory (receiver.log, display.log, idr-events.jsonl, run.json)."""

    def __init__(self, fps: int = 30, painted_fps: float | None = None, duration: int = 600,
                 width: int = 1280, height: int = 720, arrival_fps: float | None = None):
        self.fps, self.duration = fps, duration
        self.first = ACTIVE + 2 * S
        self.receiver = ["Opening in BLOCKING MODE ",
                         {"event": "ready"}, {"event": "active", "emit_ns": ACTIVE},
                         {"event": "video_profile", "width": width, "height": height, "fps": fps,
                          "codec": "h264"}]
        self.display: list = [{"event": "ready"}]
        self.stamped: list = []
        self.run = {"duration_s": duration, "active_ns": ACTIVE,
                    "window_end_ns": self.first + duration * S + int(smoke.DRAIN_ALLOWANCE_S * S),
                    "receiver_alive_at_end": True, "display_alive_at_end": True,
                    "receiver_exit": 0, "display_exit": 0}
        rate = painted_fps if painted_fps is not None else fps
        arrive_rate = arrival_fps if arrival_fps is not None else fps
        count = int((duration + 1) * rate)
        arrive_count = int((duration + 1) * arrive_rate)
        self.arrivals = [self.first + int(i * S / arrive_rate) for i in range(arrive_count)]
        if painted_fps is not None and count <= arrive_count and count > 0:
            self.paints = [self.arrivals[int(i * arrive_count / count)] for i in range(count)]
        else:
            self.paints = [self.first + int(i * S / rate) for i in range(count)]
        self.paint_delay_ns = 0
        self.dropped_before_ipc: set[int] = set()
        self.emit_ingress_summary = True
        self.include_continuous_motion = True
        # Media plays for the whole drive by default with a constant +12 ms skew.
        self.media_on, self.skew_ms = True, (lambda at_s: 12.0)
        self.audio_from_s, self.audio_until_s = -1.0, None
        # Both writers prove their logs complete unless a case says otherwise.
        self.receiver_tail: list = [LOG_COMPLETE]
        self.display_tail: list = [{"event": "telemetry_complete"}]
        self.drop_audio_at_s: float | None = None
        self.write_sidecar = True

    def freeze(self, at_s: float, seconds: float) -> "Run":
        lo, hi = self.first + int(at_s * S), self.first + int((at_s + seconds) * S)
        self.paints = [t for t in self.paints if not lo <= t < hi]
        return self

    def stall_arrivals(self, at_s: float, seconds: float) -> "Run":
        lo, hi = self.first + int(at_s * S), self.first + int((at_s + seconds) * S)
        self.arrivals = [t for t in self.arrivals if not lo <= t < hi]
        self.paints = [t for t in self.paints if not lo <= t < hi]
        return self

    def idr(self, source: str, at_s: float, seconds: float | None, latency_ms: int | None = None,
            delay_ns: int = 0):
        start = self.first + int(at_s * S)
        self.stamped.append({"observed_ns": start + delay_ns, "event": {
            "event": "idr_requested", "source": source, "reason": "waiting_idr", "emit_ns": start}})
        if seconds is not None:
            self.stamped.append({"observed_ns": start + int(seconds * S) + delay_ns, "event": {
                "event": "idr_recovered", "source": source,
                "latency_ms": latency_ms if latency_ms is not None else int(seconds * 1000),
                "episode_requests": 1, "total_requests": 1, "emit_ns": start + int(seconds * S)}})
        return self

    def no_media(self) -> "Run":
        self.media_on = False
        return self

    def skew(self, function) -> "Run":
        """Signed skew (ms) of the frame painted ``at_s`` seconds after first paint."""
        self.skew_ms = function
        return self

    def audio(self, from_s: float, until_s: float | None) -> "Run":
        """Audio slots only between these offsets from first paint."""
        self.audio_from_s, self.audio_until_s = from_s, until_s
        return self

    def write(self, directory: Path) -> Path:
        # Audio playback delay is 10 ms, video delay 10 ms + skew: signed skew = skew.
        frame_by_t = {t: idx + 1 for idx, t in enumerate(self.arrivals)}
        display = list(self.display)
        fallback_frame = len(self.arrivals) + 1
        for t in self.paints:
            if t in self.dropped_before_ipc:
                continue
            frame = frame_by_t.get(t)
            if frame is None:
                frame = fallback_frame
                fallback_frame += 1
            paint_t = t + self.paint_delay_ns
            delay = 10_000_000 + int(self.skew_ms((paint_t - self.first) / S) * 1e6)
            display.append({"event": "video_presented", "frame": frame, "scheduled_ns": paint_t - delay,
                            "completed_ns": paint_t, "count": 1})
        receiver = list(self.receiver)
        for idx, t in enumerate(self.arrivals):
            frame = idx + 1
            receiver.append({"event": "video_ingress", "frame": frame, "observed_ns": t})
            if t not in self.dropped_before_ipc:
                receiver.append({"event": "video_ipc_send", "frame": frame, "observed_ns": t,
                                 "timestamp_ns": t, "payload_bytes": 4096})
        if self.media_on and self.paints:
            slot = 42_666_666
            start = self.first + int(self.audio_from_s * S)
            stop = (self.first + int(self.audio_until_s * S) if self.audio_until_s is not None
                    else self.paints[-1] + self.paint_delay_ns)
            drop_at = (self.first + int(self.drop_audio_at_s * S)
                       if self.drop_audio_at_s is not None else None)
            while start < stop:
                if drop_at is None or not start <= drop_at < start + slot:
                    receiver.append({"event": "audio_write_completed", "scheduled_ns": start,
                                     "scheduled_end_ns": start + slot, "completed_ns": start,
                                     "presented_ns": start + 10_000_000})
                start += slot
        # The raw logs carry every IDR line (the runner writes each line to its
        # log and, as it arrives, to the sidecar).
        for item in sorted(self.stamped, key=lambda x: x["observed_ns"]):
            event = item["event"]
            (receiver if event.get("source") == "producer" else display).append(event)
        if self.emit_ingress_summary and self.arrivals:
            receiver.append({"event": "video_ingress_summary", "frames": len(self.arrivals)})
        receiver += self.receiver_tail
        display += self.display_tail
        for name, lines in (("receiver.log", receiver), ("display.log", display)):
            (directory / name).write_text("\n".join(
                line if isinstance(line, str) else json.dumps(line, separators=(",", ":"))
                for line in lines) + "\n")
        if self.write_sidecar:
            (directory / "idr-events.jsonl").write_text(
                "".join(json.dumps(x) + "\n" for x in self.stamped))
        run_doc = dict(self.run)
        if self.include_continuous_motion and "continuous_motion_phase" not in run_doc and self.duration > 0:
            drive_start = self.paints[0] + self.paint_delay_ns if self.paints else self.first
            p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(drive_start, self.duration)
            if p_end > p_start:
                phase_s = (p_end - p_start) / S
                drags = max(1, int(phase_s * 2))
                step_ns = (p_end - p_start) // (drags + 1)
                run_doc["continuous_motion_phase"] = {
                    "start_ns": p_start,
                    "end_ns": p_end,
                    "duration_s": phase_s,
                    "drags": drags,
                    "drag_ns": [p_start + (i + 1) * step_ns for i in range(drags)],
                }
        (directory / "run.json").write_text(json.dumps(run_doc))
        return directory


def criterion(result: dict, name: str) -> dict:
    return next(c for c in result["criteria"] if c["name"] == name)


def even_drags(start_ns: int, end_ns: int, count: int) -> list[int]:
    """``count`` evenly spaced completed drag timestamps strictly inside (start_ns, end_ns)."""
    step = (end_ns - start_ns) // (count + 1)
    return [start_ns + (i + 1) * step for i in range(count)]


class AnalyzerTests(unittest.TestCase):
    def analyze(self, run: Run) -> dict:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-") as directory:
            return smoke.analyze_dir(run.write(Path(directory)))

    def test_offline_cli_labels_success_without_wireless_link_or_cleanup_evidence(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-offline-") as directory:
            run = Run(duration=60)
            run.run["transport"] = "wireless"
            run.receiver[2] = {"kind": "session_state_changed", "session": 1, "mono_ns": ACTIVE,
                               "to_state": "active", "transport": "wireless"}
            out = run.write(Path(directory))
            result = subprocess.run([sys.executable, "-B", str(SMOKE), "analyze", str(out)],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stdout.splitlines()[0], "drive smoke: OFFLINE_ONLY")

    def test_healthy_default_profile_passes_every_window(self) -> None:
        # Given ten minutes of 720p30 painting at the negotiated rate.
        result = self.analyze(Run())
        # Then the 59 windows after the 10 s startup grace pass the arrival-relative
        # delivery ratio and arrival floor, and the signed A/V contract passes.
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        self.assertEqual((fps["windows"], fps["expected_windows"], fps["delivery_min_ratio"],
                          fps["arrival_floor_fps"]), (59, 59, 0.95, 7.5))
        self.assertAlmostEqual(fps["min_delivery_ratio"], 1.0, places=3)
        self.assertAlmostEqual(fps["min_arrival_fps"], 30.0, places=3)
        self.assertAlmostEqual(fps["min_fps"], 30.0, places=3)
        av = criterion(result, "av_signed_contract")
        self.assertTrue(av["passed"], av)
        self.assertAlmostEqual(av["coverage"], 1.0, places=3)
        self.assertAlmostEqual(av["signed_p50_ms"], 12.0, places=3)

    def test_dropped_audio_slot_cannot_turn_an_av_fail_into_a_pass(self) -> None:
        # Review probe (#90): a 152 ms excursion fails the signed contract with
        # the full stream...
        def spike(at_s: float) -> float:
            return 152.0 if 15.0 <= at_s < 15.04 else 12.0
        full = Run(duration=30).skew(spike)
        self.assertEqual(self.analyze(full)["verdict"], "FAIL")
        self.assertFalse(criterion(self.analyze(full), "av_signed_contract")["passed"])
        # ...and removing only the offending audio slot, with the receiver's
        # real-format media-drop summary, must never read as a PASS.
        probe = Run(duration=30).skew(spike)
        probe.drop_audio_at_s = 15.02
        probe.receiver_tail = [{"event": "media_telemetry_dropped", "rate_limited": 0, "backpressure": 1},
                               dict(LOG_COMPLETE, media_backpressure=1)]
        result = self.analyze(probe)
        self.assertEqual(result["verdict"], "BLOCKED", result["criteria"])
        self.assertIn("av_signed_contract:media_telemetry_lost", result["blocked_on"])

    def test_delayed_active_cannot_clip_an_idr_episode(self) -> None:
        # Review 4 probe (#90): a source-stamped 2 s IDR episode right after
        # first paint FAILs with a prompt activation...
        prompt = Run(duration=30).idr("consumer", 0.0, 2.0)
        self.assertEqual(self.analyze(prompt)["verdict"], "FAIL")
        # ...and the same episode with the `active` line delivered 4 s late
        # (the runner's arrival anchor) is still a 2 s FAIL: the window is
        # anchored at the record's own emit_ns.
        late = Run(duration=30).idr("consumer", 0.0, 2.0)
        late.run["active_ns"] = ACTIVE + 4 * S
        result = self.analyze(late)
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        idr = criterion(result, "waiting_idr_max")
        self.assertFalse(idr["passed"])
        self.assertAlmostEqual(idr["longest_s"], 2.0, places=3)

    def test_unstamped_active_is_blocked(self) -> None:
        run = Run(duration=30)
        run.receiver[2] = {"event": "active"}
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "BLOCKED", result["criteria"])
        self.assertIn("waiting_idr_max:active_unstamped", result["blocked_on"])

    def test_startup_keyframe_wait_is_measured_from_video_start(self) -> None:
        run = Run(duration=30)
        # A wait already open at video start must not set the measurement's origin.
        run.idr("producer", -3.5, 2.25, delay_ns=2 * S)
        run.receiver.extend([
            {"event": "video_start", "emit_ns": ACTIVE - S},
            {"event": "video_start", "emit_ns": ACTIVE + S // 4},
        ])
        run.idr("consumer", -2.0, 0.5)
        run.idr("producer", 3.0, 0.9)
        result = self.analyze(run)
        self.assertEqual(result["measured"]["startup_keyframe_wait_s"], 1.75)
        self.assertAlmostEqual(criterion(result, "waiting_idr_max")["longest_s"], 0.9)
        self.assertEqual(result["verdict"], "PASS")

    def test_startup_keyframe_wait_uses_a_legacy_opener(self) -> None:
        run = Run(duration=30).idr("producer", -1.75, 0.5)
        run.stamped[0]["event"].update(event="idr_wait_started", reason="video_start")
        result = self.analyze(run)
        self.assertEqual(result["measured"]["startup_keyframe_wait_s"], 0.5)

    def test_startup_keyframe_wait_requires_both_source_stamps_within_cutoff(self) -> None:
        start = {"event": "video_start", "emit_ns": ACTIVE}
        recovered = {"event": "idr_recovered", "source": "producer", "emit_ns": ACTIVE + S}
        for records, cutoff in (
            ([recovered], ACTIVE + S),
            ([start, {**recovered, "emit_ns": None}], ACTIVE + S),
            ([start, recovered], ACTIVE + S - 1),
        ):
            with self.subTest(records=records, cutoff=cutoff):
                self.assertIsNone(smoke.startup_keyframe_wait_s(records, cutoff))

    def test_missing_idr_sidecar_is_blocked(self) -> None:
        # Review 4 probe (#90): removing only idr-events.jsonl (both IDR events
        # and the completion markers stay in the logs) must never PASS...
        run = Run(duration=30).idr("consumer", 5.0, 0.5)
        run.write_sidecar = False
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "BLOCKED", result["criteria"])
        self.assertIn("waiting_idr_max:idr_sidecar_missing", result["blocked_on"])
        # ...and a missing sidecar cannot hide a 2 s episode the logs show.
        failing = Run(duration=30).idr("consumer", 5.0, 2.0)
        failing.write_sidecar = False
        self.assertNotEqual(self.analyze(failing)["verdict"], "PASS")

    def test_missing_sidecar_keeps_a_confirmed_idr_failure_failed(self) -> None:
        # Review 5 (#90): complete raw logs confirm a 2.5 s recovered episode.
        # The sidecar only adds what the runner saw; its absence cannot shorten
        # an episode both complete logs show, so the failure stays FAIL.
        failing = Run(duration=30).idr("producer", 5.0, 2.5)
        failing.write_sidecar = False
        result = self.analyze(failing)
        self.assertEqual(result["verdict"], "FAIL", result.get("blocked_on"))
        self.assertIs(criterion(result, "waiting_idr_max")["passed"], False)
        self.assertNotIn("inconclusive", criterion(result, "waiting_idr_max"))

    def test_unresolved_wait_with_every_request_failed_fails(self) -> None:
        # The consumer logs the wait transition itself (idr_wait_started); no
        # request ever succeeded and the wait never recovered.
        run = Run(duration=30)
        start = run.first + 10 * S
        run.stamped.append({"observed_ns": start, "event": {
            "event": "idr_wait_started", "source": "consumer", "reason": "decode_awaiting_idr",
            "emit_ns": start}})
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        self.assertFalse(criterion(result, "waiting_idr_max")["passed"])

    def test_delayed_idr_records_are_timed_at_emission(self) -> None:
        # Given a 2 s producer episode inside the drive whose two records both
        # reached the runner only after the cutoff (stdout backpressure).
        run = Run(duration=30)
        cutoff_s = 30.5
        run.idr("producer", 26, 2, delay_ns=int((cutoff_s + 3 - 26) * S))
        result = self.analyze(run)
        idr = criterion(result, "waiting_idr_max")
        # Then the episode still counts at its emission times: 2 s > 1 s limit.
        self.assertFalse(idr["passed"], idr)
        self.assertAlmostEqual(idr["longest_s"], 2.0, places=3)
        self.assertEqual(result["verdict"], "FAIL")

    def test_unstamped_idr_records_are_inconclusive(self) -> None:
        run = Run(duration=30)
        run.idr("producer", 10, 0.1)
        for item in run.stamped:
            del item["event"]["emit_ns"]
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "BLOCKED")
        self.assertIn("waiting_idr_max:idr_events_unstamped", result["blocked_on"])

    def test_logs_without_completion_proof_never_pass(self) -> None:
        for tail in ("receiver", "display"):
            with self.subTest(missing=tail):
                run = Run(duration=30)
                setattr(run, tail + "_tail", [])
                self.assertEqual(self.analyze(run)["verdict"], "BLOCKED")

    def test_confirmed_failure_survives_unrelated_loss(self) -> None:
        # Given a painted freeze (display evidence) and lost receiver media.
        run = Run(duration=60).freeze(30, 1.2)
        run.receiver_tail = [dict(LOG_COMPLETE, media_backpressure=3)]
        result = self.analyze(run)
        # Then the confirmed fps failure stays FAIL, not a downgraded BLOCKED.
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])

    def test_lost_receiver_state_records_block_instead_of_judging(self) -> None:
        # Given a run that would PASS, but whose receiver lost state records
        # under a stalled stdout (#90 review: video_profile, idr_*, and
        # session_state_changed feed the criteria).
        run = Run()
        run.receiver.append({"event": "runtime_log_dropped", "backpressure": 4, "state_overflow": 1})
        result = self.analyze(run)
        # Then neither PASS nor FAIL is evidenced: BLOCKED.
        self.assertEqual(result["verdict"], "BLOCKED", result)
        self.assertIn("no_session_drop:receiver_state_log_lost", result["blocked_on"])
        self.assertIn("waiting_idr_max:receiver_state_log_lost", result["blocked_on"])

    def test_droppable_runtime_loss_alone_keeps_the_verdict(self) -> None:
        run = Run()
        run.receiver.append({"event": "runtime_log_dropped", "backpressure": 4, "state_overflow": 0})
        run.receiver_tail = [dict(LOG_COMPLETE, runtime_dropped=4)]
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        self.assertFalse(result["log_integrity"]["receiver"]["state_lost"])

    def test_one_second_freeze_fails_its_window(self) -> None:
        # Given a 1.2 s paint gap 305 s into the drive (the #134 shape).
        result = self.analyze(Run().freeze(305.0, 1.2))
        # Then exactly that window falls below 90 % of 30 fps.
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [300])

    def test_startup_grace_covers_window_zero_only(self) -> None:
        # Given the 2026-11-16 A26 startup shape: the phone encoder pauses just
        # after the first frame, leaving 26.4 fps in that 10 s window.
        early = self.analyze(Run().freeze(0.1, 1.2))
        # Then the fps startup grace excludes it...
        self.assertEqual(early["verdict"], "PASS", early["criteria"])
        self.assertEqual(criterion(early, "painted_fps_per_window")["startup_grace_s"], 10)
        # ...but the same dip in window 5 (50-60 s) fails.
        later = self.analyze(Run().freeze(50.1, 1.2))
        self.assertEqual(later["verdict"], "FAIL")
        self.assertEqual([w["start_offset_s"] for w in
                          criterion(later, "painted_fps_per_window")["failing_windows"]], [50])

    def test_other_criteria_still_cover_the_grace(self) -> None:
        # Given a 1.5 s waiting_idr episode inside the fps grace.
        result = self.analyze(Run().idr("consumer", 2.0, 1.5))
        # Then it still fails the run.
        self.assertFalse(criterion(result, "waiting_idr_max")["passed"])

    def test_sixty_fps_profile_painting_fifty_fails(self) -> None:
        # Given a 60 fps source where the display paints only 50 fps (83.3% delivery).
        result = self.analyze(Run(fps=60, arrival_fps=60, painted_fps=50, width=1920, height=1080))
        fps = criterion(result, "painted_fps_per_window")
        self.assertFalse(fps["passed"])
        self.assertEqual(fps["delivery_min_ratio"], 0.95)
        self.assertLess(fps["min_delivery_ratio"], 0.95)
        self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")

    def test_46_fps_source_fully_presented_at_60_fps_passes(self) -> None:
        # Issue #85: a 1080p60 run where the phone sends 46 fps and the display
        # presents every arrived frame passes the arrival-relative gate.
        result = self.analyze(Run(fps=60, arrival_fps=46, painted_fps=46, width=1920, height=1080))
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        self.assertTrue(fps["passed"], fps)
        self.assertGreaterEqual(fps["min_delivery_ratio"], smoke.PAINTED_DELIVERY_MIN_RATIO)
        self.assertAlmostEqual(fps["min_fps"], 46.0, places=2)
        self.assertAlmostEqual(fps["min_arrival_fps"], 46.0, places=2)

    def test_60_fps_source_with_10_percent_presentation_loss_fails(self) -> None:
        # Issue #85: a 60 fps source with 10% presentation loss (54 painted / 60 arrived)
        # fails the 95% arrival-relative delivery gate.
        result = self.analyze(Run(fps=60, arrival_fps=60, painted_fps=54, width=1920, height=1080))
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        self.assertFalse(fps["passed"])
        self.assertAlmostEqual(fps["min_delivery_ratio"], 0.9, places=3)
        self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")

    def test_stalled_window_fails_even_when_all_arrivals_presented(self) -> None:
        # A window whose arrivals fall below ARRIVAL_FPS_MIN_RATIO (25% of negotiated)
        # fails as arrival_below_floor, never as a vacuous 100% delivery pass.
        for stall_s, expect_ratio in ((8.0, 1.0), (10.0, None)):
            with self.subTest(stall_s=stall_s):
                run = Run(fps=60, arrival_fps=60, painted_fps=60, duration=60,
                          width=1920, height=1080).stall_arrivals(30.0, stall_s)
                result = self.analyze(run)
                fps = criterion(result, "painted_fps_per_window")
                self.assertEqual(result["verdict"], "FAIL", result["criteria"])
                self.assertFalse(fps["passed"])
                self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [30])
                self.assertEqual(fps["failing_windows"][0]["reason"], "arrival_below_floor")
                self.assertEqual(fps["failing_windows"][0]["delivery_ratio"], expect_ratio)

    def test_result_json_fields_and_continuous_motion_arrival_fps(self) -> None:
        # Report arrival fps per window, painted fps per window, delivery ratios,
        # and the continuous-motion phase's source arrival rate (all non-gating).
        run = Run(fps=60, arrival_fps=46, painted_fps=46, duration=600, width=1920, height=1080)
        p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(run.first, run.duration)
        # Replace the last 60 s with a 58 fps source fully presented.
        keep_a = [t for t in run.arrivals if t < p_start or t >= p_end]
        keep_p = [t for t in run.paints if t < p_start or t >= p_end]
        burst = [p_start + int(i * S / 58) for i in range(int(60 * 58))]
        run.arrivals = sorted(keep_a + burst)
        run.paints = sorted(keep_p + burst)
        run.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0, "drags": 120,
            "drag_ns": even_drags(p_start, p_end, 120),
        }
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        measured = result["measured"]
        self.assertEqual(len(measured["painted_fps_windows"]), 59)
        self.assertEqual(len(measured["arrival_fps_windows"]), 59)
        self.assertEqual(len(measured["delivery_ratio_windows"]), 59)
        self.assertAlmostEqual(measured["arrival_fps"], (540 * 46 + 60 * 58) / 600, places=0)
        self.assertAlmostEqual(measured["continuous_motion_arrival_fps"], 58.0, places=1)
        self.assertAlmostEqual(measured["continuous_motion_duration_s"], 60.0, places=2)

    def test_lost_receiver_media_blocks_passing_delivery_ratio(self) -> None:
        # Lost video_ingress records could hide a delivery-ratio failure, so a
        # passing fps criterion with receiver media loss is BLOCKED, never PASS.
        run = Run(duration=60)
        run.receiver_tail = [dict(LOG_COMPLETE, media_backpressure=2)]
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "BLOCKED", result["criteria"])
        self.assertIn("painted_fps_per_window:media_telemetry_lost", result["blocked_on"])

    def test_p2_1_pre_ipc_receiver_drops_fail_delivery_ratio(self) -> None:
        # P2-1 regression: 1080p60 where 36 of 600 frames in one window are
        # dropped in VideoOutlet BEFORE IPC send (only 564 video_ipc_send and
        # 564 video_presented), with a 600 ms IDR recovery passing waiting_idr_max.
        run = Run(fps=60, arrival_fps=60, painted_fps=60, duration=60, width=1920, height=1080)
        lo = run.first + 30 * S
        window_arrivals = [t for t in run.arrivals if lo <= t < lo + 10 * S]
        self.assertEqual(len(window_arrivals), 600)
        run.dropped_before_ipc = set(window_arrivals[:36])
        run.idr("producer", 30.0, 0.6)
        run.receiver.append({"event": "video_dropped", "reason": "waiting_idr", "count": 36})
        result = self.analyze(run)
        fps = criterion(result, "painted_fps_per_window")
        self.assertTrue(criterion(result, "waiting_idr_max")["passed"])
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        self.assertFalse(fps["passed"])
        self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [30])
        self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")
        self.assertAlmostEqual(fps["failing_windows"][0]["delivery_ratio"], 564 / 600, places=4)

    def test_p2_2_six_second_freeze_during_continuous_motion_fails(self) -> None:
        # P2-2 regression: 720p30 with 6 s of video silence inside one
        # continuous-motion window. The other 4 s deliver 12 fps (> 7.5 floor)
        # with 100% delivery ratio, yet the continuous-motion gap bound MUST FAIL.
        run = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(run.first, run.duration)
        run.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 30.0, "drags": 60,
            "drag_ns": even_drags(p_start, p_end, 60),
        }
        # Healthy control passes.
        healthy = self.analyze(run)
        self.assertEqual(healthy["verdict"], "PASS", healthy["criteria"])
        self.assertLess(criterion(healthy, "painted_fps_per_window")["continuous_motion_max_gap_s"],
                        smoke.CONTINUOUS_MOTION_MAX_GAP_S)
        # 6 s silence inside window [30 s, 40 s): 12 fps > 7.5 floor, 100% delivery.
        frozen = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
        frozen.run["continuous_motion_phase"] = dict(run.run["continuous_motion_phase"])
        result = self.analyze(frozen)
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        self.assertFalse(fps["passed"])
        self.assertGreaterEqual(fps["continuous_motion_max_gap_s"], 6.0)
        self.assertEqual(fps["failing_windows"][0]["reason"], "continuous_motion_gap")
        self.assertGreaterEqual(fps["failing_windows"][0]["arrival_fps"], 7.5)
        self.assertEqual(fps["failing_windows"][0]["delivery_ratio"], 1.0)
        # A 1.5 s freeze straddling a 10 s window boundary ([39.25 s, 40.75 s)) also fails.
        straddle = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(39.25, 1.5)
        straddle.run["continuous_motion_phase"] = dict(run.run["continuous_motion_phase"])
        straddle_res = self.analyze(straddle)
        self.assertEqual(straddle_res["verdict"], "FAIL", straddle_res["criteria"])
        self.assertGreaterEqual(
            criterion(straddle_res, "painted_fps_per_window")["continuous_motion_max_gap_s"], 1.5)

    def test_p2_3_window_boundary_delay_and_superseded_frames_fail(self) -> None:
        # P2-3 regression: 1080p60 with 20 ms send-to-paint delay and 31 superseded
        # frames in one 600-frame window. Independent bucketing would credit spillover
        # paints from the prior window (570/600 = 0.95 -> PASS); matching by frame
        # identity scores only the 569 painted arrivals of that window -> FAIL.
        run = Run(fps=60, arrival_fps=60, painted_fps=60, duration=60, width=1920, height=1080)
        run.paint_delay_ns = 20_000_000
        lo = run.first + 30 * S
        window_arrivals = [t for t in run.arrivals if lo <= t < lo + 10 * S]
        self.assertEqual(len(window_arrivals), 600)
        superseded = set(window_arrivals[10:41])  # 31 frames superseded mid-window
        run.paints = [t for t in run.paints if t not in superseded]
        result = self.analyze(run)
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(result["verdict"], "FAIL", result["criteria"])
        self.assertFalse(fps["passed"])
        self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [30])
        self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")
        self.assertAlmostEqual(fps["failing_windows"][0]["delivery_ratio"], 569 / 600, places=4)
        # Duplicate video_presented for the same frame ID cannot mask superseded frames.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-dup-") as directory:
            out = run.write(Path(directory))
            disp_lines = (out / "display.log").read_text().splitlines()
            first_pres = next(l for l in disp_lines if '"event":"video_presented"' in l)
            # Duplicate one presented frame 5 times before telemetry_complete.
            disp_lines = disp_lines[:-1] + [first_pres] * 5 + disp_lines[-1:]
            (out / "display.log").write_text("\n".join(disp_lines) + "\n")
            dup_res = smoke.analyze_dir(out)
            self.assertEqual(dup_res["verdict"], "FAIL", dup_res["criteria"])

    def test_p2_4_corrupted_or_missing_ingress_logs_block_never_pass(self) -> None:
        # P2-4 regression: a 1 s paint freeze is FAIL; corrupting 60 receiver
        # arrival records while keeping clean log_complete MUST BLOCK, never PASS.
        base_fail = Run(fps=60, arrival_fps=60, painted_fps=60, duration=60,
                        width=1920, height=1080).freeze(30.0, 1.0)
        self.assertEqual(self.analyze(base_fail)["verdict"], "FAIL")

        # (a) 60 malformed JSON video_ingress lines in receiver.log.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-corrupt-") as directory:
            out = base_fail.write(Path(directory))
            lines = (out / "receiver.log").read_text().splitlines()
            corrupted = 0
            for i, line in enumerate(lines):
                if '"event":"video_ingress"' in line and corrupted < 60:
                    lines[i] = line[:25]  # truncated invalid JSON
                    corrupted += 1
            self.assertEqual(corrupted, 60)
            (out / "receiver.log").write_text("\n".join(lines) + "\n")
            res = smoke.analyze_dir(out)
            self.assertEqual(res["verdict"], "BLOCKED", res)
            self.assertIn("painted_fps_per_window:receiver_log_malformed", res["blocked_on"])

        # (b) 60 video_ingress lines cleanly deleted (reconciled against summary counter).
        with tempfile.TemporaryDirectory(prefix="drive-smoke-delete-") as directory:
            out = base_fail.write(Path(directory))
            lines = (out / "receiver.log").read_text().splitlines()
            deleted = 0
            kept = []
            for line in lines:
                if '"event":"video_ingress"' in line and deleted < 60:
                    deleted += 1
                    continue
                kept.append(line)
            self.assertEqual(deleted, 60)
            (out / "receiver.log").write_text("\n".join(kept) + "\n")
            res = smoke.analyze_dir(out)
            self.assertEqual(res["verdict"], "BLOCKED", res)
            self.assertIn("painted_fps_per_window:ingress_count_mismatch", res["blocked_on"])

        # (c) Missing video_ingress_summary blocks.
        no_summary = Run(duration=60)
        no_summary.emit_ingress_summary = False
        res_no_sum = self.analyze(no_summary)
        self.assertEqual(res_no_sum["verdict"], "BLOCKED", res_no_sum)
        self.assertIn("painted_fps_per_window:ingress_summary_missing", res_no_sum["blocked_on"])

        # (d) Structurally malformed video_ingress JSON field blocks.
        bad_field = Run(duration=60)
        bad_field.receiver.append({"event": "video_ingress", "frame": "bad", "observed_ns": ACTIVE})
        res_bad = self.analyze(bad_field)
        self.assertEqual(res_bad["verdict"], "BLOCKED", res_bad)
        self.assertIn("painted_fps_per_window:receiver_log_malformed", res_bad["blocked_on"])

    def test_p3_2_zero_scored_windows_is_unscored_not_pass(self) -> None:
        # P3-2 regression: a 19 s diagnostic has 0 full 10 s windows after the 10 s
        # startup grace and must report an explicit unscored BLOCKED result, not PASS.
        res = self.analyze(Run(duration=19))
        fps = criterion(res, "painted_fps_per_window")
        self.assertEqual(res["verdict"], "BLOCKED", res)
        self.assertIsNone(fps["passed"])
        self.assertEqual(fps["reason"], "no_scored_windows")
        self.assertEqual((fps["windows"], fps["expected_windows"]), (0, 0))
        self.assertIn("painted_fps_per_window:no_scored_windows", res["blocked_on"])
        # A confirmed failure on another criterion still fails the run.
        fail_res = self.analyze(Run(duration=19).idr("consumer", 2.0, 2.0))
        self.assertEqual(fail_res["verdict"], "FAIL", fail_res)

    def test_short_drive_av_without_scored_window_is_unscored_not_fail(self) -> None:
        # #332 review P3: a 12 s drive has no full 5 s window after the 10 s
        # A/V startup grace. With healthy skew it must stay BLOCKED, not FAIL.
        res = self.analyze(Run(duration=12))
        av = criterion(res, "av_signed_contract")
        self.assertEqual(res["verdict"], "BLOCKED", res)
        self.assertIsNone(av["worst_window_mean_ms"])
        self.assertEqual(av["inconclusive"], "no_scored_windows")
        self.assertIn("av_signed_contract:no_scored_windows", res["blocked_on"])
        self.assertTrue(av["clauses"]["coverage"] and av["clauses"]["hard_cap"])
        # Drives that end inside the grace have no scored pair at all: still unscored.
        for duration in (5, 8, 10):
            short = self.analyze(Run(duration=duration))
            self.assertEqual(short["verdict"], "BLOCKED", (duration, short))
            self.assertEqual(criterion(short, "av_signed_contract")["inconclusive"], "no_scored_windows")

    def test_p3_3_explicit_threshold_keys_replace_repurposed_floor_fps(self) -> None:
        result = self.analyze(Run(fps=30, duration=60))
        fps = criterion(result, "painted_fps_per_window")
        self.assertEqual(fps["delivery_min_ratio"], smoke.PAINTED_DELIVERY_MIN_RATIO)
        self.assertEqual(fps["arrival_floor_fps"], 7.5)
        self.assertEqual(fps["continuous_motion_max_gap_limit_s"], smoke.CONTINUOUS_MOTION_MAX_GAP_S)
        self.assertNotIn("floor_fps", fps)

    def test_r2_p2_1_missing_motion_evidence_blocks_freeze_never_passes(self) -> None:
        # Round-2 P2-1 regression: a 720p30 fixture with a 6 s ingress freeze
        # (still >= 7.5 fps floor, 100% delivery) FAILs with recorded drags, and
        # MUST BLOCK (never PASS) when drags are zero, below minimum, or missing
        # a continuous_motion_phase record.
        healthy = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        self.assertEqual(self.analyze(healthy)["verdict"], "PASS")

        frozen_with_drags = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
        res_fail = self.analyze(frozen_with_drags)
        self.assertEqual(res_fail["verdict"], "FAIL", res_fail["criteria"])
        self.assertEqual(criterion(res_fail, "painted_fps_per_window")["failing_windows"][0]["reason"],
                         "continuous_motion_gap")

        # Zero drags in continuous_motion_phase -> BLOCKED, never PASS.
        p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(frozen_with_drags.first, 60)
        for bad_drags in (0, 2):
            with self.subTest(drags=bad_drags):
                run = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
                run.run["continuous_motion_phase"] = {
                    "start_ns": p_start, "end_ns": p_end, "duration_s": 30.0, "drags": bad_drags,
                }
                res = self.analyze(run)
                self.assertEqual(res["verdict"], "BLOCKED", res)
                self.assertIn("painted_fps_per_window:continuous_motion_insufficient_drags",
                              res["blocked_on"])
                self.assertIsNone(criterion(res, "painted_fps_per_window")["passed"])

        # Missing continuous_motion_phase record -> BLOCKED, never PASS.
        no_phase = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
        no_phase.include_continuous_motion = False
        res_missing = self.analyze(no_phase)
        self.assertEqual(res_missing["verdict"], "BLOCKED", res_missing)
        self.assertIn("painted_fps_per_window:continuous_motion_missing", res_missing["blocked_on"])

        # Boolean drags or truncated/shifted phase -> BLOCKED, never PASS.
        bool_drags = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
        bool_drags.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 30.0, "drags": True,
        }
        self.assertEqual(self.analyze(bool_drags)["verdict"], "BLOCKED")

        shifted = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60).stall_arrivals(32.0, 6.0)
        shifted.run["continuous_motion_phase"] = {
            "start_ns": shifted.first + 10 * S, "end_ns": shifted.first + 20 * S,
            "duration_s": 10.0, "drags": 60,
        }
        res_shifted = self.analyze(shifted)
        self.assertEqual(res_shifted["verdict"], "BLOCKED", res_shifted)
        self.assertIn("painted_fps_per_window:continuous_motion_incomplete", res_shifted["blocked_on"])

        # Short 19 s diagnostic with no phase stays explicitly BLOCKED on no_scored_windows.
        short_diag = Run(duration=19)
        short_diag.include_continuous_motion = False
        res_short = self.analyze(short_diag)
        self.assertEqual(res_short["verdict"], "BLOCKED", res_short)
        self.assertEqual(criterion(res_short, "painted_fps_per_window")["reason"], "no_scored_windows")

        # Confirmed failure (delivery loss) without continuous-motion drags stays FAIL.
        real_fail = Run(fps=30, arrival_fps=30, painted_fps=20, duration=60)
        real_fail.include_continuous_motion = False
        self.assertEqual(self.analyze(real_fail)["verdict"], "FAIL")

    def test_r2_p2_2_teardown_and_late_paints_do_not_rescue_failed_drive(self) -> None:
        # Round-2 P2-2 regression: moving the final 1.2 s of paints past
        # window_end_ns (into wireless teardown) must FAIL, never PASS at 100%.
        healthy = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        healthy.paint_delay_ns = 20_000_000
        self.assertEqual(self.analyze(healthy)["verdict"], "PASS")

        # Healthy lossless hold latency (800 ms <= MAX_FRAME_PAINT_LATENCY_S) still passes
        # for frames completing by the drain deadline.
        held = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-held-") as directory:
            out = held.write(Path(directory))
            disp_lines = (out / "display.log").read_text().splitlines()
            shifted = []
            lo_mid = held.first + 20 * S
            hi_mid = held.first + 30 * S
            for line in disp_lines:
                if line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_presented" and lo_mid <= ev["completed_ns"] < hi_mid:
                        ev["completed_ns"] += 800_000_000
                        ev["scheduled_ns"] += 800_000_000
                        line = json.dumps(ev, separators=(",", ":"))
                shifted.append(line)
            (out / "display.log").write_text("\n".join(shifted) + "\n")
            held_res = smoke.analyze_dir(out)
            self.assertEqual(held_res["verdict"], "PASS", held_res["criteria"])

        # Move the final 1.2 s of paints past window_end_ns (wireless teardown interval).
        teardown = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-teardown-") as directory:
            out = teardown.write(Path(directory))
            end_ns = teardown.first + 60 * S
            win_end_ns = teardown.run["window_end_ns"]
            cutoff_move = end_ns - int(1.2 * S)
            disp_lines = (out / "display.log").read_text().splitlines()
            moved = 0
            updated = []
            for line in disp_lines:
                if line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_presented" and cutoff_move <= ev["completed_ns"] < end_ns:
                        ev["completed_ns"] = win_end_ns + 100_000_000 + moved * 33_000_000
                        ev["scheduled_ns"] = ev["completed_ns"] - 22_000_000
                        moved += 1
                        line = json.dumps(ev, separators=(",", ":"))
                updated.append(line)
            self.assertGreaterEqual(moved, 35)
            (out / "display.log").write_text("\n".join(updated) + "\n")
            res = smoke.analyze_dir(out)
            fps = criterion(res, "painted_fps_per_window")
            self.assertEqual(res["verdict"], "FAIL", res["criteria"])
            self.assertFalse(fps["passed"])
            self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [50])
            self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")
            self.assertLess(fps["failing_windows"][0]["delivery_ratio"], 0.90)

        # Mid-drive frames painted 1.5 s after arrival (> MAX_FRAME_PAINT_LATENCY_S)
        # do not count as delivered on time even though they finish before teardown.
        late_mid = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-late-mid-") as directory:
            out = late_mid.write(Path(directory))
            lo_late = late_mid.first + 30 * S
            hi_late = late_mid.first + int(31.2 * S)
            disp_lines = (out / "display.log").read_text().splitlines()
            updated = []
            for line in disp_lines:
                if line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_presented" and lo_late <= ev["completed_ns"] < hi_late:
                        ev["completed_ns"] += int(1.5 * S)
                        ev["scheduled_ns"] += int(1.5 * S)
                        line = json.dumps(ev, separators=(",", ":"))
                updated.append(line)
            (out / "display.log").write_text("\n".join(updated) + "\n")
            res = smoke.analyze_dir(out)
            fps = criterion(res, "painted_fps_per_window")
            self.assertEqual(res["verdict"], "FAIL", res["criteria"])
            self.assertEqual([w["start_offset_s"] for w in fps["failing_windows"]], [30])
            self.assertEqual(fps["failing_windows"][0]["reason"], "delivery_below_ratio")

    def test_r2_p2_3_timed_config_only_units_do_not_fail_healthy_run(self) -> None:
        # Round-2 P2-3 replay scenario: 300 pictures delivered in a 10 s window plus
        # 20 timed SPS/PPS-only units sent over IPC (no video_ingress, no paint).
        # With picture-only ingress counting, delivery is 300/300 = 100% -> PASS.
        run = Run(fps=30, arrival_fps=30, painted_fps=30, duration=20)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-config-only-") as directory:
            out = run.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            config_sends = [
                json.dumps({
                    "event": "video_ipc_send", "frame": 10_000 + i,
                    "observed_ns": run.first + 10 * S + i * 100_000_000,
                    "timestamp_ns": run.first + 10 * S + i * 100_000_000,
                    "payload_bytes": 48,
                }, separators=(",", ":"))
                for i in range(20)
            ]
            # Insert config-only video_ipc_send lines before log_complete.
            rec_lines = rec_lines[:-1] + config_sends + rec_lines[-1:]
            (out / "receiver.log").write_text("\n".join(rec_lines) + "\n")
            res = smoke.analyze_dir(out)
            fps = criterion(res, "painted_fps_per_window")
            self.assertEqual(res["verdict"], "PASS", res["criteria"])
            self.assertEqual(fps["min_delivery_ratio"], 1.0)

    def test_r2_p2_4_malformed_video_profile_blocks_never_passes(self) -> None:
        # Round-2 P2-4 regression: a clean 1 fps fixture FAILs with fps=30,
        # and MUST BLOCK (never PASS) when fps or resolution is invalid/boolean.
        clean_1fps = Run(fps=30, arrival_fps=1, painted_fps=1, duration=60)
        fail_res = self.analyze(clean_1fps)
        self.assertEqual(fail_res["verdict"], "FAIL", fail_res["criteria"])
        self.assertEqual(criterion(fail_res, "painted_fps_per_window")["failing_windows"][0]["reason"],
                         "arrival_below_floor")

        for bad_fps in (True, False, -30, 0, 241, 30.0, "30", None):
            with self.subTest(bad_fps=bad_fps):
                run = Run(fps=30, arrival_fps=1, painted_fps=1, duration=60)
                run.receiver[3] = {"event": "video_profile", "width": 1280, "height": 720,
                                   "fps": bad_fps, "codec": "h264"}
                res = self.analyze(run)
                self.assertEqual(res["verdict"], "BLOCKED", (bad_fps, res))
                self.assertIn("painted_fps_per_window:video_profile_malformed", res["blocked_on"])
                self.assertIsNone(criterion(res, "painted_fps_per_window")["passed"])

        for bad_dims in ((True, 720), (1280, False), (0, 720), (1280, -720),
                         (20000, 720), (1280, 20000), (1280.0, 720), (None, 720)):
            with self.subTest(bad_dims=bad_dims):
                run = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
                run.receiver[3] = {"event": "video_profile", "width": bad_dims[0],
                                   "height": bad_dims[1], "fps": 30, "codec": "h264"}
                res = self.analyze(run)
                self.assertEqual(res["verdict"], "BLOCKED", (bad_dims, res))
                self.assertIn("painted_fps_per_window:video_profile_malformed", res["blocked_on"])

    def test_r3_p2_1_partial_motion_record_still_catches_tail_freeze(self) -> None:
        # Round-3 P2-1 regression: a 120 s replay where the final 6 s [114 s, 120 s)
        # had no ingress still has 12 fps (>= 7.5 floor) and 100% delivery in window
        # [110 s, 120 s). It MUST FAIL both with a full 60 s motion record and with
        # a 54 s (90% coverage) motion record covering only [60 s, 114 s) or [66 s, 120 s).
        def make_frozen(stall_at_s: float) -> Run:
            return Run(fps=30, arrival_fps=30, painted_fps=30, duration=120).stall_arrivals(stall_at_s, 6.0)

        full = make_frozen(114.0)
        p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(full.first, 120)
        self.assertEqual((p_start - full.first, p_end - full.first), (60 * S, 120 * S))
        full_res = self.analyze(full)
        self.assertEqual(full_res["verdict"], "FAIL", full_res["criteria"])
        self.assertEqual(criterion(full_res, "painted_fps_per_window")["failing_windows"][0]["reason"],
                         "continuous_motion_gap")

        # Recorded phase stops 6 s early (54 s / 60 s = 90% coverage -> accepted):
        # gap check must still cover the full expected tail [60 s, 120 s).
        early_end = make_frozen(114.0)
        early_end.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_start + 54 * S, "duration_s": 54.0, "drags": 100,
            "drag_ns": even_drags(p_start, p_start + 54 * S, 100),
        }
        early_res = self.analyze(early_end)
        early_fps = criterion(early_res, "painted_fps_per_window")
        self.assertEqual(early_res["verdict"], "FAIL", early_res["criteria"])
        self.assertFalse(early_fps["passed"])
        self.assertGreaterEqual(early_fps["continuous_motion_max_gap_s"], 6.0)
        self.assertEqual([w["start_offset_s"] for w in early_fps["failing_windows"]], [110])
        self.assertEqual(early_fps["failing_windows"][0]["reason"], "continuous_motion_gap")

        # Symmetric case: recorded phase starts 6 s late ([66 s, 120 s), 90% coverage)
        # while [60 s, 66 s) had no ingress.
        late_start = make_frozen(60.0)
        late_start.run["continuous_motion_phase"] = {
            "start_ns": p_start + 6 * S, "end_ns": p_end, "duration_s": 54.0, "drags": 100,
            "drag_ns": even_drags(p_start + 6 * S, p_end, 100),
        }
        late_res = self.analyze(late_start)
        late_fps = criterion(late_res, "painted_fps_per_window")
        self.assertEqual(late_res["verdict"], "FAIL", late_res["criteria"])
        self.assertFalse(late_fps["passed"])
        self.assertGreaterEqual(late_fps["continuous_motion_max_gap_s"], 6.0)
        self.assertEqual([w["start_offset_s"] for w in late_fps["failing_windows"]], [60])
        self.assertEqual(late_fps["failing_windows"][0]["reason"], "continuous_motion_gap")

    def test_r3_p2_2_final_window_within_latency_bound_passes_and_short_drain_blocks(self) -> None:
        # Round-3 P2-2 regression: frames arriving in the final window with 800 ms
        # hold+decode latency (<= MAX_FRAME_PAINT_LATENCY_S = 1.0 s) finish up to
        # scored_end + 0.8 s. Both 720p30 and 1080p60 replays with 97.3% final-window
        # delivery within 1.0 s must PASS (previously dropped by the 0.5 s cutoff to
        # ~94.6% -> false FAIL).
        self.assertGreaterEqual(smoke.DRAIN_ALLOWANCE_S, smoke.MAX_FRAME_PAINT_LATENCY_S)
        for fps, w, h in ((30, 1280, 720), (60, 1920, 1080)):
            with self.subTest(fps=fps):
                run = Run(fps=fps, arrival_fps=fps, painted_fps=fps, duration=60, width=w, height=h)
                run.paint_delay_ns = 800_000_000  # 700 ms hold + 100 ms decode
                # Drop 2.7% of final-window frames (leaving 97.3% painted within 1.0 s).
                start_ns = run.first + run.paint_delay_ns
                lo_last = start_ns + 50 * S
                hi_last = start_ns + 60 * S
                final_arr = [t for t in run.arrivals if lo_last <= t < hi_last]
                drop_n = int(round(len(final_arr) * 0.027))
                dropped = set(final_arr[:drop_n])
                run.paints = [t for t in run.paints if t not in dropped]
                # Keep audio covering the shifted paint span and window_end_ns >= scored_end + 1.1 s.
                run.run["window_end_ns"] = hi_last + int(smoke.DRAIN_ALLOWANCE_S * S)
                res = self.analyze(run)
                c_fps = criterion(res, "painted_fps_per_window")
                self.assertEqual(res["verdict"], "PASS", res["criteria"])
                self.assertTrue(c_fps["passed"])
                self.assertGreaterEqual(c_fps["min_delivery_ratio"], 0.97)

        # If display.log ends before scored_end + 1.0 s (e.g. old 0.5 s tail) and
        # final-second frames haven't painted by that cutoff, those frames count as
        # unknown/BLOCKED (never lost -> false FAIL, never delivered -> false PASS).
        short_drain = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        short_drain.paint_delay_ns = 800_000_000
        start_ns = short_drain.first + short_drain.paint_delay_ns
        lo_last = start_ns + 50 * S
        hi_last = start_ns + 60 * S
        cutoff_ns = hi_last + 500_000_000  # display stops at scored_end + 0.5 s (< +1.0 s)
        final_arr = [t for t in short_drain.arrivals if lo_last <= t < hi_last]
        # 2.7% confirmed lost earlier + 3% unpainted at end (arrived in [59.7, 60.0),
        # would paint at [60.5, 60.8) after display stopped) -> 94.3% observed, 97.3% best-case.
        early_lost = set(final_arr[:8])
        short_drain.paints = [
            t for t in short_drain.paints
            if t not in early_lost and (t + short_drain.paint_delay_ns) <= cutoff_ns
        ]
        short_drain.run["window_end_ns"] = cutoff_ns
        res_blocked = self.analyze(short_drain)
        c_blocked = criterion(res_blocked, "painted_fps_per_window")
        self.assertEqual(res_blocked["verdict"], "BLOCKED", res_blocked)
        self.assertIsNone(c_blocked["passed"])
        self.assertEqual(c_blocked["reason"], "display_drain_incomplete")
        self.assertIn("painted_fps_per_window:display_drain_incomplete", res_blocked["blocked_on"])

        # Confirmed failure stays FAIL even with a short display log when even
        # crediting all unknown tail frames still leaves delivery < 95%.
        confirmed_fail = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
        confirmed_fail.paint_delay_ns = 800_000_000
        start_cf = confirmed_fail.first + confirmed_fail.paint_delay_ns
        lo_cf = start_cf + 50 * S
        hi_cf = start_cf + 60 * S
        cutoff_cf = hi_cf + 500_000_000
        final_cf = [t for t in confirmed_fail.arrivals if lo_cf <= t < hi_cf]
        # Drop 20 frames (6.7% confirmed lost) well before the last second -> best-case 93.3% < 95%.
        early_lost_cf = set(final_cf[:20])
        confirmed_fail.paints = [
            t for t in confirmed_fail.paints
            if t not in early_lost_cf and (t + confirmed_fail.paint_delay_ns) <= cutoff_cf
        ]
        confirmed_fail.run["window_end_ns"] = cutoff_cf
        res_fail = self.analyze(confirmed_fail)
        self.assertEqual(res_fail["verdict"], "FAIL", res_fail)
        self.assertFalse(criterion(res_fail, "painted_fps_per_window")["passed"])

    def test_r3_p2_3_all_video_profiles_validated_and_per_window_floor_enforced(self) -> None:
        # Round-3 P2-3 regression:
        # (a) Initial 720p30 profile, then a mid-window 1080p60 profile at t=35 s
        #     while streaming at 10 fps (100% delivery). Windows [10,20) and [20,30)
        #     pass against 7.5 fps; window [30,40) spans the change and uses the
        #     higher 60 fps floor (15.0) -> FAIL; [40,50) and [50,60) also FAIL.
        run = Run(fps=30, arrival_fps=10, painted_fps=10, duration=60)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-profile-change-") as directory:
            out = run.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            switch_ns = run.first + 35 * S
            new_prof = json.dumps({"event": "video_profile", "width": 1920, "height": 1080,
                                   "fps": 60, "codec": "h264"}, separators=(",", ":"))
            inserted = False
            updated = []
            for line in rec_lines:
                if not inserted and line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_ingress" and ev.get("observed_ns", 0) >= switch_ns:
                        updated.append(new_prof)
                        inserted = True
                updated.append(line)
            self.assertTrue(inserted)
            (out / "receiver.log").write_text("\n".join(updated) + "\n")
            res = smoke.analyze_dir(out)
            c_fps = criterion(res, "painted_fps_per_window")
            self.assertEqual(res["verdict"], "FAIL", res["criteria"])
            self.assertFalse(c_fps["passed"])
            self.assertEqual([w["start_offset_s"] for w in c_fps["failing_windows"]], [30, 40, 50])
            for w in c_fps["failing_windows"]:
                self.assertEqual(w["reason"], "arrival_below_floor")
                self.assertEqual(w["arrival_floor_fps"], 15.0)

        # (b) Downgrade mid-window (1080p60 -> 720p30 at t=35 s): the spanning
        #     window [30,40) still uses the stricter 60 fps floor (15.0), while
        #     subsequent windows [40,50) and [50,60) use 30 fps (7.5).
        down = Run(fps=60, arrival_fps=20, painted_fps=20, duration=60, width=1920, height=1080)
        # Keep 20 fps in [0, 40) and drop to 10 fps in [40, 60) -> should PASS
        # (20 >= 15 in [10,40) including spanning [30,40); 10 >= 7.5 in [40,60)).
        t40 = down.first + 40 * S
        before_40 = [t for t in down.arrivals if t < t40]
        after_40 = [t40 + int(i * S / 10) for i in range(int(21 * 10))]
        down.arrivals = before_40 + after_40
        down.paints = list(down.arrivals)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-profile-down-") as directory:
            out = down.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            switch_ns = down.first + 35 * S
            prof30 = json.dumps({"event": "video_profile", "width": 1280, "height": 720,
                                 "fps": 30, "codec": "h264"}, separators=(",", ":"))
            inserted = False
            updated = []
            for line in rec_lines:
                if not inserted and line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_ingress" and ev.get("observed_ns", 0) >= switch_ns:
                        updated.append(prof30)
                        inserted = True
                updated.append(line)
            self.assertTrue(inserted)
            (out / "receiver.log").write_text("\n".join(updated) + "\n")
            res_pass = smoke.analyze_dir(out)
            self.assertEqual(res_pass["verdict"], "PASS", res_pass["criteria"])

        # Same downgrade at t=35 s, but streaming 10 fps during [30, 40): fails spanning window [30, 40) only.
        down_fail = Run(fps=60, arrival_fps=20, painted_fps=20, duration=60, width=1920, height=1080)
        t30 = down_fail.first + 30 * S
        down_fail.arrivals = ([t for t in down_fail.arrivals if t < t30]
                              + [t30 + int(i * S / 10) for i in range(int(31 * 10))])
        down_fail.paints = list(down_fail.arrivals)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-profile-down-fail-") as directory:
            out = down_fail.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            switch_ns = down_fail.first + 35 * S
            prof30 = json.dumps({"event": "video_profile", "width": 1280, "height": 720,
                                 "fps": 30, "codec": "h264"}, separators=(",", ":"))
            inserted = False
            updated = []
            for line in rec_lines:
                if not inserted and line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_ingress" and ev.get("observed_ns", 0) >= switch_ns:
                        updated.append(prof30)
                        inserted = True
                updated.append(line)
            self.assertTrue(inserted)
            (out / "receiver.log").write_text("\n".join(updated) + "\n")
            res_df = smoke.analyze_dir(out)
            c_df = criterion(res_df, "painted_fps_per_window")
            self.assertEqual(res_df["verdict"], "FAIL", res_df["criteria"])
            self.assertEqual([w["start_offset_s"] for w in c_df["failing_windows"]], [30])
            self.assertEqual(c_df["failing_windows"][0]["arrival_floor_fps"], 15.0)

        # (c) Later profile with fps=False (or other invalid field) MUST BLOCK, never PASS.
        for bad_later in (
            {"event": "video_profile", "width": 1920, "height": 1080, "fps": False, "codec": "h264"},
            {"event": "video_profile", "width": 1920, "height": 1080, "fps": 0, "codec": "h264"},
            {"event": "video_profile", "width": True, "height": 1080, "fps": 60, "codec": "h264"},
        ):
            with self.subTest(bad_later=bad_later):
                bad_run = Run(fps=30, arrival_fps=30, painted_fps=30, duration=60)
                with tempfile.TemporaryDirectory(prefix="drive-smoke-bad-later-prof-") as directory:
                    out = bad_run.write(Path(directory))
                    rec_lines = (out / "receiver.log").read_text().splitlines()
                    # Insert after initial valid profile (before log_complete).
                    rec_lines = rec_lines[:-1] + [json.dumps(bad_later, separators=(",", ":"))] + rec_lines[-1:]
                    (out / "receiver.log").write_text("\n".join(rec_lines) + "\n")
                    res_bad = smoke.analyze_dir(out)
                    self.assertEqual(res_bad["verdict"], "BLOCKED", (bad_later, res_bad))
                    self.assertIn("painted_fps_per_window:video_profile_malformed", res_bad["blocked_on"])
                    self.assertIsNone(criterion(res_bad, "painted_fps_per_window")["passed"])

    def test_r4_p2_1_held_profile_change_straddling_window_boundary_fails(self) -> None:
        # Round-4 P2-1 regression: production receiver logs emit_ns on video_profile
        # in VideoOutlet::deliver_locked after the lossless hold (up to 700 ms,
        # kLosslessVideoHoldCap). A 30->60 fps change at t=39.8 s held until
        # emit_ns=40.4 s has uncertainty interval [39.4, 40.4] overlapping [30, 40),
        # so [30, 40) MUST use the stricter 60 fps floor (15.0) and FAIL at 10 fps.
        run = Run(fps=30, arrival_fps=10, painted_fps=10, duration=60)
        run.receiver[3] = {
            "event": "video_profile", "width": 1280, "height": 720,
            "fps": 30, "codec": "h264", "emit_ns": ACTIVE,
        }
        with tempfile.TemporaryDirectory(prefix="drive-smoke-held-profile-") as directory:
            out = run.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            emit_at_ns = run.first + int(40.4 * S)
            held_prof = json.dumps({
                "event": "video_profile", "width": 1920, "height": 1080,
                "fps": 60, "codec": "h264", "emit_ns": emit_at_ns,
            }, separators=(",", ":"))
            inserted = False
            updated = []
            for line in rec_lines:
                if not inserted and line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_ipc_send" and ev.get("observed_ns", 0) >= emit_at_ns:
                        updated.append(held_prof)
                        inserted = True
                updated.append(line)
            self.assertTrue(inserted)
            (out / "receiver.log").write_text("\n".join(updated) + "\n")
            res = smoke.analyze_dir(out)
            c_fps = criterion(res, "painted_fps_per_window")
            self.assertEqual(res["verdict"], "FAIL", res["criteria"])
            self.assertFalse(c_fps["passed"])
            # [10,20) and [20,30) pass at 10 >= 7.5; [30,40) straddles [39.4,40.4] -> FAIL at 15.0.
            self.assertEqual([w["start_offset_s"] for w in c_fps["failing_windows"]], [30, 40, 50])
            for w in c_fps["failing_windows"]:
                self.assertEqual(w["reason"], "arrival_below_floor")
                self.assertEqual(w["arrival_floor_fps"], 15.0)

        # Symmetric downgrade (60->30 fps) held across the boundary (emit_ns=40.4 s):
        # both [30, 40) and [40, 50) overlap [39.4, 40.4] and require 15.0 fps; [50, 60) uses 7.5.
        down = Run(fps=60, arrival_fps=20, painted_fps=20, duration=60, width=1920, height=1080)
        down.receiver[3] = {
            "event": "video_profile", "width": 1920, "height": 1080,
            "fps": 60, "codec": "h264", "emit_ns": ACTIVE,
        }
        t40 = down.first + 40 * S
        down.arrivals = ([t for t in down.arrivals if t < t40]
                         + [t40 + int(i * S / 10) for i in range(int(21 * 10))])
        down.paints = list(down.arrivals)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-held-down-") as directory:
            out = down.write(Path(directory))
            rec_lines = (out / "receiver.log").read_text().splitlines()
            emit_at_ns = down.first + int(40.4 * S)
            held_down = json.dumps({
                "event": "video_profile", "width": 1280, "height": 720,
                "fps": 30, "codec": "h264", "emit_ns": emit_at_ns,
            }, separators=(",", ":"))
            inserted = False
            updated = []
            for line in rec_lines:
                if not inserted and line.startswith("{"):
                    ev = json.loads(line)
                    if ev.get("event") == "video_ipc_send" and ev.get("observed_ns", 0) >= emit_at_ns:
                        updated.append(held_down)
                        inserted = True
                updated.append(line)
            self.assertTrue(inserted)
            (out / "receiver.log").write_text("\n".join(updated) + "\n")
            res_down = smoke.analyze_dir(out)
            c_down = criterion(res_down, "painted_fps_per_window")
            self.assertEqual(res_down["verdict"], "FAIL", res_down["criteria"])
            self.assertEqual([w["start_offset_s"] for w in c_down["failing_windows"]], [40])
            self.assertEqual(c_down["failing_windows"][0]["arrival_floor_fps"], 15.0)

    def test_stamped_profile_change_uses_ingress_across_late_release(self) -> None:
        # Each case's late emission alone would put the change in the wrong window.
        for change_s, emit_s, failing_windows in ((39.8, 41.5, [30, 40, 50]),
                                                  (40.2, 40.5, [40, 50])):
            with self.subTest(change_s=change_s):
                run = Run(fps=30, arrival_fps=10, painted_fps=10, duration=60)
                run.receiver.append({
                    "event": "video_profile", "width": 1920, "height": 1080,
                    "fps": 60, "codec": "h264",
                    "ingress_ns": run.first + round(change_s * S),
                    "emit_ns": run.first + round(emit_s * S),
                })
                c_fps = criterion(self.analyze(run), "painted_fps_per_window")
                self.assertFalse(c_fps["passed"])
                self.assertEqual([w["start_offset_s"] for w in c_fps["failing_windows"]],
                                 failing_windows)
                self.assertTrue(all(w["arrival_floor_fps"] == 15.0
                                    for w in c_fps["failing_windows"]))

    def test_malformed_profile_ingress_stamp_blocks(self) -> None:
        run = Run(duration=60)
        run.receiver[3].update(ingress_ns=None, emit_ns=ACTIVE)
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "BLOCKED")
        self.assertIn("painted_fps_per_window:video_profile_malformed",
                      result["blocked_on"])

    def test_r4_p2_2_continuous_motion_drag_continuity_blocks_edge_clustered(self) -> None:
        # Round-4 P2-2 regression: 15+ drags concentrated at one edge of a 60 s tail
        # pass the aggregate count check but MUST be BLOCKED on drag continuity,
        # whereas normal continuous drags (~2 drags/s) PASS.
        base = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
        p_start, p_end = smoke.moving_map.continuous_motion_bounds_ns(base.first, 120)
        self.assertEqual((p_end - p_start) // S, 60)

        # Normal continuous drags (~2/s across the 60 s tail) PASS.
        self.assertEqual(self.analyze(base)["verdict"], "PASS")

        # Healthy continuous drags with one 5 s media-relaunch pause (<= MAX_DRAG_GAP_S) PASS.
        relaunch = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
        drags_with_relaunch = [
            t for t in even_drags(p_start, p_end, 120)
            if not (p_start + 25 * S <= t <= p_start + 30 * S)
        ]
        relaunch.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0,
            "drags": len(drags_with_relaunch), "drag_ns": drags_with_relaunch,
        }
        self.assertEqual(self.analyze(relaunch)["verdict"], "PASS")

        # 20 drags (>= 15 min) packed into the first 8 s -> ~52 s trailing gap -> BLOCKED.
        front = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
        front.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0,
            "drags": 20, "drag_ns": even_drags(p_start, p_start + 8 * S, 20),
        }
        res_front = self.analyze(front)
        c_front = criterion(res_front, "painted_fps_per_window")
        self.assertEqual(res_front["verdict"], "BLOCKED", res_front)
        self.assertIn("painted_fps_per_window:continuous_motion_drag_gap", res_front["blocked_on"])
        self.assertIsNone(c_front["passed"])
        self.assertGreater(c_front["continuous_motion_max_drag_gap_s"], 50.0)

        # 20 drags packed into the last 8 s -> ~52 s leading gap -> BLOCKED.
        back = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
        back.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0,
            "drags": 20, "drag_ns": even_drags(p_end - 8 * S, p_end, 20),
        }
        res_back = self.analyze(back)
        self.assertEqual(res_back["verdict"], "BLOCKED", res_back)
        self.assertIn("painted_fps_per_window:continuous_motion_drag_gap", res_back["blocked_on"])

        # Internal 12 s gap (> 10 s bound) with high total drag count -> BLOCKED.
        hole = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
        hole_drags = [
            t for t in even_drags(p_start, p_end, 120)
            if not (p_start + 20 * S <= t <= p_start + 32 * S)
        ]
        hole.run["continuous_motion_phase"] = {
            "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0,
            "drags": len(hole_drags), "drag_ns": hole_drags,
        }
        res_hole = self.analyze(hole)
        self.assertEqual(res_hole["verdict"], "BLOCKED", res_hole)
        self.assertIn("painted_fps_per_window:continuous_motion_drag_gap", res_hole["blocked_on"])

        # Missing or malformed drag_ns -> BLOCKED, never PASS.
        for label, bad_drag_ns in (
            ("missing", None),
            ("unsorted", [p_start + 20 * S, p_start + 10 * S]),
            ("bool", [True, p_start + 10 * S]),
        ):
            with self.subTest(bad_drag_ns=label):
                bad = Run(fps=30, arrival_fps=30, painted_fps=30, duration=120)
                phase_doc: dict = {
                    "start_ns": p_start, "end_ns": p_end, "duration_s": 60.0, "drags": 120,
                }
                if bad_drag_ns is not None:
                    phase_doc["drag_ns"] = bad_drag_ns
                bad.run["continuous_motion_phase"] = phase_doc
                res_bad = self.analyze(bad)
                self.assertEqual(res_bad["verdict"], "BLOCKED", res_bad)
                self.assertIn("painted_fps_per_window:continuous_motion_drag_timestamps_missing",
                              res_bad["blocked_on"])

    def test_waiting_idr_longer_than_one_second_fails(self) -> None:
        for episode, passed in (((0.4, None), True), ((1.5, None), False),
                                ((0.3, 1200), False), ((None, None), False)):
            with self.subTest(episode=episode):
                seconds, latency = episode
                result = self.analyze(Run().idr("producer", 100.0, seconds, latency))
                self.assertIs(criterion(result, "waiting_idr_max")["passed"], passed, result["criteria"])

    def test_waiting_idr_after_the_window_is_shutdown_not_drive(self) -> None:
        # Given the producer waiting for an IDR only after the window ended
        # (the display is stopped first during cleanup).
        result = self.analyze(Run().idr("producer", 601.0, None))
        self.assertTrue(criterion(result, "waiting_idr_max")["passed"])

    def test_session_drop_inside_the_window_fails(self) -> None:
        # Given a disconnect 200 s in, a dead display, and a disconnect at shutdown.
        inside = Run()
        inside.receiver.append({"event": "diag", "kind": "session_state_changed", "session": 1,
                                "mono_ns": inside.first + 200 * S, "to_state": "disconnected",
                                "transport": "usb"})
        dead = Run()
        dead.run["display_alive_at_end"] = False
        short = Run()
        short.run["window_end_ns"] = short.first + 300 * S
        shutdown = Run()
        shutdown.receiver.append({"event": "diag", "kind": "session_state_changed", "session": 1,
                                  "mono_ns": shutdown.first + 601 * S, "to_state": "disconnected",
                                  "transport": "usb"})
        for run, passed in ((inside, False), (dead, False), (short, False), (shutdown, True)):
            with self.subTest(passed=passed):
                self.assertIs(criterion(self.analyze(run), "no_session_drop")["passed"], passed)

    def av(self, run: Run) -> dict:
        return criterion(self.analyze(run), "av_signed_contract")

    def assert_only_clause_fails(self, av: dict, clause: str) -> None:
        self.assertFalse(av["passed"], av)
        self.assertEqual([k for k, ok in av["clauses"].items() if not ok], [clause], av)

    def test_sustained_offset_fails_the_5_s_mean_in_either_direction(self) -> None:
        # Given 5.5 s of +45 ms (or -45 ms) skew: under 1 % of the pairs, so the
        # tail and the cap pass, but a whole 5 s window averages beyond 40 ms.
        for sign in (1, -1):
            with self.subTest(sign=sign):
                av = self.av(Run().skew(lambda at, s=sign: 45.0 * s if 300 <= at < 305.5 else 12.0))
                self.assert_only_clause_fails(av, "window_mean")
                self.assertAlmostEqual(av["worst_window_mean_ms"], 45.0 * sign, places=3)
        # 39 ms sustained stays inside +/-40 ms.
        self.assertTrue(self.av(Run().skew(lambda at: 39.0 if 300 <= at < 320 else 12.0))["passed"])

    def test_tail_fails_the_p99(self) -> None:
        # Given every 40th frame (2.5 %) 60 ms late: the 5 s means stay near 13 ms.
        frames = Run()
        late = set(frames.paints[::40])
        av = self.av(frames.skew(lambda at: 60.0 if frames.first + int(at * S) in late else 12.0))
        self.assert_only_clause_fails(av, "p99_abs")
        self.assertAlmostEqual(av["abs_p99_ms"], 60.0, places=3)
        self.assertGreater(av["over_50_ms"], 0)

    def test_single_frame_beyond_the_cap_fails_even_in_startup(self) -> None:
        for offset in (5, 20):
            with self.subTest(offset=offset):
                av = self.av(Run(duration=40).skew(
                    lambda at: 151.0 if offset <= at < offset + 0.03 else 12.0))
                self.assert_only_clause_fails(av, "hard_cap")
                self.assertAlmostEqual(av["abs_max_ms"], 151.0, places=3)
                self.assertEqual(av["episodes"][0]["start_offset_s"], offset)
                self.assertEqual(av["startup"]["abs_max_ms"], 151.0 if offset == 5 else 12.0)

    def test_drive_episodes_group_inclusive_gaps_across_the_grace_boundary(self) -> None:
        start = 7 * S
        end = start + 30 * S
        steady = [(start + i * S // 30, 12.0) for i in range(900)]
        first = start + 9_750_000_000
        third = first + 500_000_000
        spikes = [(first, -100.0), (first + 250_000_000, 110.0), (third, 150.0)]
        for extra, counts, passed in (
            ([], [3], True),
            ([(third + 250_000_000, 100.0)], [4], False),
            ([(third + 250_000_001, 100.0)], [3, 1], False),
        ):
            with self.subTest(counts=counts):
                av = smoke.av_contract.evaluate(steady + spikes + extra, [(start, end)], start, end)
                self.assertEqual(av["passed"], passed)
                if not passed:
                    self.assert_only_clause_fails(av, "episodes")
                self.assertEqual([ep["pair_count"] for ep in av["episodes"]], counts)
                self.assertEqual(av["episodes"][0], {
                    "start_offset_s": 9.75, "pair_count": counts[0],
                    "duration_s": 0.75 if counts == [4] else 0.5, "max_abs_skew_ms": 150.0,
                })

    def test_signed_av_grace_ends_at_exactly_ten_seconds_from_first_paint(self) -> None:
        for spike_offset, scored in ((9.99, False), (10.0, True)):
            with self.subTest(spike_offset=spike_offset):
                run = Run(duration=20, fps=100).skew(
                    lambda at: 70.0 if at == spike_offset else 12.0)
                av = self.av(run)
                self.assertTrue(av["passed"], av)
                self.assertEqual(av["startup"]["pairs"], 1000)
                self.assertEqual(av["startup"]["abs_max_ms"], 12.0 if scored else 70.0)
                # Every 5 s window in the scored span contains 500 pairs.
                self.assertAlmostEqual(av["worst_window_mean_ms"], 12 + (58 / 500 if scored else 0))

    def test_startup_mean_and_p99_are_informational_but_coverage_is_full_drive(self) -> None:
        av = self.av(Run(duration=40).skew(lambda at: 65.0 if at < 10 else 12.0))
        self.assertTrue(av["passed"], av)
        self.assertEqual(av["abs_p99_ms"], 12.0)
        self.assertAlmostEqual(av["worst_window_mean_ms"], 12.0)
        self.assertEqual(av["startup"]["abs_p99_ms"], 65.0)
        self.assertAlmostEqual(av["startup"]["worst_window_mean_ms"], 65.0)
        missing_startup = self.av(Run(duration=40).audio(8, None))
        self.assert_only_clause_fails(missing_startup, "coverage")
        self.assertAlmostEqual(missing_startup["coverage"], 0.8)

    def test_soak_scores_window_mean_and_p99_from_the_start(self) -> None:
        end = 30 * S
        pairs = [(i * S // 30, 65.0 if i < 300 else 12.0) for i in range(900)]
        av = smoke.av_contract.evaluate(pairs, [(0, end)], 0, end, max_clause="soak_rate")
        self.assertEqual(av["clauses"], {
            "coverage": True, "window_mean": False, "p99_abs": False,
            "excursions": True, "hard_cap": True,
        })
        self.assertNotIn("startup", av)

    def test_audio_must_cover_90_percent_of_the_drive(self) -> None:
        # No media at all is a FAIL, never n/a.
        none = self.av(Run().no_media())
        self.assertFalse(none["passed"])
        self.assertEqual((none["pairs"], none["coverage"]), (0, 0.0))
        self.assertFalse(none["clauses"]["coverage"])
        # Audio that stops at 243 s (the S24 shape) fails coverage alone.
        short = self.av(Run().audio(-1.0, 243.0))
        self.assert_only_clause_fails(short, "coverage")
        self.assertAlmostEqual(short["coverage"], 243 / 600, places=2)
        # Audio from 50 s to the end covers 91.7 % and passes; from 70 s, 88.3 % fails.
        self.assertTrue(self.av(Run().audio(50.0, None))["passed"])
        self.assert_only_clause_fails(self.av(Run().audio(70.0, None)), "coverage")

    def test_coverage_is_the_union_of_slots_clipped_to_the_drive(self) -> None:
        # Overlapping and out-of-drive slots count once, and only inside the drive.
        slots = [(0, 10), (5, 30), (50, 200)]
        self.assertAlmostEqual(smoke.av_contract.coverage(slots, 20, 120), (10 + 70) / 100)

    def test_window_means_slide_over_every_membership_change(self) -> None:
        # Pairs at 0..9 s, one per second; a 5 s window holds at most 5 of them.
        pairs = [(i * S, float(i)) for i in range(10)]
        low, high = smoke.window_means(pairs, 0, 10 * S, 5)
        self.assertEqual((low, high), (2.0, 7.0))  # [0,5) -> 0..4 ; [5,10) -> 5..9

    def test_window_means_visit_departures(self) -> None:
        # The PR #151 review's counterexample: the full window [1 ns, 5 s + 1 ns)
        # holds only the 80 ms pair, once the pair at 0 has left.
        for sign in (1, -1):
            with self.subTest(sign=sign):
                pairs = [(0, 0.0), (2 * S, 80.0 * sign), (6 * S, 0.0)]
                low, high = smoke.window_means(pairs, 0, 10 * S, 5)
                self.assertEqual(high if sign > 0 else low, 80.0 * sign)
        # Irregular spacing: the lone pair between two departures is still seen.
        pairs = [(0, 10.0), (int(0.7 * S), 10.0), (int(3.1 * S), 90.0), (int(5.9 * S), 10.0)]
        self.assertEqual(smoke.window_means(pairs, 0, 9 * S, 5)[1], 90.0)

    def test_window_bounds_are_half_open_and_full_windows_only(self) -> None:
        # A drive exactly one window long has the single window [0, 5 s): a pair
        # at its start is inside, a pair exactly at 5 s is not.
        self.assertEqual(smoke.window_means([(0, 10.0), (5 * S, 100.0)], 0, 5 * S, 5), (10.0, 10.0))
        # One pair alone is a window mean of its own.
        self.assertEqual(smoke.window_means([(2 * S, -33.0)], 0, 5 * S, 5), (-33.0, -33.0))
        # A pair exactly on the last window's end is outside every full window.
        self.assertIsNone(smoke.window_means([(5 * S, 100.0)], 0, 5 * S, 5))
        # A drive shorter than a window has no full window.
        self.assertIsNone(smoke.window_means([(S, 1.0)], 0, 4 * S, 5))

    def test_first_paint_latency_is_reported_not_gated(self) -> None:
        # Given the first paint 22 s after active (there is no first-paint deadline).
        run = Run()
        run.paints = [t + 20 * S for t in run.paints]
        run.arrivals = [t + 20 * S for t in run.arrivals]
        run.run["window_end_ns"] += 20 * S
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        self.assertAlmostEqual(result["measured"]["startup_to_first_paint_s"], 22.0)

    def test_no_paint_at_all_fails(self) -> None:
        run = Run()
        run.paints = []
        result = self.analyze(run)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("reason", criterion(result, "painted_fps_per_window"))

    def test_recovery_without_a_logged_request_still_counts(self) -> None:
        # Given consumer recoveries whose requests all failed (none logged), as
        # DisplayController emits them: one reports 1500 ms, one no latency.
        with_latency, without = Run(), Run()
        with_latency.stamped.append({"observed_ns": with_latency.first + 3 * S, "event": {
            "event": "idr_recovered", "source": "consumer", "latency_ms": 1500,
            "episode_requests": 0, "total_requests": 0, "emit_ns": with_latency.first + 3 * S}})
        without.stamped.append({"observed_ns": without.first + 3 * S, "event": {
            "event": "idr_recovered", "source": "consumer", "emit_ns": without.first + 3 * S}})
        # Then both fail: the first by its own latency, the second as open since active.
        first = criterion(self.analyze(with_latency), "waiting_idr_max")
        self.assertFalse(first["passed"])
        self.assertAlmostEqual(first["longest_s"], 1.5)
        second = criterion(self.analyze(without), "waiting_idr_max")
        self.assertFalse(second["passed"])
        self.assertAlmostEqual(second["longest_s"], 5.0)

    def recovery(self, request_s: float | None, recovered_s: float, **fields) -> dict:
        """Analyze a run with one consumer episode, times relative to `active`."""
        run = Run()
        if request_s is not None:
            run.stamped.append({"observed_ns": ACTIVE + int(request_s * S), "event": {
                "event": "idr_requested", "source": "consumer", "reason": "video_consumer_waiting_idr",
                "emit_ns": ACTIVE + int(request_s * S)}})
        run.stamped.append({"observed_ns": ACTIVE + int(recovered_s * S), "event": {
            "event": "idr_recovered", "source": "consumer", **fields,
            "emit_ns": ACTIVE + int(recovered_s * S)}})
        return criterion(self.analyze(run), "waiting_idr_max")

    def test_unusable_latency_starts_at_active_even_with_a_request(self) -> None:
        # Given a request 0.2 s before recovery at active+5 s: the wait may
        # predate the request, so without a usable latency it counts from active.
        for latency in ({}, {"latency_ms": -1}, {"latency_ms": float("nan")},
                        {"latency_ms": float("inf")}, {"latency_ms": "200"}, {"latency_ms": True},
                        {"latency_ms": None}):
            with self.subTest(latency=latency):
                idr = self.recovery(4.8, 5.0, **latency)
                self.assertFalse(idr["passed"], idr)
                self.assertAlmostEqual(idr["longest_s"], 5.0, places=3)
        # A usable latency establishes the start (control).
        idr = self.recovery(4.8, 5.0, latency_ms=200)
        self.assertTrue(idr["passed"], idr)
        self.assertAlmostEqual(idr["longest_s"], 0.2, places=3)

    def test_episode_is_clipped_at_active(self) -> None:
        # A recovery at active+0.5 s with latency 1500 counts only its 0.5 s after active.
        idr = self.recovery(None, 0.5, latency_ms=1500)
        self.assertTrue(idr["passed"], idr)
        self.assertAlmostEqual(idr["longest_s"], 0.5, places=3)
        # An episode wholly before active counts 0.
        idr = self.recovery(-3.0, -2.0, latency_ms=1500)
        self.assertTrue(idr["passed"], idr)
        self.assertEqual(idr["longest_s"], 0.0)

    def test_episode_is_clipped_to_the_drive_window(self) -> None:
        # Given a request 0.2 s before the drive ends that recovers 2 s later.
        result = self.analyze(Run().idr("producer", 599.8, 2.0))
        # Then only the 0.2 s inside the window counts.
        idr = criterion(result, "waiting_idr_max")
        self.assertTrue(idr["passed"], idr)
        self.assertAlmostEqual(idr["longest_s"], 0.2, places=3)

    def test_null_audio_endpoint_is_excluded_and_counted(self) -> None:
        # Given the live run-2 shape: one audio slot whose presented_ns is null.
        run = Run()
        run.receiver.append({"event": "audio_write_completed", "scheduled_ns": run.first,
                             "scheduled_end_ns": run.first + 42_666_666,
                             "completed_ns": run.first, "presented_ns": None})
        av = criterion(self.analyze(run), "av_signed_contract")
        # Then the slot is skipped ("where valid") but reported.
        self.assertTrue(av["passed"])
        self.assertEqual(av["invalid_audio_slots"], 1)

    def test_a_named_video_setup_must_be_in_the_logs(self) -> None:
        def drive(width: int, height: int, fps: int, path: str) -> dict:
            run = Run()
            run.run["video_setup"] = "gpu-1080p60"
            for event in run.receiver:
                if isinstance(event, dict) and event.get("event") == "video_profile":
                    event.update(width=width, height=height, fps=fps)
            with tempfile.TemporaryDirectory(prefix="drive-smoke-setup-") as directory:
                out = run.write(Path(directory))
                log = out / "display.log"
                log.write_text(log.read_text().replace(
                    '"event":"video_presented"', f'"event":"video_presented","video_path":"{path}"'))
                return smoke.analyze_dir(out)
        proven = drive(1920, 1080, 60, "gpu_zero_copy")
        self.assertEqual((proven["verdict"], proven["video_setup"]),
                         ("PASS", {"name": "gpu-1080p60", "negotiated_profiles": ["1920x1080@60:h264"],
                                   "presented_paths": ["gpu_zero_copy"]}))
        for shape, gap in (((1280, 720, 30, "gpu_zero_copy"), "profile"),
                           ((1920, 1080, 60, "software"), "path")):
            with self.subTest(gap=gap):
                other = drive(*shape)
                self.assertEqual((other["verdict"], other["blocked_on"]),
                                 ("BLOCKED", "video_setup_" + gap))

    def test_nonzero_receiver_exit_or_logger_error_is_not_pass(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-exit-") as directory:
            root = Path(directory)
            run = Run()
            run.run["receiver_exit"] = 1
            res = smoke.analyze_dir(run.write(root))
            self.assertNotEqual(res["verdict"], "PASS", res)
            self.assertEqual(res["verdict"], "FAIL")

        with tempfile.TemporaryDirectory(prefix="drive-smoke-logerr-") as directory:
            root = Path(directory)
            run = Run()
            run.receiver.append("stdout_log errno=105")
            res = smoke.analyze_dir(run.write(root))
            self.assertNotEqual(res["verdict"], "PASS", res)
            self.assertEqual(res["verdict"], "FAIL")

    def test_missing_or_null_receiver_exit_is_not_pass(self) -> None:
        # A run.json without a receiver exit code, or with null, cannot show the
        # receiver ended cleanly: analyze(), analyze_dir() and the offline CLI never PASS it.
        for label, mutate in (("missing", lambda r: r.pop("receiver_exit")),
                              ("null", lambda r: r.update(receiver_exit=None))):
            with self.subTest(label), tempfile.TemporaryDirectory(prefix=f"drive-smoke-{label}-") as directory:
                run = Run()
                self.assertEqual(self.analyze(run)["verdict"], "PASS")  # the healthy control
                mutate(run.run)
                res = self.analyze(run)
                self.assertEqual(res["verdict"], "FAIL", res)
                self.assertEqual(res["failure"], "receiver_exit_missing")
                out = run.write(Path(directory))
                self.assertEqual(smoke.analyze_dir(out)["verdict"], "FAIL")

    def test_nonzero_display_exit_is_not_pass(self) -> None:
        # #174: a display that exits non-zero after writing telemetry_complete must FAIL
        # and check_record must refuse the resulting document.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-disp-exit-") as directory:
            root = Path(directory)
            run = Run()
            run.run["display_exit"] = 3
            res = smoke.analyze_dir(run.write(root))
            self.assertEqual(res["verdict"], "FAIL", res)
            self.assertEqual(res["failure"], "display_exit_3")
            gate_doc = record(verdict=res["verdict"])
            self.assertEqual(
                smoke.check_record(gate_doc, receiver_sha256=A, display_sha256=B,
                                   phone_serial=PHONE, now=NOW)[0],
                "drive_smoke_not_passed",
            )

        # A confirmed non-zero display exit overrides a BLOCKED verdict too.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-disp-exit-blocked-") as directory:
            root = Path(directory)
            run = Run()
            run.display_tail = []  # would otherwise be BLOCKED on display_log_incomplete
            run.run["display_exit"] = 3
            res = smoke.analyze_dir(run.write(root))
            self.assertEqual(res["verdict"], "FAIL", res)
            self.assertEqual(res["failure"], "display_exit_3")

    def test_missing_or_null_display_exit_is_not_pass(self) -> None:
        # #174: missing or null display_exit turns PASS into FAIL, but does not override BLOCKED.
        for label, mutate in (("missing", lambda r: r.pop("display_exit")),
                              ("null", lambda r: r.update(display_exit=None))):
            with self.subTest(label), tempfile.TemporaryDirectory(prefix=f"drive-smoke-disp-{label}-") as directory:
                run = Run()
                self.assertEqual(self.analyze(run)["verdict"], "PASS")
                mutate(run.run)
                res = self.analyze(run)
                self.assertEqual(res["verdict"], "FAIL", res)
                self.assertEqual(res["failure"], "display_exit_missing")
                out = run.write(Path(directory))
                self.assertEqual(smoke.analyze_dir(out)["verdict"], "FAIL")

                # Does not override a BLOCKED verdict.
                blocked = Run()
                blocked.display_tail = []
                mutate(blocked.run)
                res_blocked = self.analyze(blocked)
                self.assertEqual(res_blocked["verdict"], "BLOCKED", res_blocked)


NOW = datetime(2026, 11, 16, 12, tzinfo=timezone.utc)
A, B = "a" * 64, "b" * 64


PHONE = "TESTPHONE01"  # synthetic serial; no real phone identifiers in fixtures


def record(finished: datetime = NOW - timedelta(hours=2), **changes) -> dict:
    doc = {"schema": smoke.SCHEMA, "verdict": "PASS", "display_exit": 0, "duration_s": 600,
           "video_profiles": None,
           "finished_utc": finished.isoformat(), "phone_serial": PHONE,
           "configuration": dict(smoke.DEFAULT_CONFIGURATION),
           "binaries": {"receiver": {"sha256": A}, "display": {"sha256": B}}}
    doc.update(changes)
    return doc


def run_check(path: Path, receiver: str = A, display: str = B, phone: str = PHONE,
              now: str | None = "2026-11-16T12:00:00Z") -> subprocess.CompletedProcess:
    command = [sys.executable, "-B", str(SMOKE), "check", "--record", str(path),
               "--receiver-sha256", receiver, "--display-sha256", display, "--phone-serial", phone]
    return subprocess.run(command + (["--now", now] if now else []),
                          capture_output=True, text=True, check=False)


class GateTests(unittest.TestCase):
    def check(self, doc, receiver=A, display=B, phone=PHONE):
        return smoke.check_record(doc, receiver_sha256=receiver, display_sha256=display,
                                  phone_serial=phone, now=NOW)[0]

    def test_fresh_pass_for_the_same_bytes_admits_the_soak(self) -> None:
        self.assertIsNone(self.check(record()))

    def test_stored_pass_requires_zero_display_exit(self) -> None:
        # #174 review: a pre-change PASS without display_exit, or with non-zero/non-int
        # display_exit, must never open the soak gate.
        pre_change = record()
        pre_change.pop("display_exit")
        self.assertEqual(self.check(pre_change), "drive_smoke_display_exit_missing")
        for bad in (None, False, True, "0"):
            with self.subTest(bad=bad):
                self.assertEqual(self.check(record(display_exit=bad)),
                                 "drive_smoke_display_exit_missing")
        self.assertEqual(self.check(record(display_exit=3)), "drive_smoke_not_passed")

    def test_refusals_are_named(self) -> None:
        cases = {
            "drive_smoke_missing": [None, {"schema": "other"},
                                    record(schema="aa-drive-smoke/1"),
                                    record(schema="aa-drive-smoke/2")],  # older criteria
            "drive_smoke_not_passed": [record(verdict="FAIL"), record(verdict="BLOCKED")],
            "drive_smoke_stale": [record(NOW - timedelta(hours=25)), record(NOW + timedelta(hours=1))],
            "drive_smoke_profile": [record(video_profiles="1920x1080@60:h264")],
            "drive_smoke_short": [record(duration_s=120)],
        }
        for reason, docs in cases.items():
            for doc in docs:
                with self.subTest(reason=reason, doc=doc):
                    self.assertEqual(self.check(doc), reason)
        self.assertEqual(self.check(record(), receiver="c" * 64), "drive_smoke_build_mismatch")
        self.assertEqual(self.check(record(), display="c" * 64), "drive_smoke_build_mismatch")

    def test_malformed_and_nonfinite_fields_are_refused(self) -> None:
        bad = [record(duration_s=float("nan")), record(duration_s=float("inf")),
               record(duration_s="600"), record(duration_s=True), record(duration_s=None),
               record(verdict=None), record(finished_utc="2026-11-16"),
               record(finished_utc="yesterday"), record(finished_utc=0),
               record(video_profiles=0), record(binaries=[]),
               record(binaries={"receiver": {"sha256": A}}),
               record(binaries={"receiver": {"sha256": A}, "display": {"sha256": "B" * 64}})]
        for doc in bad:
            with self.subTest(doc=doc):
                self.assertEqual(self.check(doc), "drive_smoke_malformed")

    def test_only_the_soak_phone_is_accepted(self) -> None:
        # The A26 smoke must not unlock a soak on another phone, and vice versa.
        self.assertEqual(self.check(record(), phone="OTHERPHONE9"), "drive_smoke_phone_mismatch")
        # A serial the launcher could not verify on the soak's port blocks too.
        for phone in ("", None, "bad serial;id"):
            with self.subTest(phone=phone):
                self.assertEqual(self.check(record(), phone=phone), "drive_smoke_phone_unverified")

    def test_only_the_default_configuration_is_accepted(self) -> None:
        for change in ({"display_flags": ["--presentation", "gpu"], "presentation": "gpu"},
                       {"display_flags": ["--decoder", "hardware"], "display_decoder": "hardware"},
                       {"receiver_flags": ["--idr-recovery", "nudge"]}):
            with self.subTest(change=change):
                configuration = {**smoke.DEFAULT_CONFIGURATION, **change}
                self.assertEqual(self.check(record(configuration=configuration)),
                                 "drive_smoke_configuration")

    def test_a_named_video_setup_admits_only_its_own_stages(self) -> None:
        setup = smoke.video_setup.SETUPS["gpu-1080p60"]
        proof = {"name": setup.name, "negotiated_profiles": ["1920x1080@60:h264"],
                 "presented_paths": ["gpu_zero_copy"]}

        def gpu(**changes) -> dict:
            return record(**{"video_profiles": setup.offer, "video_setup": proof,
                             "configuration": smoke.setup_configuration(setup), **changes})

        def check(doc: dict, setup_name: str) -> str | None:
            return smoke.check_record(doc, receiver_sha256=A, display_sha256=B, phone_serial=PHONE,
                                      now=NOW, setup_name=setup_name)[0]
        self.assertIsNone(check(gpu(), "gpu-1080p60"))
        self.assertEqual(check(gpu(), "default"), "drive_smoke_configuration")
        self.assertEqual(check(record(), "gpu-1080p60"), "drive_smoke_configuration")
        self.assertEqual(check(gpu(video_profiles="1280x720@60:h264"), "gpu-1080p60"),
                         "drive_smoke_profile")
        for bad in (None, {**proof, "name": "default"}, {**proof, "negotiated_profiles": []},
                    {**proof, "negotiated_profiles": ["1280x720@30:h264"]},
                    {**proof, "negotiated_profiles": ["1280x720@30:h264", "1920x1080@60:h264"]},
                    {**proof, "presented_paths": ["None"]},
                    {**proof, "presented_paths": ["gpu_zero_copy", "software"]}):
            with self.subTest(bad=bad):
                self.assertEqual(check(gpu(video_setup=bad), "gpu-1080p60"),
                                 "drive_smoke_video_setup_unproven")

    def test_missing_phone_or_configuration_fails_closed(self) -> None:
        for field in ("phone_serial", "configuration"):
            with self.subTest(field=field):
                doc = record()
                del doc[field]
                self.assertEqual(self.check(doc), "drive_smoke_malformed")
        partial = dict(smoke.DEFAULT_CONFIGURATION)
        del partial["presentation"]
        for doc in (record(phone_serial=""), record(phone_serial=7), record(configuration=[]),
                    record(configuration=partial)):
            with self.subTest(doc=doc):
                self.assertEqual(self.check(doc), "drive_smoke_malformed")

    def test_configuration_reads_the_launched_commands(self) -> None:
        receiver = ["aa-wired-receiver", "--port", "1-2.1", "--store", "s.json",
                    "--require-video-consumer", "--video-socket", "v", "--input-socket", "i",
                    "--duration-ms", "1"]
        display = ["aa-dummy-display", "--test-only-autostart", "--test-only-control-stdin",
                   "--video-socket", "v", "--input-socket", "i"]
        self.assertEqual(smoke.configuration(receiver, display), smoke.DEFAULT_CONFIGURATION)
        tuned = smoke.configuration(receiver + ["--decoder", "hardware"],
                                    display + ["--presentation", "zerocopy", "--decoder", "auto"])
        self.assertEqual((tuned["receiver_decoder"], tuned["display_decoder"], tuned["presentation"]),
                         ("hardware", "auto", "zerocopy"))
        self.assertEqual(tuned["display_flags"], ["--presentation", "zerocopy", "--decoder", "auto"])

    def test_missing_video_profiles_key_is_malformed(self) -> None:
        doc = record()
        del doc["video_profiles"]
        self.assertEqual(self.check(doc), "drive_smoke_malformed")
        with tempfile.TemporaryDirectory(prefix="drive-smoke-gate-") as directory:
            path = Path(directory) / "result.json"
            path.write_text(json.dumps(doc))
            result = run_check(path)
        self.assertEqual((result.returncode, result.stdout.strip()), (3, "drive_smoke_malformed"))
        self.assertNotIn("Traceback", result.stderr)

    def test_both_launched_hashes_are_required(self) -> None:
        for receiver, display in (("", B), (A, ""), (A, None), (A, "xyz"), (A, B.upper())):
            with self.subTest(receiver=receiver, display=display):
                self.assertEqual(self.check(record(), receiver, display), "drive_smoke_hash_failed")

    def test_cli_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-gate-") as directory:
            path = Path(directory) / "result.json"
            path.write_text(json.dumps(record()))
            ok, bad = run_check(path), run_check(path, receiver="c" * 64)
            empty = run_check(path, display="")
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertEqual((bad.returncode, bad.stdout.strip()), (3, "drive_smoke_build_mismatch"))
        self.assertEqual((empty.returncode, empty.stdout.strip()), (3, "drive_smoke_hash_failed"))

    def test_cli_refuses_nan_and_infinity_json(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-gate-") as directory:
            path = Path(directory) / "result.json"
            for constant in ("NaN", "Infinity", "-Infinity"):
                with self.subTest(constant=constant):
                    path.write_text(json.dumps(record()).replace('"duration_s": 600',
                                                                 f'"duration_s": {constant}'))
                    result = run_check(path)
                    self.assertEqual(result.returncode, 3, result.stderr)
                    self.assertEqual(result.stdout.strip(), "drive_smoke_malformed", result.stderr)


class LauncherGateTests(unittest.TestCase):
    """The perf launcher refuses every live stage before the collector starts."""

    def launch(self, root: Path, *extra: str, fail_display_hash: bool = False,
               swapped: bool = False, phone_setup_fails: bool = False,
               adb_line: str = f"{PHONE}              device usb:1-2.1 product:x model:FAKE",
               phone: str | None = PHONE) -> tuple[subprocess.CompletedProcess, str]:
        stub_dir = root / "bin"
        stub_dir.mkdir(exist_ok=True)
        log = root / "ssh.log"
        log.write_text("")
        (stub_dir / "ssh").write_text(f'''#!/usr/bin/env bash
printf '%s\\n' "$*" >> {str(log)!r}
case "$*" in
    *"bash -s -- "*) eval "${{@: -1}}"; exit $? ;;  # the remote stop, run on this "target"
    *"python3 -"*) if [ -n "${{STUB_COLLECTOR_SWAPPED:-}}" ]; then
                       printf '%s\\n' "$*" | grep -q -- "--phone-serial '{PHONE}'" || exit 1
                       echo "error: phone_identity_mismatch: another phone on --port" >&2
                       exit 2
                   fi
                   if [ -n "${{STUB_COLLECTOR_PHONE_SETUP:-}}" ]; then
                       echo "error: phone_setup_failed: maps: Error: Activity not started" >&2
                       exit 2
                   fi
                   exit 1 ;;
    *"stat -f -c %T /dev/shm"*) printf 'tmpfs 4000000 6000000\\n'; exit 0 ;;
    *sha256sum*aa-wired-receiver*) printf '%s  r\\n' {A}; exit 0 ;;
    *sha256sum*aa-dummy-display*) [ -n "${{FAIL_DISPLAY_HASH:-}}" ] && exit 1
                                  printf '%s  d\\n' {B}; exit 0 ;;
    *"adb devices -l"*) printf 'List of devices attached\\n%s\\n' "${{STUB_ADB_LINE:-}}"; exit 0 ;;
    *xrandr* | *drm*) printf 'connected\\n'; exit 0 ;;
    *pactl* | *pw-cli*) printf '0\\tfake\\tPipeWire\\n'; exit 0 ;;
esac
exit 0
''')
        (stub_dir / "ssh").chmod(0o755)
        env = {"PATH": f"{stub_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local", "AA_DISPLAY": ":0",
               "STUB_ADB_LINE": adb_line}
        if fail_display_hash:
            env["FAIL_DISPLAY_HASH"] = "1"
        if swapped:
            env["STUB_COLLECTOR_SWAPPED"] = "1"
        if phone_setup_fails:
            env["STUB_COLLECTOR_PHONE_SETUP"] = "1"
        process = subprocess.run(
            ["bash", str(LAUNCHER), "--mode", "wired", "--duration", "1800s",
             "--out", str(root / "out.json"), "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play",
             *(["--phone-serial", phone] if phone is not None else []), *extra],
            capture_output=True, text=True, timeout=120, check=False, env=env)
        return process, log.read_text()

    def assert_blocked(self, root: Path, reason: str, *extra: str, **kwargs) -> None:
        process, ssh = self.launch(root, *extra, **kwargs)
        self.assertEqual(process.returncode, 3, process.stderr)
        self.assertEqual(json.loads((root / "out.json").read_text())["blocked_on"], reason,
                         process.stderr)
        self.assertNotIn("python3 -", ssh, "the stage started without a valid drive smoke")

    def write(self, root: Path, name: str, doc: dict) -> str:
        path = root / name
        path.write_text(json.dumps(doc))
        return str(path)

    def test_no_or_wrong_smoke_blocks_before_the_collector(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            now = datetime.now(timezone.utc)
            self.assert_blocked(root, "drive_smoke_missing")
            mismatch = record(now, binaries={"receiver": {"sha256": "c" * 64}, "display": {"sha256": B}})
            self.assert_blocked(root, "drive_smoke_build_mismatch",
                                "--drive-smoke", self.write(root, "mismatch.json", mismatch))

    def test_unhashable_or_absent_display_blocks(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            good = self.write(root, "good.json", record(datetime.now(timezone.utc)))
            # Given a display the target cannot hash (sha256sum fails for it only).
            self.assert_blocked(root, "drive_smoke_hash_failed", "--drive-smoke", good,
                                fail_display_hash=True)
            # Given no display configured at all.
            self.assert_blocked(root, "drive_smoke_hash_failed", "--drive-smoke", good,
                                "--display", "")

    def test_live_freshness_ignores_now(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            finished = datetime.now(timezone.utc) - timedelta(hours=30)
            old = self.write(root, "old.json", record(finished))
            # Given --now set to an hour after the stale smoke: live stays on the real clock.
            near = (finished + timedelta(hours=1)).strftime("%Y-%m-%dT%H:%M:%SZ")
            self.assert_blocked(root, "drive_smoke_stale", "--drive-smoke", old, "--now", near)

    def test_soak_phone_must_be_the_smoke_phone_and_on_the_port(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            good = self.write(root, "good.json", record(datetime.now(timezone.utc)))
            # Given a smoke from another phone than the soak's.
            other = self.write(root, "other.json",
                               record(datetime.now(timezone.utc), phone_serial="OTHERPHONE9"))
            self.assert_blocked(root, "drive_smoke_phone_mismatch", "--drive-smoke", other)
            # Given the soak's serial not attached, attached on another port, offline, or absent.
            for adb_line in ("", f"{PHONE} device usb:1-2.3 model:FAKE",
                             f"{PHONE} offline usb:1-2.1"):
                with self.subTest(adb_line=adb_line):
                    self.assert_blocked(root, "drive_smoke_phone_unverified", "--drive-smoke", good,
                                        adb_line=adb_line)
            self.assert_blocked(root, "drive_smoke_phone_unverified", "--drive-smoke", good,
                                phone=None)

    def test_swap_after_the_check_is_caught_where_the_port_is_used(self) -> None:
        # Given the adb check passing for the soak phone, and then another phone
        # on the port when the collector's receiver opens its link (emulated by
        # the stub collector, which only reports it when it was handed the serial).
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            good = self.write(root, "good.json", record(datetime.now(timezone.utc)))
            process, ssh = self.launch(root, "--drive-smoke", good, swapped=True)
            # Then the verified serial was carried into the collector, and the
            # stage is BLOCKED with its own reason.
            self.assertEqual(process.returncode, 3, process.stderr)
            self.assertIn(f"--phone-serial '{PHONE}'", ssh)
            self.assertEqual(json.loads((root / "out.json").read_text())["blocked_on"],
                             "phone_identity_mismatch", process.stderr)

    def test_a_failed_phone_setup_blocks_with_its_own_reason(self) -> None:
        # Given a collector whose required adb setup (here the Maps launch) failed.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            good = self.write(root, "good.json", record(datetime.now(timezone.utc)))
            process, _ = self.launch(root, "--drive-smoke", good, phone_setup_fails=True)
            # Then the stage is BLOCKED phone_setup_failed, never collector_failed or a PASS.
            self.assertEqual(process.returncode, 3, process.stderr)
            self.assertEqual(json.loads((root / "out.json").read_text())["blocked_on"],
                             "phone_setup_failed", process.stderr)

    def test_matching_smoke_reaches_the_collector(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            good = self.write(root, "good.json", record(datetime.now(timezone.utc)))
            process, ssh = self.launch(root, "--drive-smoke", good)
            # The stub collector fails, so the stage is BLOCKED on that, not on the gate.
            self.assertEqual(json.loads((root / "out.json").read_text())["blocked_on"],
                             "collector_failed", process.stderr)
            self.assertIn("python3 -", ssh)
            # The stage drives the moving-map workload with its media (#137).
            self.assertIn("--workload moving-map --media-uri 'file:///sdcard/Music/fixture.opus'", ssh)

    def test_a_live_stage_needs_media_for_the_moving_map_workload(self) -> None:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-launcher-") as directory:
            root = Path(directory)
            for extra in ((), ("--media-uri", "file:///x'y")):
                process = subprocess.run(
                    ["bash", str(LAUNCHER), "--mode", "wired", "--duration", "1800s",
                     "--out", str(root / "out.json"), *extra],
                    capture_output=True, text=True, timeout=60, check=False,
                    env={"PATH": "/usr/bin:/bin", "AA_PERF_HOST": "fake.local"})
                self.assertEqual(process.returncode, 2, process.stderr)
                self.assertIn("usage error", process.stderr)
                self.assertFalse((root / "out.json").exists())



class CollectorPhoneBindingTests(unittest.TestCase):
    """The soak collector pins its receiver to the gate-verified phone (#137)."""

    def collect(self, root: Path, *extra: str, **env: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, "-B", str(COLLECTOR), "--receiver", str(PERF_FAKE_RECEIVER),
             "--port", "1-2.1", "--duration-seconds", "3", "--interval", "1",
             "--startup-timeout-seconds", "2", "--no-display", "--state-dir", str(root / "state"),
             "--allow-unoptimized-build", *extra],
            capture_output=True, text=True, timeout=120, check=False, env={**os.environ, **env})

    def test_same_phone_collects(self) -> None:
        with tempfile.TemporaryDirectory(prefix="collector-phone-") as directory:
            result = self.collect(Path(directory), "--phone-serial", PHONE)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["schema"], "aa-projection-perf-capture/4")

    def test_other_phone_at_the_first_link_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="collector-phone-") as directory:
            result = self.collect(Path(directory), "--phone-serial", PHONE,
                                  FAKE_RECEIVER_ATTACHED_SERIAL="OTHERPHONE9")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("error: phone_identity_mismatch:", result.stderr)
        self.assertEqual(result.stdout, "", "no capture for a run on another phone")

    def test_swap_mid_stage_is_refused(self) -> None:
        # Given the soak phone at the start and another phone at a reconnect.
        with tempfile.TemporaryDirectory(prefix="collector-phone-") as directory:
            result = self.collect(Path(directory), "--phone-serial", PHONE,
                                  FAKE_RECEIVER_SWAP_AFTER_MS="1500")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("error: phone_identity_mismatch:", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_without_a_serial_the_receiver_is_not_pinned(self) -> None:
        # (The live launcher always passes one; offline/tooling runs need not.)
        with tempfile.TemporaryDirectory(prefix="collector-phone-") as directory:
            result = self.collect(Path(directory), FAKE_RECEIVER_ATTACHED_SERIAL="OTHERPHONE9")
        self.assertEqual(result.returncode, 0, result.stderr)

FAKE_RECEIVER = """#!/usr/bin/env python3
import os, signal, subprocess, sys, time
directory = os.environ["FAKE_DIR"]
overflow_mode = os.environ.get("FAKE_RECEIVER_OVERFLOW", "")
state = {"stopping": False, "vframe": 0}
def stop(*_):
    state["stopping"] = True

def finish():
    if overflow_mode == "stderr_zero":
        print("stdout_log errno=105", flush=True)
        sys.exit(0)
    if overflow_mode:
        # A latched logger error never writes log_complete and exits nonzero.
        sys.exit(1)
    # Like the real receiver: a clean stop drains the log and exits 0.
    if state["vframe"] > 0:
        print('{"event":"video_ingress_summary","frames":%d}' % state["vframe"], flush=True)
    print('{"event":"stopping","duration_ms":0}', flush=True)
    print('{"event":"log_complete","runtime_dropped":0,"state_overflow":0,"media_rate_limited":0,'
          '"media_backpressure":0,"shutdown_dropped":0,"max_delivery_lag_ms":0}', flush=True)
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
grandchild = subprocess.Popen(["sleep", "300"])
with open(os.path.join(directory, "receiver.pids"), "w") as handle:
    handle.write(f"{os.getpid()} {grandchild.pid}")
print('{"event":"ready"}', flush=True)
time.sleep(0.5)
if os.environ.get("FAKE_RECEIVER_HEALTHY_STREAM"):
    # Like the real receiver (#90): the activation anchor carries its emission time.
    print('{"event":"active","emit_ns":%d}' % time.monotonic_ns(), flush=True)
else:
    print('{"event":"active"}', flush=True)
print('{"event":"video_profile","width":1280,"height":720,"fps":30,"codec":"h264"}', flush=True)
if os.environ.get("FAKE_RECEIVER_HEALTHY_STREAM"):
    start = time.monotonic_ns()
    slot = 40_000_000
    next_slot = start - 1_000_000_000
    vperiod = 1_000_000_000 // 30
    next_video = start
    overflow_at = start + int(float(os.environ.get("FAKE_RECEIVER_OVERFLOW_AT_S", "7.0")) * 1e9)
    while not state["stopping"]:
        now = time.monotonic_ns()
        while next_slot < now + 200_000_000:
            print('{"event":"audio_write_completed","scheduled_ns":%d,"scheduled_end_ns":%d,'
                  '"completed_ns":%d,"presented_ns":%d}'
                  % (next_slot, next_slot + slot, next_slot, next_slot + 10_000_000), flush=True)
            next_slot += slot
        while next_video <= now:
            vframe = state["vframe"]
            print('{"event":"video_ingress","frame":%d,"observed_ns":%d}' % (vframe, next_video), flush=True)
            print('{"event":"video_ipc_send","frame":%d,"observed_ns":%d,"timestamp_ns":%d,'
                  '"payload_bytes":4096}' % (vframe, next_video, next_video), flush=True)
            state["vframe"] = vframe + 1
            next_video += vperiod
        if overflow_mode and not state["stopping"] and now >= overflow_at:
            # Overflow submit_pending near cutoff: idr_* records are lost, g_running becomes false,
            # and teardown completes shortly after the cutoff exiting 1 (or stderr errno=105).
            if overflow_mode == "exit_before_stop":
                time.sleep(0.4)
                sys.exit(1)
            if overflow_mode == "stderr_zero":
                print("stdout_log errno=105", flush=True)
                time.sleep(0.5)
                sys.exit(0)
            time.sleep(0.5)
            sys.exit(1)
        time.sleep(0.05)
while not state["stopping"]:
    time.sleep(0.05)
# A signal can interrupt a telemetry write. Finish from ordinary control flow
# so the completion records never re-enter stdout's buffered writer.
finish()
"""

FAKE_DISPLAY = """#!/usr/bin/env python3
import os, signal, sys, threading, time
with open(os.path.join(os.environ["FAKE_DIR"], "display.pids"), "w") as handle:
    handle.write(str(os.getpid()))
healthy = os.environ.get("FAKE_DISPLAY_HEALTHY_STREAM")
stopping = False
if healthy:
    def stop(*_):
        global stopping
        stopping = True
    signal.signal(signal.SIGTERM, stop)
    time.sleep(0.55)
t0 = time.monotonic_ns()
print('{"event":"video_presented","frame":0,"scheduled_ns":%d,"completed_ns":%d,"count":1}'
      % (t0 - 22_000_000, t0), flush=True)
if healthy:
    def drain():
        for _ in sys.stdin:
            pass
    threading.Thread(target=drain, daemon=True).start()
    frame = 1
    while not stopping:
        target = t0 + (frame * 10**9) // 30
        now = time.monotonic_ns()
        if target > now:
            time.sleep((target - now) / 1e9)
        if stopping:
            break
        print('{"event":"video_presented","frame":%d,"scheduled_ns":%d,"completed_ns":%d,"count":1}'
              % (frame, target - 22_000_000, target), flush=True)
        frame += 1
    # The runner may have signalled during print; complete outside the handler.
    print('{"event":"telemetry_complete"}', flush=True)
    os._exit(0)
elif not os.environ.get("FAKE_DISPLAY_STALL"):
    for _ in sys.stdin:
        pass
time.sleep(300)
"""

# The fake phone: media player state, pidof, USB re-enumeration after setFunctions.
FAKE_ADB = (ROOT / "tests/perf/fixtures/wired_perf/fake_phone_adb.sh").read_text()

# Run the real runner in a child Python with only the host-wide process scan
# stubbed (a compiler elsewhere on this machine must not block the test).
# DRIVE_HOOK reproduces the two re-review races:
#   spawn    SIGTERM queued inside Popen, right after the receiver exists and
#            before the runner has its handle (records the child's SigBlk);
#   cleanup  SIGINT delivered at cleanup entry (first SIG_IGN install or first
#            child stop), after a mid-drive SIGTERM.
DRIVER = """import os, signal, subprocess, sys, time
sys.path.insert(0, sys.argv[1])
import aa_drive_smoke
aa_drive_smoke._comms = lambda: []
hook, fake = os.environ.get("DRIVE_HOOK", ""), os.environ["FAKE_DIR"]
fired = []
if hook == "spawn":
    class Hooked(subprocess.Popen):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            if kwargs.get("start_new_session") and not fired:
                fired.append(self.pid)
                pids = os.path.join(fake, "receiver.pids")
                deadline = time.monotonic() + 10
                while not os.path.exists(pids) and time.monotonic() < deadline:
                    time.sleep(0.05)
                status = open(f"/proc/{self.pid}/status").read()
                with open(os.path.join(fake, "sigblk"), "w") as handle:
                    handle.write(next(l for l in status.splitlines() if l.startswith("SigBlk:")))
                os.kill(os.getpid(), signal.SIGTERM)
    subprocess.Popen = Hooked
elif hook == "cleanup":
    # Fire at whichever cleanup entry point comes first: a handler change to
    # SIG_IGN (the gap the re-review reproduced) or stopping the first child.
    def second_signal():
        if not fired:
            fired.append(1)
            os.kill(os.getpid(), signal.SIGINT)
    real_stop, real_signal = aa_drive_smoke._stop, signal.signal
    def hooked_stop(process):
        second_signal()
        real_stop(process)
    def hooked_signal(signum, handler):
        previous = real_signal(signum, handler)
        if handler is signal.SIG_IGN:
            second_signal()
        return previous
    aa_drive_smoke._stop = hooked_stop
    aa_drive_smoke.signal.signal = hooked_signal
elif hook == "stall":
    # The fake display never reads stdin (FAKE_DISPLAY_STALL). Shrink its pipe
    # and fill it, then hand the runner a blocking fd, as a stalled GUI would.
    import fcntl
    real_spawn = aa_drive_smoke._spawn
    def hooked_spawn(children, command, **kwargs):
        process = real_spawn(children, command, **kwargs)
        if kwargs.get("stdin") is subprocess.PIPE:
            fd = process.stdin.fileno()
            fcntl.fcntl(fd, 1031, 4096)  # F_SETPIPE_SZ
            os.set_blocking(fd, False)
            try:
                while True:
                    os.write(fd, b"x" * 4096)
            except BlockingIOError:
                pass
            os.set_blocking(fd, True)
            open(os.path.join(fake, "pipe.full"), "w").close()
        return process
    aa_drive_smoke._spawn = hooked_spawn
elif hook == "passing":
    # The drive's own analysis passes, so only the cleanup can stop a PASS.
    aa_drive_smoke.analyze_dir = lambda out: {"verdict": "PASS", "criteria": []}
elif hook == "overflow":
    # Keep both gates scorable during the six-second fake drive.
    aa_drive_smoke.WINDOW_S = 1
    aa_drive_smoke.FPS_STARTUP_GRACE_S = 0
    aa_drive_smoke.av_contract.AV_STARTUP_GRACE_S = 0
if os.environ.get("FAKE_TRACE_CONTROL_SENDS"):
    import atexit, json
    sends = []
    send_control = aa_drive_smoke.moving_map.send_control
    def traced_send(fd, data, stopped, **options):
        started = time.monotonic_ns()
        outcome = send_control(fd, data, stopped, **options)
        if outcome == "sent":
            sends.append((started, data.decode().strip()))
        return outcome
    def save_sends():
        with open(os.path.join(fake, "control.json"), "w") as output:
            json.dump(sends, output)
    aa_drive_smoke.moving_map.send_control = traced_send
    atexit.register(save_sends)
sys.exit(aa_drive_smoke.main(sys.argv[2:]))
"""


def alive(pid: int) -> bool:
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except (OSError, IndexError):
        return False
    return state != "Z"


class RunnerSignalTests(unittest.TestCase):
    """SIGTERM/SIGINT only set a flag; the runner always reaches its one cleanup."""

    def start(self, root: Path, hook: str = "", *extra: str,
              component: str | None = "org.example.player/.Play", **env_extra: str) -> subprocess.Popen:
        build, bin_dir = root / "build", root / "bin"
        build.mkdir()
        bin_dir.mkdir()
        (build / "CMakeCache.txt").write_text("CMAKE_BUILD_TYPE:STRING=Release\n")
        for path, body in ((build / "aa-wired-receiver", FAKE_RECEIVER),
                           (build / "aa-dummy-display", FAKE_DISPLAY), (bin_dir / "adb", FAKE_ADB)):
            path.write_text(body)
            path.chmod(0o755)
        (root / "store.json").write_text("{}")
        env = dict(os.environ, FAKE_DIR=str(root), DRIVE_HOOK=hook, PATH=f"{bin_dir}:/usr/bin:/bin",
                   FAKE_ADB_LOG=str(root / "adb.log"))
        if hook == "stall":
            env["FAKE_DISPLAY_STALL"] = "1"
        env.update(env_extra)
        if component is not None:
            extra = ("--media-component", component, *extra)
        return subprocess.Popen(
            [sys.executable, "-B", "-c", DRIVER, str(SMOKE.parent), "run",
             "--serial", "FAKESERIAL", "--port", "9-9", "--build-dir", str(build),
             "--store", str(root / "store.json"), "--display-env", ":99",
             "--media-uri", "file:///sdcard/Music/fake.opus", *extra,
             "--out", str(root / "out")], env=env, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True)

    def wait_for(self, *paths: Path) -> None:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline and not all(p.exists() for p in paths):
            time.sleep(0.1)
        self.assertTrue(all(p.exists() for p in paths), paths)

    def pids(self, root: Path) -> list[int]:
        out = [int(x) for x in (root / "receiver.pids").read_text().split()]
        if (root / "display.pids").exists():
            out.append(int((root / "display.pids").read_text()))
        return out

    def finish(self, root: Path, runner: subprocess.Popen, signum: int) -> None:
        """Then: exit 128+signum, every child and grandchild gone, USB restored, result written."""
        output, _ = runner.communicate(timeout=60)
        pids = self.pids(root)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and any(alive(pid) for pid in pids):
            time.sleep(0.1)
        self.assertEqual(runner.returncode, 128 + signum, output)
        self.assertFalse([pid for pid in pids if alive(pid)], output)
        result = json.loads((root / "out" / "result.json").read_text())
        self.assertEqual((result["verdict"], result["blocked_on"]), ("BLOCKED", "interrupted"))
        adb = (root / "adb.log").read_text().splitlines()
        self.assertEqual(adb[-1], "-s FAKESERIAL shell svc usb setFunctions mtp", adb)
        # The player was stopped and verified before the USB switch.
        self.assertEqual(result["cleanup_failures"], [], adb)

    def scenario(self, hook: str, external_sigterm: bool, check) -> None:
        with tempfile.TemporaryDirectory(prefix=f"drive-smoke-signal-{hook or 'mid'}-") as directory:
            root = Path(directory)
            runner = self.start(root, hook)
            try:
                check(root, runner)
            finally:
                if runner.poll() is None:
                    runner.kill()
                for pid in (self.pids(root) if (root / "receiver.pids").exists() else []):
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass

    def test_sigterm_mid_drive_stops_both_children_and_their_groups(self) -> None:
        def check(root: Path, runner: subprocess.Popen) -> None:
            # Given the runner mid-drive with both fake children running.
            self.wait_for(root / "receiver.pids", root / "display.pids")
            time.sleep(1.5)
            self.assertTrue(all(alive(pid) for pid in self.pids(root)))
            # When it is sent SIGTERM.
            runner.send_signal(signal.SIGTERM)
            self.finish(root, runner, signal.SIGTERM)
        self.scenario("", True, check)

    def test_cleanup_stops_and_verifies_the_player_before_the_usb_switch(self) -> None:
        # Given a drive with an explicit media component (the player is known).
        with tempfile.TemporaryDirectory(prefix="drive-smoke-cleanup-") as directory:
            root = Path(directory)
            runner = self.start(root, "", "--duration", "3")
            try:
                output, _ = runner.communicate(timeout=90)
            finally:
                if runner.poll() is None:
                    runner.kill()
                if (root / "receiver.pids").exists():
                    for pid in self.pids(root):
                        try:
                            os.kill(pid, signal.SIGKILL)
                        except ProcessLookupError:
                            pass
            adb = (root / "adb.log").read_text().splitlines()
            result = json.loads((root / "out" / "result.json").read_text())
            running = (root / "adb.log.phone" / "running.org.example.player").exists()
        # Then the player was force-stopped and verified gone (with settle re-check), then USB switched.
        self.assertEqual(adb[-4:], ["-s FAKESERIAL shell am force-stop org.example.player",
                                    "-s FAKESERIAL shell pidof org.example.player",
                                    "-s FAKESERIAL shell pidof org.example.player",
                                    "-s FAKESERIAL shell svc usb setFunctions mtp"], output)
        self.assertFalse(running, adb)
        self.assertEqual(result["cleanup_failures"], [], output)

    def run_to_end(self, root: Path, *args, **kwargs) -> tuple[subprocess.CompletedProcess, str]:
        runner = self.start(root, *args, **kwargs)
        try:
            output, _ = runner.communicate(timeout=90)
        finally:
            if runner.poll() is None:
                runner.kill()
            if (root / "receiver.pids").exists():
                for pid in self.pids(root):
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
        return runner, output

    def test_an_omitted_media_component_is_refused_before_the_phone_is_touched(self) -> None:
        for component in (None, "org.example.player", "player/.Play", "a/b/c"):
            with self.subTest(component=component), \
                    tempfile.TemporaryDirectory(prefix="drive-smoke-component-") as directory:
                root = Path(directory)
                runner, output = self.run_to_end(root, "", "--duration", "3", component=component)
                self.assertEqual(runner.returncode, 2, output)
                self.assertFalse((root / "adb.log").exists(), "the phone was touched")
                self.assertFalse((root / "out" / "result.json").exists())

    def test_a_player_that_is_not_shown_stopped_blocks_a_passing_drive(self) -> None:
        # Given a drive whose analysis passes, and a player that never stops.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-stuck-") as directory:
            root = Path(directory)
            runner, output = self.run_to_end(root, "passing", "--duration", "3",
                                             FAKE_ADB_STUCK="org.example.player")
            result = json.loads((root / "out" / "result.json").read_text())
        # Then the drive is BLOCKED by name (exit 3), so the soak gate refuses it.
        self.assertEqual(runner.returncode, 3, output)
        self.assertEqual((result["verdict"], result["blocked_on"]),
                         ("BLOCKED", "cleanup:media_not_stopped"), output)
        self.assertTrue(result["cleanup_failures"][0].startswith("media_stop_unverified"))
        self.assertEqual(smoke.check_record(result, receiver_sha256=A, display_sha256=B,
                                            phone_serial="FAKESERIAL", now=NOW)[0] is None, False)
        # And the same drive with a player that does stop passes.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-stuck-") as directory:
            runner, output = self.run_to_end(Path(directory), "passing", "--duration", "3")
        self.assertEqual(runner.returncode, 0, output)

    def test_media_is_relaunched_when_audio_stops(self) -> None:
        # Given a 12 s drive whose (fake) receiver never logs an audio write.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-media-") as directory:
            root = Path(directory)
            runner = self.start(root, "", "--duration", "12")
            try:
                output, _ = runner.communicate(timeout=90)
            finally:
                if runner.poll() is None:
                    runner.kill()
                if (root / "receiver.pids").exists():
                    for pid in self.pids(root):
                        try:
                            os.kill(pid, signal.SIGKILL)
                        except ProcessLookupError:
                            pass
            # Then the media intent was re-sent during the drive, Maps brought back
            # each time, and the run still fails on coverage (no audio arrived).
            adb = (root / "adb.log").read_text().splitlines()
            media = [line for line in adb if "-d file:///sdcard/Music/fake.opus" in line]
            maps = [line for line in adb if "com.google.android.apps.maps" in line]
            result = json.loads((root / "out" / "result.json").read_text())
            self.assertGreaterEqual(result["media_relaunches"], 1, output)
            self.assertEqual(len(media), 1 + result["media_relaunches"], adb)
            self.assertEqual(len(maps), 1 + result["media_relaunches"], adb)
            self.assertFalse(criterion(result, "av_signed_contract")["clauses"]["coverage"])

    def test_signal_queued_right_after_child_creation(self) -> None:
        def check(root: Path, runner: subprocess.Popen) -> None:
            # Given SIGTERM arriving inside Popen, before _spawn returns the handle.
            self.finish(root, runner, signal.SIGTERM)
            # Then the receiver was still tracked and stopped; the display never started;
            # and the child ran with the stop signals unblocked.
            self.assertFalse((root / "display.pids").exists())
            mask = int((root / "sigblk").read_text().split()[1], 16)
            self.assertEqual(mask & ((1 << (signal.SIGTERM - 1)) | (1 << (signal.SIGINT - 1))), 0)
        self.scenario("spawn", False, check)

    def test_second_signal_during_cleanup_entry(self) -> None:
        def check(root: Path, runner: subprocess.Popen) -> None:
            # Given SIGTERM mid-drive and SIGINT as cleanup stops its first child.
            self.wait_for(root / "receiver.pids", root / "display.pids")
            time.sleep(1.5)
            runner.send_signal(signal.SIGTERM)
            # Then cleanup still completes and the first signal is the one reported.
            self.finish(root, runner, signal.SIGTERM)
        self.scenario("cleanup", True, check)

    def test_sigterm_while_display_control_pipe_is_full(self) -> None:
        def check(root: Path, runner: subprocess.Popen) -> None:
            # Given a display that stopped draining its full control pipe.
            self.wait_for(root / "receiver.pids", root / "display.pids", root / "pipe.full")
            time.sleep(0.5)
            # When the runner is sent SIGTERM mid-write.
            runner.send_signal(signal.SIGTERM)
            # Then it still reaches cleanup promptly.
            self.finish(root, runner, signal.SIGTERM)
        self.scenario("stall", True, check)

    def test_stalled_display_control_fails_the_run(self) -> None:
        def check(root: Path, runner: subprocess.Popen) -> None:
            # Given a full control pipe and no stop, the run ends as FAIL within the stall timeout.
            output, _ = runner.communicate(timeout=60)
            self.assertEqual(runner.returncode, 1, output)
            result = json.loads((root / "out" / "result.json").read_text())
            self.assertEqual(result["failure"], "display control input stalled")
            self.assertEqual(result["verdict"], "FAIL")
            self.assertFalse([pid for pid in self.pids(root) if alive(pid)], output)
        self.scenario("stall", False, check)

    def test_logger_overflow_near_cutoff_never_passes(self) -> None:
        # Control: a healthy 6s stream passes end-to-end when the receiver exits 0.
        with tempfile.TemporaryDirectory(prefix="drive-smoke-healthy-") as directory:
            root = Path(directory)
            runner, output = self.run_to_end(
                root, "overflow", "--duration", "6",
                FAKE_RECEIVER_HEALTHY_STREAM="1", FAKE_DISPLAY_HEALTHY_STREAM="1")
            result = json.loads((root / "out" / "result.json").read_text())
            self.assertEqual(runner.returncode, 0, output)
            self.assertEqual(result["verdict"], "PASS", result)

        # Regression: submit_pending overflows near the cutoff (IDR events lost,
        # receiver still alive at window_end_ns, then exits 1 or logs stdout_log errno=105).
        for mode in ("1", "stderr_zero"):
            with self.subTest(mode=mode), \
                    tempfile.TemporaryDirectory(prefix="drive-smoke-overflow-") as directory:
                root = Path(directory)
                runner, output = self.run_to_end(
                    root, "overflow", "--duration", "6",
                    FAKE_RECEIVER_HEALTHY_STREAM="1", FAKE_DISPLAY_HEALTHY_STREAM="1",
                    FAKE_RECEIVER_OVERFLOW=mode)
                run_doc = json.loads((root / "out" / "run.json").read_text())
                result = json.loads((root / "out" / "result.json").read_text())
                self.assertTrue(run_doc["receiver_alive_at_end"], run_doc)
                self.assertNotEqual(result["verdict"], "PASS", result)
                self.assertNotEqual(runner.returncode, 0, output)
                self.assertEqual(result["verdict"], "FAIL", result)
                self.assertEqual(runner.returncode, 1, output)

    def test_p3_1_continuous_motion_stops_at_phase_end(self) -> None:
        # P3-1 regression: drags must stop at phase_end_ns (the scored end).
        with tempfile.TemporaryDirectory(prefix="drive-smoke-phase-end-") as directory:
            root = Path(directory)
            runner, output = self.run_to_end(
                root, "overflow", "--duration", "6",
                FAKE_RECEIVER_HEALTHY_STREAM="1", FAKE_DISPLAY_HEALTHY_STREAM="1",
                FAKE_TRACE_CONTROL_SENDS="1")
            if runner.returncode:
                result = root / "out" / "result.json"
                self.fail(output + (result.read_text() if result.exists() else ""))
            run_doc = json.loads((root / "out" / "run.json").read_text())
            phase = run_doc["continuous_motion_phase"]
            self.assertGreater(phase["drags"], 0, phase)
            drag_ns = phase.get("drag_ns")
            self.assertIsInstance(drag_ns, list, phase)
            self.assertGreater(len(drag_ns), 0, phase)
            self.assertTrue(all(type(t) is int and phase["start_ns"] <= t <= phase["end_ns"]
                                for t in drag_ns), phase)
            self.assertEqual(drag_ns, sorted(drag_ns), phase)
            # Window ran through the >= 1.0 s drain tail past phase_end_ns...
            self.assertGreaterEqual(run_doc["window_end_ns"] - phase["end_ns"], 1_000_000_000, run_doc)
            # Judge the sender's decisions. The display can drain buffered
            # input later, and a gesture interrupted at cutoff needs one up.
            sends = json.loads((root / "control.json").read_text())
            self.assertTrue(sends)
            late = [command for at, command in sends if at > phase["end_ns"]]
            self.assertLessEqual(len(late), 1, sends[-5:])
            if late:
                self.assertGreaterEqual(len(sends), 2, sends)
                previous = sends[-2][1].split(" ", 2)
                self.assertIn(previous[1], ("down", "move"), sends[-5:])
                self.assertEqual(late[0], f"touch up {previous[2]}", sends[-5:])


class SameContentTests(unittest.TestCase):
    """av_same_content: a delay of one stream only, which the signed pairs cannot see."""

    def build(self, offset=lambda at_s: 34, *, pair_ms: float = 17.0, duration: int = 120,
              policy: str | None = "phone", transport: str = "wireless", field: bool = True) -> Run:
        # The A26 at ba947b7a: pair window means 14.3-19.4 ms, offsets 31-37 ms.
        run = Run(duration=duration).skew(lambda at_s: pair_ms)
        if transport == "wireless":
            run.run["transport"] = "wireless"
            run.receiver[2] = {"event": "diag", "kind": "session_state_changed", "session": 1, "to_state": "active",
                               "mono_ns": ACTIVE}
        if policy is not None:
            run.receiver.append({"event": f"{transport}_media_policy", "video_pacing": policy})
        # One record a second, just behind its frame's send record, as the outlet logs them.
        for k in range(duration + 1):
            at = run.first + k * S
            run.receiver.append({"event": "video_ipc_send", "observed_ns": at})
            record = {"event": "video_sent", "units": 1 + 30 * k}
            if field:
                record["av_role_offset_ms"] = offset(k)
            run.receiver.append(record)
        return run

    def result(self, run: Run) -> tuple[dict, dict]:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-") as directory:
            result = smoke.analyze_dir(run.write(Path(directory)))
        # Whatever it says, the signed contract is judged as before.
        self.assertTrue(criterion(result, "av_signed_contract")["passed"])
        return result, criterion(result, "av_same_content")

    def blocked(self, run: Run, why: str) -> dict:
        result, same = self.result(run)
        self.assertEqual(result["verdict"], "BLOCKED", same)
        self.assertEqual(result["blocked_on"], f"av_same_content:{why}")
        self.assertEqual(same["inconclusive"], why)
        return same

    def test_superseded_malformed_offset_before_first_paint(self) -> None:
        run = self.build()
        first_send = next(i for i, row in enumerate(run.receiver)
                          if isinstance(row, dict) and row.get("event") == "video_ipc_send")
        run.receiver[first_send:first_send] = [
            {"event": "video_sent", "emit_ns": run.first - S, "av_role_offset_ms": "bad"},
            {"event": "video_sent", "emit_ns": run.first - S // 2, "av_role_offset_ms": 34},
        ]
        self.assertEqual(self.result(run)[0]["verdict"], "PASS")
        del run.receiver[first_send + 1]
        self.blocked(run, "role_offset_unusable")

    def test_the_live_shape_passes(self) -> None:
        result, same = self.result(self.build(lambda at_s: 31 + at_s % 7))
        self.assertEqual(result["verdict"], "PASS", result["criteria"])
        self.assertIs(same["passed"], True)
        self.assertEqual((same["windows"], same["judged_windows"], same["window_coverage"]), (24, 24, 1.0))
        self.assertGreaterEqual(same["estimate_min_ms"], -20.0)
        self.assertLessEqual(same["estimate_max_ms"], -14.0)
        # The sign: audio's link 34 ms later than video's shows the video early.
        _, flat = self.result(self.build())
        self.assertAlmostEqual(flat["estimate_min_ms"], 17.0 - 34.0, places=3)

    def test_an_audio_only_delay_fails_while_the_pairs_pass(self) -> None:
        for added in (80, 100):
            with self.subTest(added=added):
                # From the first minute on: audio's own stamps move with it.
                result, same = self.result(self.build(lambda at_s, d=added: 34 + (d if at_s >= 60 else 0)))
                self.assertEqual(result["verdict"], "FAIL")
                self.assertIs(same["passed"], False)
                self.assertAlmostEqual(same["estimate_min_ms"], 17.0 - 34.0 - added, places=3)
                self.assertEqual([w["offset_s"] for w in same["failing_windows"]], list(range(60, 120, 5)))

    def test_a_video_only_delay_fails_too(self) -> None:
        _, same = self.result(self.build(lambda at_s: -66))
        self.assertIs(same["passed"], False)
        self.assertAlmostEqual(same["estimate_max_ms"], 83.0, places=3)

    def test_the_limit_is_the_signed_contracts_window_mean(self) -> None:
        self.assertEqual(smoke.av_same_content.SAME_CONTENT_MAX_ABS_MS, smoke.AV_MEAN_MAX_ABS_MS)
        for offset, passed in ((57, True), (58, False), (-23, True), (-24, False)):
            with self.subTest(offset=offset):
                # 17 - 57 = -40 exactly, 17 + 23 = 40 exactly.
                self.assertIs(self.result(self.build(lambda at_s, o=offset: o))[1]["passed"], passed)

    def test_one_bad_window_fails_the_drive(self) -> None:
        _, same = self.result(self.build(lambda at_s: 134 if 50 <= at_s < 55 else 34))
        self.assertEqual([w["offset_s"] for w in same["failing_windows"]], [50])

    def test_a_window_uses_the_mean_of_its_offsets(self) -> None:
        # #256: each record is the mean mapping of its second of frames, as the
        # pairs' mean is of the window's: one second 466 ms off moves it a fifth of that.
        _, same = self.result(self.build(lambda at_s: 500 if at_s == 54 else 34))
        self.assertIs(same["passed"], False)
        self.assertEqual([w["offset_s"] for w in same["failing_windows"]], [50])
        self.assertAlmostEqual(same["failing_windows"][0]["role_offset_ms"], (4 * 34 + 500) / 5)

    def test_nulls_at_startup_and_after_a_silence_are_skipped(self) -> None:
        result, same = self.result(self.build(
            lambda at_s: None if at_s < 6 or 40 <= at_s < 50 else 34))
        self.assertEqual(result["verdict"], "PASS", same)
        # Withheld: 0 and 5, 40 and 45, and 35 and 50, which touch the nulls at 40 and 49.
        self.assertEqual((same["judged_windows"], same["withheld_windows"], same["null_offsets"]), (18, 6, 16))
        self.assertAlmostEqual(same["window_coverage"], 18 / 22)

    def test_a_null_in_a_window_or_next_to_it_withholds_it(self) -> None:
        # #256 review P2: a restart in the interval of any record that covers the
        # window. Its pairs then mix two mappings the offsets do not describe.
        for null_at, withheld in ((52, [50]), (50, [45, 50]), (54, [50, 55]), (55, [50, 55])):
            with self.subTest(null_at=null_at):
                # Over the limit but withheld, so it fails nothing.
                result, same = self.result(self.build(
                    lambda at_s, n=null_at, w=withheld: None if at_s == n else 134 if at_s // 5 * 5 in w else 34))
                self.assertEqual(result["verdict"], "PASS", same)
                self.assertEqual(same["withheld_windows"], len(withheld))
                self.assertEqual(same["judged_windows"], 24 - len(withheld))
        # Without it, the same window fails.
        _, same = self.result(self.build(lambda at_s: 134 if 50 <= at_s < 55 else 34))
        self.assertEqual([w["offset_s"] for w in same["failing_windows"]], [50])

    def test_a_window_no_record_follows_is_not_judged(self) -> None:
        run = self.build()
        last = max(i for i, e in enumerate(run.receiver) if isinstance(e, dict) and e.get("event") == "video_sent")
        del run.receiver[last]  # the record at 120 s, after the last window
        _, same = self.result(run)
        self.assertEqual((same["judged_windows"], same["withheld_windows"]), (23, 1))
        self.assertIs(same["passed"], True)

    def test_a_bad_window_inside_the_grace_counts(self) -> None:
        self.assertIs(self.result(self.build(lambda at_s: 134 if 5 <= at_s < 10 else 34))[1]["passed"], False)

    def test_too_much_of_the_drive_unjudged_is_blocked(self) -> None:
        # 22 windows after the grace: 18 judged is 82 %, 17 is 77 % (nulls from
        # 40 s withhold the windows before and after too).
        ok, _ = self.result(self.build(lambda at_s: None if 40 <= at_s < 50 else 34))
        self.assertEqual(ok["verdict"], "PASS")
        same = self.blocked(self.build(lambda at_s: None if 40 <= at_s < 55 else 34), "window_coverage")
        self.assertIsNone(same["passed"])
        # A failing window is a failure however little was judged.
        result, _ = self.result(self.build(lambda at_s: None if 40 <= at_s else 134))
        self.assertEqual(result["verdict"], "FAIL")

    def test_phone_pacing_without_usable_offsets_is_blocked(self) -> None:
        self.blocked(self.build(lambda at_s: None), "no_role_offset")  # all null
        self.blocked(self.build(field=False), "no_role_offset")  # the field is missing
        self.blocked(self.build(lambda at_s: 34 if at_s < 10 else None), "no_usable_window")
        self.blocked(self.build(lambda at_s: "34"), "no_role_offset")  # not numbers
        self.blocked(self.build(lambda at_s: True if at_s == 30 else 34), "role_offset_unusable")
        self.blocked(self.build(lambda at_s: float("nan") if at_s == 30 else 34), "role_offset_unusable")
        run = self.build()
        run.receiver = [e for e in run.receiver
                        if not (isinstance(e, dict) and e.get("event") == "video_sent")]
        self.blocked(run, "no_role_offset")
        untimed = self.build()
        untimed.receiver = [e for e in untimed.receiver
                            if not (isinstance(e, dict) and e.get("event") == "video_ipc_send")]
        self.blocked(untimed, "no_role_offset")

    def test_a_window_with_hardly_any_pairs_is_not_judged(self) -> None:
        run = self.build(lambda at_s: 134 if 50 <= at_s < 55 else 34)
        lo, hi = run.first + 50 * S, run.first + 55 * S
        kept = [t for t in run.paints if lo <= t < hi]
        for count, judged in ((29, 23), (30, 24)):
            run.paints = [t for t in run.paints if not lo <= t < hi or t in kept[:count]]
            self.assertEqual(self.sparse(run)["judged_windows"], judged)
            run.paints = sorted({*run.paints, *kept})

    def sparse(self, run: Run) -> dict:
        with tempfile.TemporaryDirectory(prefix="drive-smoke-") as directory:
            return criterion(smoke.analyze_dir(run.write(Path(directory))), "av_same_content")

    def test_not_applicable_without_phone_pacing(self) -> None:
        for name, run in (("pacing off", self.build(policy="arrival", field=False)),
                          # The zero-hold run reports the field and paces nothing.
                          ("zero hold", self.build(lambda at_s: None, policy="arrival")),
                          ("wired", self.build(policy="arrival", field=False, transport="wired")),
                          ("before #255", self.build(policy=None, field=False))):
            with self.subTest(name):
                result, same = self.result(run)
                self.assertEqual(result["verdict"], "PASS", result.get("blocked_on"))
                self.assertIsNone(same["passed"])
                self.assertIs(same["applicable"], False)
                self.assertEqual(same["reason"], "phone_pacing_off")
        # The field alone says it paces (the policy line is not needed).
        self.assertIs(self.result(self.build(lambda at_s: 134, policy=None))[1]["passed"], False)

    def test_lost_records_block_either_way(self) -> None:
        for offset in (34, 134):
            run = self.build(lambda at_s, o=offset: o)
            run.receiver_tail = [dict(LOG_COMPLETE, media_backpressure=1)]
            result, same = self.result(run)
            self.assertEqual(result["verdict"], "BLOCKED")
            self.assertEqual(same["inconclusive"], "media_telemetry_lost")
        run = self.build()
        run.display_tail = []
        self.assertIn("av_same_content:display_log_incomplete", self.result(run)[0]["blocked_on"])
        # Without the policy line, a lost one may be what made it applicable.
        run = self.build(policy=None, field=False)
        run.receiver_tail = [dict(LOG_COMPLETE, state_overflow=1, runtime_dropped=1)]
        self.assertIn("av_same_content:receiver_state_log_lost", self.result(run)[0]["blocked_on"])

    def test_an_unstamped_active_blocks_it(self) -> None:
        run = self.build()
        run.receiver[2] = {"event": "diag", "kind": "session_state_changed", "session": 1, "to_state": "active"}
        self.assertIn("av_same_content:active_unstamped", self.result(run)[0]["blocked_on"])

    def test_a_wired_receivers_own_stamp_times_the_offset(self) -> None:
        run = self.build(policy="phone", transport="wired")
        at = run.first
        for event in run.receiver:
            if isinstance(event, dict) and event.get("event") == "video_sent":
                event["emit_ns"], at = at, at + S
        run.receiver = [e for e in run.receiver
                        if not (isinstance(e, dict) and e.get("event") == "video_ipc_send")]
        result, same = self.result(run)
        self.assertEqual((result["verdict"], same["judged_windows"]), ("PASS", 24), result["criteria"])


class SendControlTests(unittest.TestCase):
    def test_full_pipe_returns_stalled_or_stopped_without_blocking(self) -> None:
        read_fd, write_fd = os.pipe()
        try:
            os.set_blocking(write_fd, False)
            try:
                while True:
                    os.write(write_fd, b"x" * 4096)
            except BlockingIOError:
                pass
            stop = smoke.StopFlag()
            started = time.monotonic()
            self.assertEqual(smoke._send_control(write_fd, b"touch up 1 1\n", stop, timeout=0.3), "stalled")
            self.assertLess(time.monotonic() - started, 1.0)
            stop(signal.SIGTERM, None)
            self.assertEqual(smoke._send_control(write_fd, b"touch up 1 1\n", stop), "stopped")
            os.read(read_fd, 65536)
            self.assertEqual(smoke._send_control(write_fd, b"touch up 1 1\n", smoke.StopFlag()), "sent")
            os.close(read_fd)
            read_fd = -1
            self.assertEqual(smoke._send_control(write_fd, b"x", smoke.StopFlag()), "closed")
        finally:
            for fd in (read_fd, write_fd):
                if fd >= 0:
                    os.close(fd)


class VideoPacingTests(unittest.TestCase):
    def _pacing_records(self, *, count: int = 20, offset_ms: int = 5,
                        display_io_errors: int = 0) -> tuple[list[dict], list[dict]]:
        ms = 1_000_000
        refresh = 16_666_667
        t0 = 10_000 * ms
        rec, disp = [], []
        for i in range(count):
            stamp = t0 + i * 33_333_333
            slot = stamp + 120 * ms
            at = slot + offset_ms * ms
            rec.append({"event": "video_release", "frame": i + 1, "timestamp_ns": stamp,
                        "stream_epoch": 1, "slot_ns": slot, "arrived_ns": slot, "released_ns": slot})
            disp.append({"event": "video_outcome", "kind": "presented", "frame": i + 1,
                         "timestamp_ns": stamp, "generation": 1, "offered_ns": at, "at_ns": at,
                         "owed_since_ns": at, "last_pass_ns": None, "refresh_ns": refresh})
        rec.append({"event": "pacing_log_end", "dropped": 0, "io_errors": 0})
        disp.append({"event": "pacing_log_end", "dropped": 0, "io_errors": display_io_errors})
        return rec, disp

    def _write_jsonl(self, path: Path, records: list[dict]) -> None:
        path.write_text("".join(json.dumps(e) + "\n" for e in records), encoding="utf-8")

    def test_report_includes_video_pacing_when_logs_exist_and_never_gates(self) -> None:
        # Even when every frame is late (>2 refreshes), the drive smoke PASS verdict is unchanged.
        rec, disp = self._pacing_records(count=25, offset_ms=60)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-pacing-") as directory:
            out = Run(duration=30).write(Path(directory))
            self._write_jsonl(out / "receiver-pacing.jsonl", rec)
            self._write_jsonl(out / "display-pacing.jsonl", disp)
            result = smoke.analyze_dir(out)
            self.assertEqual(result["verdict"], "PASS", result["criteria"])
            vp = result["video_pacing"]
            self.assertTrue(vp["available"], vp)
            self.assertTrue(vp["complete"])
            self.assertEqual((vp["presented_joined"], vp["presented_unjoined"], vp["late"]), (25, 0, 25))
            self.assertAlmostEqual(vp["lateness_ms"]["p50"], 60.0, places=3)
            proc = subprocess.run([sys.executable, "-B", str(SMOKE), "analyze", str(out)],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("video_pacing: joined=25/25", proc.stdout)

    def test_missing_corrupt_or_io_errors_pacing_logs_leave_verdict_unchanged(self) -> None:
        rec, disp_io = self._pacing_records(count=15, offset_ms=5, display_io_errors=2)
        _, disp_clean = self._pacing_records(count=15, offset_ms=5, display_io_errors=0)
        for label, expected_reason, setup in (
            ("missing", "pacing_logs_missing", lambda _out: None),
            ("corrupt", "pacing_log_corrupt", lambda out: (
                (out / "receiver-pacing.jsonl").write_text("not json\n{bad\n", encoding="utf-8"),
                (out / "display-pacing.jsonl").write_text("garbage\n", encoding="utf-8"),
            )),
            ("corrupt_before_footer", "pacing_log_corrupt", lambda out: (
                self._write_jsonl(out / "receiver-pacing.jsonl", rec),
                (out / "display-pacing.jsonl").write_text(
                    "{bad json\n" + "".join(json.dumps(e) + "\n" for e in disp_clean), encoding="utf-8"),
            )),
            ("io_errors", "pacing_log_io_errors", lambda out: (
                self._write_jsonl(out / "receiver-pacing.jsonl", rec),
                self._write_jsonl(out / "display-pacing.jsonl", disp_io),
            )),
        ):
            with self.subTest(label):
                with tempfile.TemporaryDirectory(prefix="drive-smoke-pacing-") as directory:
                    out = Run(duration=30).write(Path(directory))
                    setup(out)
                    result = smoke.analyze_dir(out)
                    self.assertEqual(result["verdict"], "PASS", result["criteria"])
                    vp = result["video_pacing"]
                    self.assertFalse(vp["available"], vp)
                    self.assertEqual(vp["reason"], expected_reason)
                    if label == "io_errors":
                        self.assertEqual(vp["display_io_errors"], 2)
                        self.assertFalse(vp["complete"])
                with tempfile.TemporaryDirectory(prefix="drive-smoke-pacing-fail-") as directory:
                    out = Run(duration=30).freeze(15.0, 2.0).write(Path(directory))
                    setup(out)
                    result = smoke.analyze_dir(out)
                    self.assertEqual(result["verdict"], "FAIL")
                    self.assertFalse(result["video_pacing"]["available"])

    def test_stale_pacing_log_fails_closed_without_changing_verdict(self) -> None:
        # P3: a file whose mtime predates video_pacing_not_before_ns is rejected as stale.
        rec, disp = self._pacing_records(count=15, offset_ms=5)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-stale-") as directory:
            out = Run(duration=30).write(Path(directory))
            rec_path = out / "receiver-pacing-old.jsonl"
            disp_path = out / "display-pacing-old.jsonl"
            self._write_jsonl(rec_path, rec)
            self._write_jsonl(disp_path, disp)
            run_doc = json.loads((out / "run.json").read_text())
            run_doc.update(
                video_pacing_enabled=True,
                video_pacing_logs={"receiver": rec_path.name, "display": disp_path.name},
                video_pacing_not_before_ns=max(rec_path.stat().st_mtime_ns, disp_path.stat().st_mtime_ns) + 10**10,
            )
            (out / "run.json").write_text(json.dumps(run_doc))
            result = smoke.analyze_dir(out)
            self.assertEqual(result["verdict"], "PASS")
            self.assertEqual(result["video_pacing"],
                             {"available": False, "reason": "receiver_pacing_log_stale"})

    def test_runner_opt_in_default_uninstrumented_and_reused_out_no_stale(self) -> None:
        # P1: default run sets no pacing env vars (even when set in parent env) -> disabled.
        # P3: reusing --out with --video-pacing when binaries emit no pacing logs -> pacing_logs_missing.
        rec, disp = self._pacing_records(count=10, offset_ms=5)
        with tempfile.TemporaryDirectory(prefix="drive-smoke-optin-") as directory:
            root = Path(directory)
            build_dir = root / "build"
            build_dir.mkdir()
            (build_dir / "CMakeCache.txt").write_text("CMAKE_BUILD_TYPE:STRING=Release\n")
            fake_bin = root / "bin"
            fake_bin.mkdir()
            adb_path = fake_bin / "adb"
            adb_path.write_text(FAKE_ADB)
            adb_path.chmod(0o755)
            rec_bin = build_dir / "aa-wired-receiver"
            disp_bin = build_dir / "aa-dummy-display"
            rec_bin.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, signal, sys, time\n"
                "seen = {'r': os.environ.get('AA_RECEIVER_PACING_LOG'), 'd': os.environ.get('AA_DISPLAY_PACING_LOG')}\n"
                "open(os.environ['ENV_DUMP_REC'], 'w').write(json.dumps(seen))\n"
                "if os.environ.get('EMIT_PACING') == '1' and seen['r']:\n"
                f"    open(seen['r'], 'w').write({''.join(json.dumps(e) + chr(10) for e in rec)!r})\n"
                "print(json.dumps({'event': 'ready'}), flush=True)\n"
                "print(json.dumps({'event': 'active', 'emit_ns': time.monotonic_ns()}), flush=True)\n"
                "print(json.dumps({'event': 'video_profile', 'width': 1280, 'height': 720, 'fps': 30, 'codec': 'h264'}), flush=True)\n"
                "def stop(*_): sys.exit(0)\n"
                "signal.signal(signal.SIGTERM, stop)\n"
                "time.sleep(30)\n"
            )
            disp_bin.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, signal, sys, time\n"
                "seen = {'r': os.environ.get('AA_RECEIVER_PACING_LOG'), 'd': os.environ.get('AA_DISPLAY_PACING_LOG')}\n"
                "open(os.environ['ENV_DUMP_DISP'], 'w').write(json.dumps(seen))\n"
                "if os.environ.get('EMIT_PACING') == '1' and seen['d']:\n"
                f"    open(seen['d'], 'w').write({''.join(json.dumps(e) + chr(10) for e in disp)!r})\n"
                "print(json.dumps({'event': 'ready'}), flush=True)\n"
                "def stop(*_): sys.exit(0)\n"
                "signal.signal(signal.SIGTERM, stop)\n"
                "time.sleep(30)\n"
            )
            rec_bin.chmod(0o755)
            disp_bin.chmod(0o755)
            out_dir = root / "out"
            driver = root / "driver.py"
            driver.write_text(
                "import sys\n"
                f"sys.path.insert(0, {str(SMOKE.parent)!r})\n"
                "import aa_drive_smoke\n"
                "aa_drive_smoke._comms = lambda: []\n"
                "aa_drive_smoke.FIRST_PAINT_WAIT_S = 0.2\n"
                "sys.exit(aa_drive_smoke.main(sys.argv[1:]))\n"
            )

            def run_smoke(extra_args: list[str], *, emit_pacing: bool, tag: str) -> tuple[dict, dict, dict]:
                env_r = root / f"env_r_{tag}.json"
                env_d = root / f"env_d_{tag}.json"
                env = {
                    **os.environ,
                    "PATH": f"{fake_bin}:/usr/bin:/bin",
                    "FAKE_DIR": str(root),
                    "FAKE_ADB_LOG": str(root / f"adb_{tag}.log"),
                    "ENV_DUMP_REC": str(env_r),
                    "ENV_DUMP_DISP": str(env_d),
                    "EMIT_PACING": "1" if emit_pacing else "0",
                    "AA_RECEIVER_PACING_LOG": "/tmp/ambient-leak-r",
                    "AA_DISPLAY_PACING_LOG": "/tmp/ambient-leak-d",
                }
                proc = subprocess.run(
                    [sys.executable, "-B", str(driver), "run",
                     "--serial", "FAKESERIAL", "--port", "9-9",
                     "--build-dir", str(build_dir), "--receiver", str(rec_bin), "--display", str(disp_bin),
                     "--store", str(root / "approved-phones.json"),
                     "--duration", "1", "--media-uri", "file:///sdcard/Music/test.opus",
                     "--media-component", "org.example.player/.Main",
                     "--out", str(out_dir), *extra_args],
                    env=env, capture_output=True, text=True, timeout=30, check=False,
                )
                self.assertTrue(env_r.is_file(), f"receiver did not launch: {proc.stdout}\n{proc.stderr}")
                self.assertTrue(env_d.is_file(), f"display did not launch: {proc.stdout}\n{proc.stderr}")
                return (json.loads((out_dir / "result.json").read_text()),
                        json.loads(env_r.read_text()), json.loads(env_d.read_text()))

            # 0. A named video setup reaches both programs, run.json and the record (#186).
            res_setup, _, _ = run_smoke(["--video-setup", "gpu-1080p60"], emit_pacing=False, tag="setup")
            offer = ["--video-profiles", "1920x1080@60:h264"]
            launched = json.loads((out_dir / "run.json").read_text())
            self.assertEqual(launched["video_setup"], "gpu-1080p60")
            self.assertIn(" ".join(offer), " ".join(launched["receiver_command"]))
            self.assertEqual(launched["display_command"][-3:], ["--video-path=gpu_zero_copy", *offer])
            self.assertEqual(res_setup["configuration"], smoke.setup_configuration(
                smoke.video_setup.SETUPS["gpu-1080p60"]))
            self.assertEqual((res_setup["video_profiles"], res_setup["qualified_profile"]),
                             ("1920x1080@60:h264", "1920x1080@60:h264"))
            both = subprocess.run([sys.executable, "-B", str(SMOKE), "run", "--serial", "S",
                                   "--media-uri", "m", "--media-component", "p/a", "--out", str(root / "x"),
                                   "--video-setup", "gpu-1080p60", "--video-profiles", offer[1]],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(both.returncode, 2)
            self.assertIn("not allowed with argument", both.stderr)

            # 1. Default run (no --video-pacing): strips ambient pacing env and reports disabled.
            res_default, env_r, env_d = run_smoke([], emit_pacing=True, tag="default")
            self.assertEqual(env_r, {"r": None, "d": None})
            self.assertEqual(env_d, {"r": None, "d": None})
            self.assertEqual(res_default["instrumentation"], {"video_pacing": False})
            self.assertEqual(res_default["video_pacing"], {"available": False, "reason": "disabled"})

            # 2. Opt-in run 1 (--video-pacing): emits fresh pacing files -> available=True.
            res_on, env_r1, env_d1 = run_smoke(["--video-pacing"], emit_pacing=True, tag="on1")
            self.assertIsNotNone(env_r1["r"])
            self.assertIsNone(env_r1["d"])
            self.assertIsNotNone(env_d1["d"])
            self.assertIsNone(env_d1["r"])
            self.assertEqual(res_on["instrumentation"], {"video_pacing": True})
            self.assertTrue(res_on["video_pacing"]["available"], res_on["video_pacing"])
            self.assertEqual(res_on["video_pacing"]["presented_joined"], 10)

            # 3. Opt-in run 2 reusing the SAME --out dir, binaries emit NO pacing logs -> pacing_logs_missing.
            res_on2, env_r2, env_d2 = run_smoke(["--video-pacing"], emit_pacing=False, tag="on2")
            self.assertNotEqual(env_r2["r"], env_r1["r"])
            self.assertNotEqual(env_d2["d"], env_d1["d"])
            self.assertEqual(res_on2["instrumentation"], {"video_pacing": True})
            self.assertEqual(res_on2["video_pacing"], {"available": False, "reason": "pacing_logs_missing"})

    def test_instrumented_smoke_is_rejected_for_default_soak_admission(self) -> None:
        # P2-1: instrumented PASS is rejected for default soak admission; default PASS is accepted.
        now = datetime(2026, 12, 2, 12, 0, tzinfo=timezone.utc)
        rec_sha, disp_sha = "a" * 64, "b" * 64
        base = {
            "schema": smoke.SCHEMA,
            "transport": "wired",
            "verdict": "PASS",
            "display_exit": 0,
            "binaries": {"receiver": {"sha256": rec_sha}, "display": {"sha256": disp_sha}},
            "duration_s": smoke.DEFAULT_DURATION_S,
            "finished_utc": (now - timedelta(hours=1)).isoformat(),
            "video_profiles": None,
            "phone_serial": PHONE,
            "configuration": dict(smoke.DEFAULT_CONFIGURATION),
        }
        # Default uninstrumented PASS (with or without explicit instrumentation field) is accepted.
        for default_doc in (
            dict(base),
            {**base, "instrumentation": {"video_pacing": False},
             "video_pacing": {"available": False, "reason": "disabled"}},
        ):
            reason, _ = smoke.check_record(default_doc, receiver_sha256=rec_sha,
                                           display_sha256=disp_sha, phone_serial=PHONE, now=now)
            self.assertIsNone(reason, default_doc)

        # Instrumented PASS is rejected for default admission.
        for inst_doc in (
            {**base, "instrumentation": {"video_pacing": True}},
            {**base, "instrumentation": {"video_pacing": True},
             "video_pacing": {"available": False, "reason": "pacing_logs_missing"}},
            {**base, "video_pacing": {"available": True}},
        ):
            reason, _ = smoke.check_record(inst_doc, receiver_sha256=rec_sha,
                                           display_sha256=disp_sha, phone_serial=PHONE, now=now)
            self.assertEqual(reason, "drive_smoke_instrumented", inst_doc)

        # Malformed instrumentation fails closed.
        reason, _ = smoke.check_record({**base, "instrumentation": {"video_pacing": "yes"}},
                                       receiver_sha256=rec_sha, display_sha256=disp_sha,
                                       phone_serial=PHONE, now=now)
        self.assertEqual(reason, "drive_smoke_malformed")


if __name__ == "__main__":
    unittest.main()
