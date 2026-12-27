#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live comparison with fixture logs and no hardware."""
import argparse
import contextlib
import io
import json
import signal
import sys
import tempfile
import unittest
from datetime import datetime, timezone
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(ROOT / "tools/wired-qa"))
import aa_drive_smoke as drive_smoke
import aa_live_matrix as live


class LiveMatrix(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.out = Path(folder.name)
        self.args = argparse.Namespace(out=self.out, cell=None, build_dir=self.out, phone_serial="fixture",
                                       media_uri="tone", media_component="player", media_type=None,
                                       geo_uri=None, store="store", port="port", display_env=":1")
        self.stop = live.StopFlag()
        self.cell = live.CELLS[3]  # 720p30-gpu_zero_copy
        self.terms = dict(set="live", seconds=1800, commit="test", tree_modified=False, qt="qt",
                          hardware=dict(model="test", kernel_release="tegra", power_mode="test"))

    def test_plan(self):
        self.assertEqual(len(live.CELLS), 18)
        self.assertEqual(len(live.RUNNABLE), 15)
        now = datetime(2026, 12, 27, 12, 0, tzinfo=timezone.utc)
        digest = "a" * 64
        for c in live.CELLS:
            if c.path == "gpu_blit":
                continue
            drive, soak = live.commands(self.args, c, self.out)
            self.assertNotIn("--video-pacing", drive)
            self.assertIn("--video-pacing", soak)
            self.assertIn("--comparison-only", soak)
            for command in (drive, soak):
                setup_name = command[command.index("--video-setup") + 1]
                setup = live.setups.SETUPS[setup_name]
                self.assertEqual((setup.offer, setup.video_path), (c.profile, c.path))
                self.assertNotIn("1440", setup.offer)
            # An uninstrumented drive smoke for this setup is accepted by aa_drive_smoke.check_record.
            setup_name = f"{c.row}-{c.path}"
            setup = live.setups.SETUPS[setup_name]
            record = {
                "schema": drive_smoke.SCHEMA,
                "verdict": "PASS",
                "display_exit": 0,
                "duration_s": drive_smoke.DEFAULT_DURATION_S,
                "finished_utc": now.isoformat(),
                "phone_serial": "R58W1234567",
                "video_profiles": setup.offer,
                "configuration": drive_smoke.setup_configuration(setup),
                "instrumentation": {"video_pacing": False},
                "binaries": {"receiver": {"sha256": digest}, "display": {"sha256": digest}},
                "video_setup": {"name": setup_name, "negotiated_profiles": [setup.profile],
                                "presented_paths": [setup.video_path]},
            }
            reason, detail = drive_smoke.check_record(
                record, receiver_sha256=digest, display_sha256=digest,
                phone_serial="R58W1234567", now=now, setup_name=setup_name)
            self.assertIsNone(reason, detail)
        # --list outputs every cell; --cell rejects unbuilt gpu_blit.
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(live.main(["--list"]), 0)
        self.assertEqual(stdout.getvalue().splitlines(), [c.name for c in live.CELLS])
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as exited:
                live.main(["--out", str(self.out), "--build-dir", str(self.out),
                           "--phone-serial", "fixture", "--media-uri", "tone",
                           "--media-component", "a.b/c", "--display-env", ":1",
                           "--cell", "720p30-gpu_blit"])
        self.assertEqual(exited.exception.code, 2)

    def test_window_unique_ingress_drain_and_dual_endpoints(self):
        def log(name, records):
            (self.out / name).write_text("".join(json.dumps(e) + "\n" for e in records))
        log("receiver.log", [dict(event="video_ingress", frame=i, observed_ns=i) for i in range(5)])
        paint = dict(event="video_presented", frame=1, scheduled_ns=1, drawn_ns=1000001,
                     completed_ns=2000001, video_path=self.cell.path, cpu_copies=0,
                     cpu_copied_bytes=0, gl_uploads=0)
        fence = dict(event="video_fence_seen", frame=1, fence_seen_ns=3000001)
        log("display.log", [dict(event="video_ipc_receive", frame=i) for i in (1, 2)] +
            [dict(event="video_decode_completed", frame=1, submitted_ns=1, completed_ns=1001),
             paint, paint, fence])
        m = live.frames(self.out, self.cell, 1, 4)
        self.assertEqual(m["frames"]["received"], 3)
        self.assertEqual(m["frames"]["presented"], 1)
        self.assertEqual(sum(m["frames"]["not_presented"].values()), 2)
        self.assertEqual(m["schedule_to_present_ms"]["drawn"]["p99"], 1)
        self.assertEqual(m["schedule_to_present_ms"]["frame_swapped"]["max"], 2)
        self.assertEqual(m["schedule_to_present_ms"]["fence_seen"]["max"], 3)
        self.assertEqual(m["per_frame"]["cpu_copies"]["max"], 0)
        with self.assertRaises(ValueError):
            live.frames(self.out, live.CELLS[0], 1, 4)

    def test_host_skips_idle(self):
        samples = [dict(monotonic_ns=i * live.NS, pid=1, ticks=i, threads={"1": ["GUI", i]},
                        temps_c={"zone": i}, rss_mb=10) for i in range(16)]
        m = live.host(samples, [(0, "VDD_IN 5000/"), (6 * live.NS, "VDD_IN 9200/ GR3D_FREQ 5%")],
                      5 * live.NS, 15 * live.NS)
        self.assertEqual(m["vdd_in_w"]["mean"], 9.2)
        self.assertEqual(m["peak_temp_c"][0], 14)
        self.assertIn("GUI", m["display_cpu_pct_by_thread"])
        with self.assertRaises(ValueError):
            live.host(samples, [], 0, 1800 * live.NS)
        # Changed display PID during active window is rejected.
        changed_pid = list(samples)
        changed_pid[10] = dict(changed_pid[10], pid=2)
        with self.assertRaises(ValueError):
            live.host(changed_pid, [], 5 * live.NS, 15 * live.NS)

    @patch.object(live, "power", return_value=contextlib.nullcontext([]))
    @patch.object(live, "launch")
    def test_gates_and_disturbance(self, launch, _power):
        smoke = self.out / "drive"
        smoke.mkdir()

        def measure():
            return live.measure(self.args, self.cell, self.out, self.stop)

        # Missing drive result.json -> disturbed.
        launch.return_value = 3
        missing = measure()
        self.assertFalse(missing["final"])
        self.assertIn("disturbed", missing["reasons"][0])

        # Clean drive FAIL (rc=1, verdict=FAIL) -> final FAIL, no 1800 s stage.
        (smoke / "result.json").write_text('{"verdict":"FAIL","failure":"display_exit_1"}')
        launch.return_value = 1
        drive_fail = measure()
        self.assertEqual(drive_fail["outcome"], "FAIL")
        self.assertTrue(drive_fail["final"])
        self.assertIn("display_exit_1", drive_fail["reasons"][0])
        self.assertEqual(launch.call_count, 2)

        # Drive BLOCKED (rc=3, e.g. phone rejected profile) -> BLOCKED (not final).
        (smoke / "result.json").write_text('{"verdict":"BLOCKED","blocked_on":"video_setup_profile"}')
        launch.return_value = 3
        drive_blocked = measure()
        self.assertEqual(drive_blocked["outcome"], "BLOCKED")
        self.assertFalse(drive_blocked["final"])
        self.assertIn("video_setup_profile", drive_blocked["reasons"][0])

        # Drive cleanup failure -> disturbed.
        (smoke / "result.json").write_text('{"verdict":"PASS","cleanup_failures":["media_still_playing"]}')
        launch.return_value = 0
        self.assertIn("cleanup", measure()["reasons"][0])

        # Soak interference, not-run, missing result, concurrent build, cleanup failure, FAIL, crash, short PASS.
        (smoke / "result.json").write_text('{"verdict":"PASS"}')
        soak = self.out / "soak"
        soak.mkdir()
        not_run = soak / "stage-1800s-not-run.json"
        not_run.write_text('{"reason":"host preflight apt timer"}')
        launch.side_effect = [0, 3]
        preflight_blocked = measure()
        self.assertFalse(preflight_blocked["final"])
        self.assertIn("apt timer", preflight_blocked["reasons"][0])
        not_run.unlink()

        marker = soak / "stage-1800s-interference.json"
        marker.touch()
        launch.side_effect = [0, 3]
        self.assertIn("disturbed", measure()["reasons"][0])
        marker.unlink()

        launch.side_effect = [0, 3]
        self.assertIn("without result.json", measure()["reasons"][0])

        base_result = dict(verdict="FAIL", measurement_origin="live", duration_seconds=1800, crashes=0,
                           violations=[dict(metric="audio_latency_ms", value=201)], metrics={},
                           run_status=dict(startup_wait_seconds=1),
                           video_setup=dict(name=self.cell.name, negotiated_profiles=[self.cell.profile],
                                            presented_paths=[self.cell.path]))
        (soak / "stage-1800s-capture.json").write_text('{"monotonic_origin_ns":1000}')
        path = soak / "stage-1800s-result.json"

        # Budget FAIL on full 1800 s run -> final FAIL.
        path.write_text(json.dumps(base_result))
        launch.side_effect = [0, 1]
        with patch.object(live, "frames", return_value={}), patch.object(live, "host", return_value={}):
            failed = measure()
        self.assertEqual(failed["outcome"], "FAIL")
        self.assertIn("201", failed["reasons"][0])
        self.assertTrue(failed["final"])

        # Real crash mid-soak with valid setup -> final FAIL even though duration < 1800 s.
        crashed_result = dict(base_result, duration_seconds=600, crashes=1,
                              violations=[dict(metric="crashes", value=1)])
        path.write_text(json.dumps(crashed_result))
        launch.side_effect = [0, 1]
        crashed = measure()
        self.assertEqual(crashed["outcome"], "FAIL")
        self.assertTrue(crashed["final"])

        # Short PASS -> disturbed (not final).
        short_pass = dict(base_result, verdict="PASS", duration_seconds=1799, violations=[])
        path.write_text(json.dumps(short_pass))
        launch.side_effect = [0, 0]
        self.assertFalse(measure()["final"])

        # Collector concurrent build or workload cleanup failure -> disturbed.
        dirty = dict(base_result, verdict="PASS", violations=[],
                     run_status=dict(startup_wait_seconds=1, concurrent_builds=["ninja"]))
        path.write_text(json.dumps(dirty))
        launch.side_effect = [0, 0]
        self.assertIn("disturbed", measure()["reasons"][0])

        dirty_cleanup = dict(base_result, verdict="PASS", violations=[],
                             workload=dict(cleanup_failures=["usb_restore_failed"]))
        path.write_text(json.dumps(dirty_cleanup))
        launch.side_effect = [0, 0]
        self.assertIn("cleanup", measure()["reasons"][0])

        # PASS with missing comparison logs -> not final, disturbed.
        clean_pass = dict(base_result, verdict="PASS", violations=[])
        path.write_text(json.dumps(clean_pass))
        launch.side_effect = [0, 0]
        incomplete = measure()
        self.assertFalse(incomplete["final"])
        self.assertIn("incomplete comparison evidence", incomplete["reasons"][-1])

    @patch.object(live, "idle", return_value=dict(mean=4.5))
    @patch.object(live, "measure")
    def test_resume(self, measure, _idle):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)
        measure.return_value = live.matrix.outcome("PASS", [])
        measure.side_effect = lambda _, c, *rest: (live.disturbed("build") if c == self.cell
                                                   else measure.return_value)
        self.assertEqual(run(), 3)
        self.assertEqual(measure.call_count, 15)
        table = (self.out / "table.md").read_text()
        self.assertIn("disturbed", table)
        self.assertIn("gpu_blit is not built", table)
        self.assertIn("4.50 / 4.50", table)
        self.args.cell = self.cell.name
        measure.side_effect = None
        self.assertEqual(run(), 3)  # closing software is out of order
        self.assertEqual(measure.call_count, 16)
        self.args.cell = None
        self.assertEqual(run(), 0)
        self.assertEqual(measure.call_count, 17)
        self.assertTrue(measure.call_args.args[1].name.endswith("-again"))
        self.terms["commit"] = "changed"
        with self.assertRaises(ValueError):
            run()

    @patch.object(live, "idle", return_value=dict(mean=4.2))
    @patch.object(live, "measure")
    def test_opening_drive_fail_does_not_skip_row_and_cleanup_stops_run(self, measure, _idle):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)

        # Opening 1080p60-software cleanly fails drive (final=True); rest of 1080p60 still runs.
        def outcome_for(_, cell, *rest):
            if cell.name == "1080p60-software":
                return live.matrix.outcome("FAIL", ["drive FAIL: av_p99. No 1800 s stage"], True)
            return live.matrix.outcome("PASS", [])

        measure.side_effect = outcome_for
        self.assertEqual(run(), 1)
        self.assertEqual(measure.call_count, 15)
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertTrue(summary["complete"])
        self.assertEqual(summary["outcomes"]["1080p60-software"], "FAIL")
        self.assertEqual(summary["outcomes"]["1080p60-gpu_zero_copy"], "PASS")

        # Cleanup failure stops remaining cells immediately.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            measure.reset_mock()
            measure.side_effect = lambda _, c, *rest: live.disturbed("phone cleanup failed")
            self.assertEqual(run(), 3)
            self.assertEqual(measure.call_count, 1)

        # Signal interruption returns 128 + signum and leaves cell disturbed.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            measure.reset_mock()

            def interrupt(*_rest):
                self.stop(signal.SIGTERM, None)
                return live.matrix.outcome("PASS", [])

            measure.side_effect = interrupt
            self.assertEqual(run(), 128 + signal.SIGTERM)
            saved = json.loads((Path(other) / "cells/720p30-software.json").read_text())
            self.assertFalse(saved["final"])
            self.assertIn("interrupted", saved["reasons"][0])


if __name__ == "__main__":
    unittest.main()
