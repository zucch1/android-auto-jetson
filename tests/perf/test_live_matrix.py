#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Live comparison with fixture logs and no hardware."""
import argparse
import contextlib
import io
import json
import signal
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime, timezone
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(ROOT / "tools/wired-qa"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import aa_drive_smoke as drive_smoke
import aa_live_matrix as live
import aa_perf_report as reporter
import aa_perf_schema as schema
import test_build_guard as launcher_fixture
import test_v3_av_contract as v3_fixture


class LiveMatrix(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.out = Path(folder.name)
        self.args = argparse.Namespace(out=self.out, cell=None, row=None, build_dir=self.out,
                                       phone_serial="fixture", host="jetson.local",
                                       media_uri="tone", media_component="org.example.player/.Play",
                                       media_type=None, geo_uri=None, store="store", port="port",
                                       display_env=":0", quiet_seconds=30.0,
                                       time_limit_minutes=None)
        self.stop = live.StopFlag()
        self.cell = live.CELLS[3]  # 720p30-gpu_zero_copy
        self.terms = dict(set="live", seconds=1800, commit="a" * 40, tree_modified=False,
                          build_type="Release", binaries={"aa-dummy-display": "b" * 64,
                                                          "aa-wired-receiver": "c" * 64},
                          qt="libQt6Core.so.6", dpms="DPMS is Disabled", screen_blanking=False,
                          graphics_env={"__GL_YIELD": "USLEEP"}, workload="d" * 64,
                          hardware=dict(model="test", kernel_release="6.8.12-tegra",
                                        power_mode="MAXN_SUPER"))

    def test_plan_and_exact_profiles(self):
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
            self.assertEqual(soak[soak.index("--host") + 1], "jetson.local")
            self.assertEqual(soak[soak.index("--quiet-seconds") + 1], "30.0")
            self.assertIn("--provenance", soak)
            for command in (drive, soak):
                setup_name = command[command.index("--video-setup") + 1]
                setup = live.setups.SETUPS[setup_name]
                self.assertEqual((setup.offer, setup.video_path), (c.profile, c.path))
                self.assertIn("--exact-video-profiles", setup.receiver_flags)
                self.assertNotIn("--exact-video-profiles", setup.display_flags)
                self.assertNotIn("1440", setup.offer)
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

    def test_live_provenance_passes_real_reporter_and_measure(self):
        # Run a clean v3 live capture through the real aa_perf_report.build_result()
        # with live.provenance(), then feed the real reporter output into live.measure().
        prov = live.provenance(self.terms, self.cell)
        setup_name = f"{self.cell.row}-{self.cell.path}"
        raw = v3_fixture.v3(1800)
        raw["measurement_origin"] = "live"
        raw["provenance"] = {}
        raw["video_setup"] = {"name": setup_name, "negotiated_profiles": [self.cell.profile],
                              "presented_paths": [self.cell.path]}
        raw["monotonic_origin_ns"] = 1000
        # Without provenance, a live capture is BLOCKED by the real reporter.
        blocked_doc = reporter.build_result(
            raw, duration_requested=None, now="2026-12-27T00:00:00Z",
            capture_path=None, capture_sha256=None, requested_setup=setup_name)
        self.assertEqual(blocked_doc["verdict"], "BLOCKED")
        self.assertTrue(blocked_doc["provenance_gaps"])
        # With live.provenance(), the real reporter produces PASS and COMPLETE_LIVE.
        doc = reporter.build_result(
            raw, duration_requested=None, now="2026-12-27T00:00:00Z",
            capture_path=None, capture_sha256=None, provenance_override=prov,
            requested_setup=setup_name)
        self.assertEqual(doc["verdict"], "PASS", (doc["violations"], doc["blocked_on"]))
        self.assertEqual(doc["provenance_gaps"], [])
        self.assertEqual(doc["qualification_status"], "COMPLETE_LIVE")
        self.assertEqual(schema.validate(doc, schema.load_schema(schema.SCHEMA_V3)), [])

        smoke = self.out / "drive"
        smoke.mkdir()
        (smoke / "result.json").write_text('{"verdict":"PASS"}')
        soak = self.out / "soak"
        soak.mkdir()
        (soak / "stage-1800s-capture.json").write_text(json.dumps({"monotonic_origin_ns": 1000}))
        (soak / "stage-1800s-result.json").write_text(json.dumps(doc))
        with (patch.object(live, "power", return_value=contextlib.nullcontext([])),
              patch.object(live, "launch", side_effect=[(0, False), (0, False)]),
              patch.object(live, "frames", return_value={"flags": []}),
              patch.object(live, "host", return_value={})):
            measured = live.measure(self.args, self.cell, self.out, self.stop, self.terms)
        self.assertEqual(measured["outcome"], "PASS")
        self.assertTrue(measured["final"])
        self.assertTrue((self.out / "provenance.json").exists())

    def test_window_unique_ingress_drain_dual_endpoints_and_flags(self):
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
        self.assertEqual(m["fence_unseen"], 0)
        # 2 of 3 frames not presented -> flagged.
        self.assertTrue(any("not_presented=" in f for f in m["flags"]), m["flags"])
        # Non-zero copy and missing fence on zero-copy path -> flagged.
        bad_paint = dict(paint, cpu_copies=1, cpu_copied_bytes=4096)
        log("display.log", [dict(event="video_ipc_receive", frame=1),
                            dict(event="video_decode_completed", frame=1, submitted_ns=1, completed_ns=1001),
                            bad_paint])
        bad = live.frames(self.out, self.cell, 1, 2)
        self.assertTrue(any("zero_copy_violation" in f for f in bad["flags"]), bad["flags"])
        self.assertTrue(any("fences_missing=1/1" in f for f in bad["flags"]), bad["flags"])
        with self.assertRaises(ValueError):
            live.frames(self.out, live.CELLS[0], 1, 4)

    def test_host_skips_idle(self):
        samples = [dict(monotonic_ns=i * live.NS, pid=1, ticks=i, threads={"1": ["GUI", i]},
                        temps_c={"zone": i}, rss_mb=10) for i in range(16)]
        m = live.host(samples, [(0, "VDD_IN 5000/"), (6 * live.NS, "VDD_IN 9200/ GR3D_FREQ 5%")],
                      5 * live.NS, 15 * live.NS)
        self.assertEqual(m["vdd_in_w"]["mean"], 9.2)
        self.assertEqual(m["peak_temp_c"][0], 14)
        self.assertEqual(m["display_rss_mb"]["growth_pct"], 0.0)
        self.assertIn("GUI", m["display_cpu_pct_by_thread"])
        with self.assertRaises(ValueError):
            live.host(samples, [], 0, 1800 * live.NS)
        changed_pid = list(samples)
        changed_pid[10] = dict(changed_pid[10], pid=2)
        with self.assertRaises(ValueError):
            live.host(changed_pid, [], 5 * live.NS, 15 * live.NS)

    def test_display_env_dpms_blanking_and_graphics_env_forwarding(self):
        self.assertEqual(live._display_env_vars(":0,/run/user/1000/xauth"),
                         {"DISPLAY": ":0", "XAUTHORITY": "/run/user/1000/xauth"})
        self.assertTrue(live._screen_blanking_enabled("Screen Saver:\n  prefer blanking:  yes\n  timeout:  600  cycle:  600"))
        self.assertFalse(live._screen_blanking_enabled("Screen Saver:\n  prefer blanking:  yes\n  timeout:  0  cycle:  0"))
        # DPMS enabled or screen blanking on refuses to start.
        for bad_terms in (dict(self.terms, dpms="DPMS is Enabled"),
                          dict(self.terms, screen_blanking=True)):
            with patch.object(live, "conditions", return_value=bad_terms):
                with self.assertRaises(ValueError):
                    live.run(self.args, self.stop)
        # Launcher forwards __GL_YIELD / QT_* into REMOTE_ENV.
        stub_dir, log = launcher_fixture.stub_ssh(self.out)
        env = {"PATH": f"{stub_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local",
               "AA_DISPLAY": ":0", "__GL_YIELD": "USLEEP", "QT_QPA_UPDATE_IDLE_TIME": "0"}
        subprocess.run(["bash", str(launcher_fixture.SHELL), "--readiness-only",
                        "--out", str(self.out / "readiness.json")],
                       capture_output=True, text=True, timeout=30, env=env, check=False)
        ssh_text = log.read_text()
        self.assertIn("export __GL_YIELD=USLEEP;", ssh_text)
        self.assertIn("export QT_QPA_UPDATE_IDLE_TIME=0;", ssh_text)

    @patch.object(live, "power", return_value=contextlib.nullcontext([]))
    @patch.object(live, "launch")
    def test_gates_and_disturbance(self, launch, _power):
        smoke = self.out / "drive"
        smoke.mkdir()
        proven_setup = dict(name=self.cell.name, negotiated_profiles=[self.cell.profile],
                            presented_paths=[self.cell.path])

        def measure():
            return live.measure(self.args, self.cell, self.out, self.stop, self.terms)

        # Missing drive result.json -> disturbed.
        launch.return_value = (3, False)
        missing = measure()
        self.assertFalse(missing["final"])
        self.assertIn("disturbed", missing["reasons"][0])

        # Drive FAIL with unproven setup -> BLOCKED (not final), rerunnable.
        (smoke / "result.json").write_text('{"verdict":"FAIL","failure":"no_session"}')
        launch.return_value = (1, False)
        unproven_fail = measure()
        self.assertEqual(unproven_fail["outcome"], "BLOCKED")
        self.assertFalse(unproven_fail["final"])
        self.assertIn("unproven setup", unproven_fail["reasons"][0])

        # Drive FAIL with proven setup -> final FAIL, no 1800 s stage.
        (smoke / "result.json").write_text(json.dumps(
            dict(verdict="FAIL", failure="display_exit_1", video_setup=proven_setup)))
        launch.return_value = (1, False)
        drive_fail = measure()
        self.assertEqual(drive_fail["outcome"], "FAIL")
        self.assertTrue(drive_fail["final"])
        self.assertIn("display_exit_1", drive_fail["reasons"][0])

        # Drive BLOCKED (rc=3, e.g. phone rejected profile) -> BLOCKED (not final).
        (smoke / "result.json").write_text('{"verdict":"BLOCKED","blocked_on":"video_setup_profile"}')
        launch.return_value = (3, False)
        drive_blocked = measure()
        self.assertEqual(drive_blocked["outcome"], "BLOCKED")
        self.assertFalse(drive_blocked["final"])

        # Drive killed after cleanup timeout -> disturbed with "killed".
        launch.return_value = (-9, True)
        killed_drive = measure()
        self.assertFalse(killed_drive["final"])
        self.assertIn("killed", killed_drive["reasons"][0])

        # Drive cleanup failure -> disturbed.
        (smoke / "result.json").write_text('{"verdict":"PASS","cleanup_failures":["media_still_playing"]}')
        launch.return_value = (0, False)
        self.assertIn("cleanup", measure()["reasons"][0])

        # Soak cases.
        (smoke / "result.json").write_text('{"verdict":"PASS"}')
        soak = self.out / "soak"
        soak.mkdir()
        not_run = soak / "stage-1800s-not-run.json"
        not_run.write_text('{"reason":"host preflight apt timer"}')
        launch.side_effect = [(0, False), (3, False)]
        preflight_blocked = measure()
        self.assertFalse(preflight_blocked["final"])
        self.assertIn("apt timer", preflight_blocked["reasons"][0])
        not_run.unlink()

        marker = soak / "stage-1800s-interference.json"
        marker.touch()
        launch.side_effect = [(0, False), (3, False)]
        self.assertIn("disturbed", measure()["reasons"][0])
        marker.unlink()

        launch.side_effect = [(0, False), (3, False)]
        self.assertIn("without result.json", measure()["reasons"][0])

        base_result = dict(verdict="FAIL", measurement_origin="live", duration_seconds=1800, crashes=0,
                           violations=[dict(metric="audio_latency_ms", value=201)], metrics={},
                           run_status=dict(startup_wait_seconds=1, display_survived=True, display_exit_code=0),
                           video_setup=proven_setup)
        (soak / "stage-1800s-capture.json").write_text('{"monotonic_origin_ns":1000}')
        path = soak / "stage-1800s-result.json"

        # Budget FAIL on full 1800 s run -> final FAIL.
        path.write_text(json.dumps(base_result))
        launch.side_effect = [(0, False), (1, False)]
        with patch.object(live, "frames", return_value={"flags": []}), patch.object(live, "host", return_value={}):
            failed = measure()
        self.assertEqual(failed["outcome"], "FAIL")
        self.assertIn("201", failed["reasons"][0])
        self.assertTrue(failed["final"])

        # Receiver crash mid-soak with proven setup -> final FAIL.
        crashed_result = dict(base_result, duration_seconds=600, crashes=1,
                              violations=[dict(metric="crashes", value=1)])
        path.write_text(json.dumps(crashed_result))
        launch.side_effect = [(0, False), (1, False)]
        self.assertTrue(measure()["final"])

        # Display dies mid-soak (crashes == 0, display_survived == False) with proven setup -> final FAIL.
        display_dead = dict(base_result, duration_seconds=600, crashes=0,
                            run_status=dict(startup_wait_seconds=1, display_survived=False, display_exit_code=1),
                            violations=[dict(metric="display_survived", value=False)])
        path.write_text(json.dumps(display_dead))
        launch.side_effect = [(0, False), (1, False)]
        dead_out = measure()
        self.assertEqual(dead_out["outcome"], "FAIL")
        self.assertTrue(dead_out["final"])

        # Short PASS -> disturbed (not final).
        short_pass = dict(base_result, verdict="PASS", duration_seconds=1799, violations=[])
        path.write_text(json.dumps(short_pass))
        launch.side_effect = [(0, False), (0, False)]
        self.assertFalse(measure()["final"])

        # Collector concurrent build or workload cleanup failure -> disturbed.
        dirty = dict(base_result, verdict="PASS", violations=[],
                     run_status=dict(startup_wait_seconds=1, concurrent_builds=["ninja"]))
        path.write_text(json.dumps(dirty))
        launch.side_effect = [(0, False), (0, False)]
        self.assertIn("disturbed", measure()["reasons"][0])

        dirty_cleanup = dict(base_result, verdict="PASS", violations=[],
                             workload=dict(cleanup_failures=["usb_restore_failed"]))
        path.write_text(json.dumps(dirty_cleanup))
        launch.side_effect = [(0, False), (0, False)]
        self.assertIn("cleanup", measure()["reasons"][0])

        # PASS with missing comparison logs -> not final, disturbed.
        clean_pass = dict(base_result, verdict="PASS", violations=[])
        path.write_text(json.dumps(clean_pass))
        launch.side_effect = [(0, False), (0, False)]
        incomplete = measure()
        self.assertFalse(incomplete["final"])
        self.assertIn("incomplete comparison evidence", incomplete["reasons"][-1])

    @patch.object(live, "check_ssh")
    @patch.object(live.matrix, "wait_ready", return_value=[])
    @patch.object(live, "idle", return_value=dict(mean=4.5))
    @patch.object(live, "measure")
    def test_resume_holds_closing_software_and_reports_display_rss_growth(self, measure, _idle, _ready, check_ssh):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)
        good_metrics = {
            "frames": {"received": 100, "presented": 100, "not_presented": {"before_display": 0}},
            "presented_fps_60s_min": 30.0,
            "decode_ms": {"p50": 5.0, "p95": 8.0, "max": 12.0},
            "schedule_to_present_ms": {"paint_end": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                       "frame_swapped": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                       "drawn": {"p50": 8.0, "p99": 12.0, "max": 16.0}},
            "display_cpu_pct_one_core": 12.0,
            "display_rss_mb": {"max": 120.0, "growth_pct": 1.2},
            "display_cpu_pct_by_thread": {"GUI (1)": 10.0},
            "vdd_in_w": {"mean": 6.5},
            "peak_temp_c": [52.0, "CPU"],
            "source_fps": 30.0, "longest_gap_ms": 33.3,
        }
        pass_result = live.matrix.outcome("PASS", [], metrics=good_metrics, gates={})
        measure.side_effect = lambda _, c, *rest: (live.disturbed("build") if c == self.cell else pass_result)
        # 720p30-gpu_zero_copy is disturbed -> 720p30-software-again is HELD (not wasted!), so 14 calls not 15.
        self.assertEqual(run(), 3)
        self.assertEqual(measure.call_count, 14)
        self.assertEqual(check_ssh.call_count, 1)
        table = (self.out / "table.md").read_text()
        self.assertIn("disturbed", table)
        self.assertIn("gpu_blit is not built", table)
        self.assertIn("4.50 / 4.50", table)
        self.assertIn("Display RSS growth %", table)
        self.assertIn("| 1.2 |", table)
        # Rerun the disturbed cell alone -> still incomplete because 720p30-software-again hasn't run yet.
        self.args.cell = self.cell.name
        measure.side_effect = None
        measure.return_value = pass_result
        self.assertEqual(run(), 3)
        self.assertEqual(measure.call_count, 15)
        # Full resume now runs ONLY 720p30-software-again -> complete (0).
        self.args.cell = None
        self.assertEqual(run(), 0)
        self.assertEqual(measure.call_count, 16)
        self.assertEqual(measure.call_args.args[1].name, "720p30-software-again")
        self.terms["commit"] = "changed"
        with self.assertRaises(ValueError):
            run()

    @patch.object(live, "check_ssh")
    @patch.object(live.matrix, "wait_ready", return_value=[])
    @patch.object(live, "idle", return_value=dict(mean=4.2))
    @patch.object(live, "measure")
    def test_row_filter_time_limit_comparability_and_720p30_gate(self, measure, _idle, _ready, _ssh):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)

        good_metrics = {
            "frames": {"received": 100, "presented": 100, "not_presented": {"before_display": 0}},
            "presented_fps_60s_min": 30.0,
            "decode_ms": {"p50": 5.0, "p95": 8.0, "max": 12.0},
            "schedule_to_present_ms": {"paint_end": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                       "frame_swapped": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                       "drawn": {"p50": 8.0, "p99": 12.0, "max": 16.0}},
            "display_cpu_pct_one_core": 12.0,
            "display_rss_mb": {"max": 100.0, "growth_pct": 0.5},
            "display_cpu_pct_by_thread": {"GUI (1)": 10.0},
            "vdd_in_w": {"mean": 6.5},
            "peak_temp_c": [52.0, "CPU"],
            "source_fps": 30.0, "longest_gap_ms": 33.3,
        }
        # --row 1080p60 runs only the 5 runnable cells of 1080p60.
        # Opening 1080p60-software fails drive (no 1800 s metrics) -> row runs, marked not comparable.
        def outcome_for(_, cell, *rest):
            if cell.name == "1080p60-software":
                return live.matrix.outcome("FAIL", ["drive FAIL: av_p99. No 1800 s stage"], True)
            return live.matrix.outcome("PASS", [], metrics=good_metrics, gates={})

        self.args.row = "1080p60"
        measure.side_effect = outcome_for
        self.assertEqual(run(), 1)
        self.assertEqual(measure.call_count, 5)
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertIn("1080p60", summary.get("not_comparable_rows", []))
        self.assertIn("1080p60: not comparable", (self.out / "table.md").read_text())

        # 720p30 without an 1800 s stage is never complete.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            self.args.row = None
            measure.reset_mock()
            measure.side_effect = lambda _, c, *rest: (
                live.matrix.outcome("FAIL", ["drive FAIL: av_p99. No 1800 s stage"], True)
                if c.name == "720p30-software"
                else live.matrix.outcome("PASS", [], metrics=good_metrics, gates={}))
            self.assertEqual(run(), 1)
            s = json.loads((Path(other) / "summary.json").read_text())
            self.assertFalse(s["complete"])
            self.assertIn("720p30-software: no 1800 s stage", s["gaps"])

        # --time-limit-minutes smaller than one cell budget defers before starting any cell.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            self.args.row = "720p30"
            self.args.time_limit_minutes = 30.0
            measure.reset_mock()
            self.assertEqual(run(), 3)
            self.assertEqual(measure.call_count, 0)

    @patch.object(live, "check_ssh")
    @patch.object(live, "idle", return_value=dict(mean=4.2))
    @patch.object(live, "measure")
    def test_preflight_kill_cleanup_and_signal_stop(self, measure, _idle, check_ssh):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)

        # Failed SSH check refuses before running any cell.
        check_ssh.side_effect = ValueError("ssh to jetson.local failed")
        with self.assertRaises(ValueError):
            run()
        self.assertEqual(measure.call_count, 0)
        check_ssh.side_effect = None

        # Apt timer / wait_ready refusal skips drive and marks cell disturbed.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            self.args.row = "720p30"
            with patch.object(live.matrix, "wait_ready", return_value=["apt_timer:due"]):
                self.assertEqual(run(), 3)
            self.assertEqual(measure.call_count, 0)
            saved = json.loads((Path(other) / "cells/720p30-software.json").read_text())
            self.assertIn("apt_timer:due", saved["reasons"][0])

        # Forced kill or cleanup failure stops remaining cells immediately.
        for reason in ("phone cleanup failed", "stage killed after cleanup timeout"):
            with tempfile.TemporaryDirectory() as other:
                self.args.out = Path(other)
                self.args.row = None
                measure.reset_mock()
                measure.side_effect = lambda _, c, *rest, r=reason: live.disturbed(r)
                with patch.object(live.matrix, "wait_ready", return_value=[]):
                    self.assertEqual(run(), 3)
                self.assertEqual(measure.call_count, 1)

        # Cleanup timeout covers aa_soak_chain.STOP_GRACE_S (480 s).
        self.assertGreaterEqual(live.CLEANUP_TIMEOUT_S, live.STOP_GRACE_S)

        # Signal interruption returns 128 + signum and leaves cell disturbed.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            measure.reset_mock()

            def interrupt(*_rest):
                self.stop(signal.SIGTERM, None)
                return live.matrix.outcome("PASS", [])

            measure.side_effect = interrupt
            with patch.object(live.matrix, "wait_ready", return_value=[]):
                self.assertEqual(run(), 128 + signal.SIGTERM)
            saved = json.loads((Path(other) / "cells/720p30-software.json").read_text())
            self.assertFalse(saved["final"])
            self.assertIn("interrupted", saved["reasons"][0])


if __name__ == "__main__":
    unittest.main()
