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
import aa_video_pacing as video_pacing
import test_build_guard as launcher_fixture
import test_v3_av_contract as v3_fixture


def _good_metrics(fps: float = 30.0) -> dict:
    return {
        "frames": {"received": 100, "presented": 100, "not_presented": {"before_display": 0}},
        "presented_fps_60s_min": fps,
        "decode_ms": {"p50": 5.0, "p95": 8.0, "max": 12.0},
        "schedule_to_present_ms": {"paint_end": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                   "frame_swapped": {"p50": 10.0, "p99": 15.0, "max": 20.0},
                                   "drawn": {"p50": 8.0, "p99": 12.0, "max": 16.0}},
        "display_cpu_pct_one_core": 12.0,
        "display_rss_mb": {"max": 120.0, "growth_pct": 1.2},
        "display_cpu_pct_by_thread": {"GUI (1)": 10.0},
        "vdd_in_w": {"mean": 6.5},
        "peak_temp_c": [52.0, "CPU"],
        "source_fps": fps, "longest_gap_ms": 33.3,
    }


def _real_pacing_summary(root: Path, total: int, late_count: int, *, complete: bool = True) -> dict:
    """Produce a real aa_video_pacing.summarize_files() dict from JSONL logs."""
    rec_path = root / "receiver-pacing.jsonl"
    disp_path = root / "display-pacing.jsonl"
    refresh_ns = 16_666_667  # 60 Hz
    with rec_path.open("w") as rec, disp_path.open("w") as disp:
        for i in range(1, total + 1):
            slot = i * 33_333_333
            rec.write(json.dumps({"event": "video_release", "frame": i, "timestamp_ns": slot,
                                  "slot_ns": slot, "stream_epoch": 1}) + "\n")
            delay = (3 * refresh_ns) if i <= late_count else (refresh_ns // 2)
            disp.write(json.dumps({"event": "video_outcome", "kind": "presented", "frame": i,
                                   "timestamp_ns": slot, "at_ns": slot + delay,
                                   "offered_ns": slot, "owed_since_ns": slot,
                                   "last_pass_ns": slot - refresh_ns,
                                   "refresh_ns": refresh_ns}) + "\n")
        rec.write(json.dumps({"event": "pacing_log_end", "dropped": 0, "io_errors": 0}) + "\n")
        if complete:
            disp.write(json.dumps({"event": "pacing_log_end", "dropped": 0, "io_errors": 0}) + "\n")
    return video_pacing.summarize_files(rec_path, disp_path)


class LiveMatrix(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.out = Path(folder.name)
        self.args = argparse.Namespace(out=self.out, cell=None, row=None, build_dir=self.out,
                                       phone_serial="fixture", host="jetson.local",
                                       media_uri="tone", media_component="org.example.player/.Play",
                                       media_type=None, geo_uri=None, store="store", port="1-2.3",
                                       display_env=":0", quiet_seconds=30.0,
                                       max_wait=7200.0, time_limit_minutes=None)
        self.stop = live.StopFlag()
        self.cell = live.CELLS[3]  # 720p30-gpu_zero_copy
        self.terms = dict(set="live", seconds=1800, commit="a" * 40, tree_modified=False,
                          build_type="Release", binaries={"aa-dummy-display": "b" * 64,
                                                          "aa-wired-receiver": "c" * 64},
                          qt="libQt6Core.so.6", gstreamer="1.24.2-1ubuntu0.3",
                          pipewire="1.0.5-1ubuntu3.3", dpms="DPMS is Disabled",
                          screen_blanking=False, graphics_env={"__GL_YIELD": "USLEEP"},
                          workload="d" * 64,
                          hardware=dict(model="test", kernel_release="6.8.12-tegra",
                                        power_mode="MAXN_SUPER"))

    def test_plan_and_exact_profiles(self):
        self.assertEqual(len(live.CELLS), 18)
        self.assertEqual(len(live.RUNNABLE), 15)
        self.assertEqual(live.WAIT_READY_LIMIT_S, 7200.0)
        now = datetime(2026, 12, 27, 12, 0, tzinfo=timezone.utc)
        digest = "a" * 64
        for c in live.CELLS:
            if c.path == "gpu_blit":
                continue
            drive, soak = live.commands(self.args, c, self.out)
            self.assertNotIn("--video-pacing", drive)
            self.assertIn("--video-pacing", soak)
            self.assertIn("--comparison-only", soak)
            self.assertIn("--forward-graphics-env", soak)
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

    def test_provenance_records_launched_binaries_deps_and_passes_real_reporter(self):
        # Item 8: provenance records the launched binaries (not systemd units), GStreamer/PipeWire,
        # and passes real aa_perf_report.build_result().
        prov = live.provenance(self.terms, self.cell)
        service_names = [s["name"] for s in prov["service_definitions"]]
        self.assertEqual(service_names, ["aa-dummy-display", "aa-wired-receiver"])
        self.assertNotIn("aa-receiver.service", service_names)
        self.assertEqual(prov["dependency_versions"]["gstreamer"], "1.24.2-1ubuntu0.3")
        self.assertEqual(prov["dependency_versions"]["pipewire"], "1.0.5-1ubuntu3.3")

        setup_name = f"{self.cell.row}-{self.cell.path}"
        raw = v3_fixture.v3(1800)
        raw["measurement_origin"] = "live"
        raw["provenance"] = {}
        raw["video_setup"] = {"name": setup_name, "negotiated_profiles": [self.cell.profile],
                              "presented_paths": [self.cell.path]}
        raw["monotonic_origin_ns"] = 1000
        blocked_doc = reporter.build_result(
            raw, duration_requested=None, now="2026-12-27T00:00:00Z",
            capture_path=None, capture_sha256=None, requested_setup=setup_name)
        self.assertEqual(blocked_doc["verdict"], "BLOCKED")
        self.assertTrue(blocked_doc["provenance_gaps"])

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
        self.assertEqual(measured["graphics_env"], {"__GL_YIELD": "USLEEP"})
        self.assertTrue((self.out / "provenance.json").exists())

    def test_real_pacing_flags_late_and_incomplete(self):
        # Item 4: use REAL aa_video_pacing.summarize_files() output (keys: available, complete, late, presented).
        healthy = _real_pacing_summary(self.out, 100, 0, complete=True)
        self.assertEqual(live._pacing_flags(healthy), [])

        late_400 = _real_pacing_summary(self.out, 1000, 400, complete=True)
        flags = live._pacing_flags(late_400)
        self.assertTrue(any("late_frames=40.00%" in f for f in flags), flags)

        partial = _real_pacing_summary(self.out, 100, 50, complete=False)
        pflags = live._pacing_flags(partial)
        self.assertTrue(any("pacing_incomplete" in f for f in pflags), pflags)
        self.assertTrue(any("late_frames=50.00%" in f for f in pflags), pflags)

        missing = video_pacing.summarize_files(self.out / "no-rec.jsonl", self.out / "no-disp.jsonl")
        self.assertTrue(any("pacing_incomplete:pacing_logs_missing" in f for f in live._pacing_flags(missing)))
        self.assertEqual(live._pacing_flags(None), ["pacing_missing"])

    def test_arrived_rate_95pct_and_zero_copy_violation_is_fail(self):
        # Item 6: A26 sending ~52 fps at 1080p60 with >=95% presented per window is NOT flagged.
        cell_60 = live.CELLS[15]  # 1080p60-gpu_zero_copy
        self.assertEqual(cell_60.name, "1080p60-gpu_zero_copy")
        def log(name, records):
            (self.out / name).write_text("".join(json.dumps(e) + "\n" for e in records))

        # 52 frames in minute 0 (representing a 52 fps stream in that window), all 52 presented with fences.
        begin = 10 * live.NS
        end = begin + live.SECONDS * live.NS
        step = live.NS // 52
        rec_events, disp_events = [], []
        for i in range(52):
            t = begin + i * step
            rec_events.append(dict(event="video_ingress", frame=i + 1, observed_ns=t))
            disp_events.append(dict(event="video_ipc_receive", frame=i + 1))
            disp_events.append(dict(event="video_decode_completed", frame=i + 1,
                                    submitted_ns=t, completed_ns=t + 1_000_000))
            disp_events.append(dict(event="video_presented", frame=i + 1, scheduled_ns=t,
                                    drawn_ns=t + 2_000_000, completed_ns=t + 3_000_000,
                                    video_path="gpu_zero_copy", cpu_copies=0,
                                    cpu_copied_bytes=0, gl_uploads=0))
            disp_events.append(dict(event="video_fence_seen", frame=i + 1, fence_seen_ns=t + 4_000_000))
        log("receiver.log", rec_events)
        log("display.log", disp_events)
        m = live.frames(self.out, cell_60, begin, end)
        self.assertEqual(m["presented_share_60s_min"], 1.0)
        self.assertEqual(m["flags"], [])

        # Item 9: zero-copy cell with non-zero cpu_copies turns PASS into FAIL.
        disp_events[-2]["cpu_copies"] = 1
        disp_events[-2]["cpu_copied_bytes"] = 4096
        log("display.log", disp_events)
        bad = live.frames(self.out, cell_60, begin, end)
        self.assertTrue(any("zero_copy_violation" in f for f in bad["flags"]), bad["flags"])

        smoke = self.out / "drive"
        smoke.mkdir()
        (smoke / "result.json").write_text('{"verdict":"PASS"}')
        soak = self.out / "soak"
        soak.mkdir()
        (soak / "stage-1800s-capture.json").write_text(json.dumps({"monotonic_origin_ns": 0}))
        (soak / "stage-1800s-result.json").write_text(json.dumps(dict(
            verdict="PASS", measurement_origin="live", duration_seconds=1800, crashes=0,
            violations=[], metrics={}, video_pacing=_real_pacing_summary(self.out, 10, 0),
            run_status=dict(startup_wait_seconds=10, display_survived=True, display_exit_code=0),
            video_setup=dict(name="1080p60-gpu_zero_copy", negotiated_profiles=["1920x1080@60:h264"],
                             presented_paths=["gpu_zero_copy"]))))
        with (patch.object(live, "power", return_value=contextlib.nullcontext([])),
              patch.object(live, "launch", side_effect=[(0, False), (0, False)]),
              patch.object(live, "frames", return_value=bad),
              patch.object(live, "host", return_value={})):
            res = live.measure(self.args, cell_60, self.out, self.stop, self.terms)
        self.assertEqual(res["outcome"], "FAIL")
        self.assertTrue(res["final"])

    def test_graphics_env_forwarded_only_with_flag_and_ssh_usb_preflight(self):
        # Item 7: ordinary soak does NOT forward QT_*/__GL*; --forward-graphics-env DOES.
        stub_dir, log = launcher_fixture.stub_ssh(self.out)
        env = {"PATH": f"{stub_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local",
               "AA_DISPLAY": ":0", "__GL_YIELD": "USLEEP", "QT_QPA_UPDATE_IDLE_TIME": "0"}
        subprocess.run(["bash", str(launcher_fixture.SHELL), "--readiness-only",
                        "--out", str(self.out / "r1.json")],
                       capture_output=True, text=True, timeout=30, env=env, check=False)
        plain_ssh = log.read_text()
        self.assertNotIn("__GL_YIELD", plain_ssh)
        self.assertNotIn("QT_QPA_UPDATE_IDLE_TIME", plain_ssh)

        log.unlink()
        subprocess.run(["bash", str(launcher_fixture.SHELL), "--readiness-only",
                        "--forward-graphics-env", "--out", str(self.out / "r2.json")],
                       capture_output=True, text=True, timeout=30, env=env, check=False)
        opt_in_ssh = log.read_text()
        self.assertIn("export __GL_YIELD=USLEEP;", opt_in_ssh)
        self.assertIn("export QT_QPA_UPDATE_IDLE_TIME=0;", opt_in_ssh)

        # Item 3: check_usb_port verifies port dir; check_ssh checks HU_KEY_PATH & PULSE_SINK.
        usb = self.out / "usb"
        (usb / "1-2.3").mkdir(parents=True)
        live.check_usb_port("1-2.3", usb)
        with self.assertRaises(ValueError):
            live.check_usb_port("1-2.1", usb)

        with patch.object(live.subprocess, "run",
                          return_value=subprocess.CompletedProcess([], 11, "", "HU_KEY_PATH unset")):
            with self.assertRaisesRegex(ValueError, "HU_KEY_PATH"):
                live.check_ssh("jetson.local")
        with patch.object(live.subprocess, "run",
                          return_value=subprocess.CompletedProcess([], 0, "", "")) as mock_ssh:
            live.check_ssh("jetson.local")
        probe = mock_ssh.call_args.args[0][-1]
        self.assertIn("HU_KEY_PATH", probe)
        self.assertIn("PULSE_SINK", probe)

    @patch.object(live, "power", return_value=contextlib.nullcontext([]))
    @patch.object(live, "launch")
    def test_opening_drive_retry_once_and_display_exit_before_first_picture(self, launch, _power):
        # Item 1: opening software drive retries ONCE when first attempt fails (e.g. waiting_idr_max).
        opening = live.CELLS[0]  # 720p30-software
        d1 = self.out / "drive"
        d2 = self.out / "drive-retry"
        d1.mkdir()
        d2.mkdir()
        (d1 / "result.json").write_text('{"verdict":"FAIL","failure":"waiting_idr_max"}')
        (d2 / "result.json").write_text('{"verdict":"PASS"}')
        soak = self.out / "soak"
        soak.mkdir()
        (soak / "stage-1800s-capture.json").write_text('{"monotonic_origin_ns":0}')
        (soak / "stage-1800s-result.json").write_text(json.dumps(dict(
            verdict="PASS", measurement_origin="live", duration_seconds=1800, crashes=0,
            violations=[], metrics={}, video_pacing=_real_pacing_summary(self.out, 10, 0),
            run_status=dict(startup_wait_seconds=1, display_survived=True, display_exit_code=0),
            video_setup=dict(name="720p30-software", negotiated_profiles=["1280x720@30:h264"],
                             presented_paths=["software"]))))
        launch.side_effect = [(1, False), (0, False), (0, False)]
        with patch.object(live, "frames", return_value={"flags": []}), patch.object(live, "host", return_value={}):
            retried = live.measure(self.args, opening, self.out, self.stop, self.terms)
        self.assertEqual(retried["outcome"], "PASS")
        self.assertEqual(launch.call_count, 3)

        # Item 5: display exits by itself before first picture (presented_paths=[], display_exit=1,
        # right profile negotiated) -> final FAIL, not BLOCKED forever.
        gpu_upload = live.CELLS[2]  # 720p30-gpu_upload
        (d1 / "result.json").write_text(json.dumps(dict(
            verdict="FAIL", failure="display_exit_1", display_exit=1,
            video_setup=dict(name="720p30-gpu_upload", negotiated_profiles=["1280x720@30:h264"],
                             presented_paths=[]))))
        launch.side_effect = [(1, False)]
        early_exit = live.measure(self.args, gpu_upload, self.out, self.stop, self.terms)
        self.assertEqual(early_exit["outcome"], "FAIL")
        self.assertTrue(early_exit["final"])

    @patch.object(live, "check_usb_port")
    @patch.object(live, "check_ssh")
    @patch.object(live, "idle", return_value=dict(mean=4.2))
    @patch.object(live, "measure")
    def test_opening_without_1800s_stops_row_and_time_limit_rechecked_after_wait(self, measure, _idle, _ssh, _usb):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)

        # Item 1: opening 1080p60-software fails drive (no 1800 s metrics) -> row stops immediately (1 call, not 5).
        self.args.row = "1080p60"
        measure.return_value = live.matrix.outcome("FAIL", ["drive FAIL: av_p99. No 1800 s stage"], True)
        with patch.object(live.matrix, "wait_ready", return_value=[]):
            self.assertEqual(run(), 1)
        self.assertEqual(measure.call_count, 1)
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertIn("1080p60", summary.get("not_comparable_rows", []))

        # Item 2: time limit is re-checked AFTER wait_ready() returns.
        with tempfile.TemporaryDirectory() as other:
            self.args.out = Path(other)
            self.args.row = "720p30"
            self.args.time_limit_minutes = 60.0
            measure.reset_mock()
            now = [1000.0]

            def fake_wait(_budget, _cap, _stop):
                now[0] += 1200.0  # 20 min spent waiting -> 40 min left < 44.5 min needed
                return []

            with (patch.object(live.time, "monotonic", side_effect=lambda: now[0]),
                  patch.object(live.matrix, "wait_ready", side_effect=fake_wait)):
                self.assertEqual(run(), 3)
            self.assertEqual(measure.call_count, 0)

    @patch.object(live, "check_usb_port")
    @patch.object(live, "check_ssh")
    @patch.object(live.matrix, "wait_ready", return_value=[])
    @patch.object(live, "idle", return_value=dict(mean=4.5))
    @patch.object(live, "measure")
    def test_resume_holds_closing_software_and_reports_display_rss_growth(self, measure, _idle, _ready, _ssh, _usb):
        def run():
            with patch.object(live, "conditions", return_value=self.terms):
                return live.run(self.args, self.stop)

        pass_result = live.matrix.outcome("PASS", [], metrics=_good_metrics(), gates={})
        measure.side_effect = lambda _, c, *rest: (live.disturbed("build") if c == self.cell else pass_result)
        self.assertEqual(run(), 3)
        self.assertEqual(measure.call_count, 14)
        table = (self.out / "table.md").read_text()
        self.assertIn("Display RSS growth %", table)
        self.assertIn("| 1.2 |", table)
        self.assertIn("Forwarded graphics env: __GL_YIELD=USLEEP", table)

        self.args.cell = self.cell.name
        measure.side_effect = None
        measure.return_value = pass_result
        self.assertEqual(run(), 3)
        self.assertEqual(measure.call_count, 15)

        self.args.cell = None
        self.assertEqual(run(), 0)
        self.assertEqual(measure.call_count, 16)
        self.assertEqual(measure.call_args.args[1].name, "720p30-software-again")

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

    @patch.object(live, "check_usb_port")
    @patch.object(live, "check_ssh")
    @patch.object(live, "idle", return_value=dict(mean=4.2))
    @patch.object(live, "measure")
    def test_preflight_kill_cleanup_and_signal_stop(self, measure, _idle, check_ssh, _usb):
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
