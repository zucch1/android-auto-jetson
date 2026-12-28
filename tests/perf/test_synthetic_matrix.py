#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The synthetic matrix (tools/perf/aa_synthetic_matrix.py) against fake programs.

The fakes speak the records of aa-test-receiver --pace and aa-dummy-display. No
display, D-Bus service, sound or Jetson is used.
"""
from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
import aa_synthetic_matrix as matrix  # noqa: E402

RECEIVER = '''#!/usr/bin/env python3
import json, signal, sys, time
def say(**event): print(json.dumps(event), flush=True)
arg = lambda name: sys.argv[sys.argv.index(name) + 1]
fps = int(arg("--pace").split("@")[1].split(":")[0])
units = int(arg("--duration-ms")) * fps // 1000
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
say(event="ready", units=1)
start = time.monotonic_ns() + 100_000_000
say(event="pace_started", start_ns=start, fps=fps, units=units)
for frame in range(units):
    due = start + frame * 1_000_000_000 // fps
    time.sleep(max(0, due - time.monotonic_ns()) / 1e9)
    say(event="video_ipc_send", frame=frame, timestamp_ns=due, observed_ns=due + 1000)
say(event="video_sent", units=units, offered=units, backpressure=0, connected=True)
time.sleep(60)
'''

# Follows the receiver's log beside its own, as if through the socket. FAULT picks what goes wrong.
DISPLAY = '''#!/usr/bin/env python3
import json, os, pathlib, signal, sys, time
here = pathlib.Path(sys.argv[0]).parent
fault = (here / "fault").read_text() if (here / "fault").exists() else ""
path = next(a.split("=")[1] for a in sys.argv if a.startswith("--video-path="))
if "--check-pipeline" in sys.argv:
    if path == "gpu_blit":
        sys.exit(print("channel_unsupported_capability: gpu_blit is not implemented yet", file=sys.stderr) or 2)
    if fault == "not_built" and path == "gpu_zero_copy":
        sys.exit(print("channel_unsupported_capability: gpu_zero_copy: not_built", file=sys.stderr) or 2)
    sys.exit(0)
with open(here / "launched", "a") as out: out.write(path + "\\n")
(here / "display.env").write_text(json.dumps(dict(os.environ)))
(here / "display.pid").write_text(str(os.getpid()))
running = True
def stop(*_):
    global running
    running = False
signal.signal(signal.SIGTERM, stop)
label = "software" if fault == "fallback" else path
gpu = path.startswith("gpu_")
def say(event, **more):
    print(json.dumps({"event": event, **more, **({"video_path": label} if event.startswith("video_") else {})}), flush=True)
say("video_path_selected")
pacing = open(os.environ["AA_DISPLAY_PACING_LOG"], "w", buffering=1)
log = open(pathlib.Path(os.environ["AA_DISPLAY_PACING_LOG"]).parent / "receiver.log")
rest = ""
while running:
    rest += log.readline()
    if not rest.endswith("\\n"):
        time.sleep(0.002)
        continue
    event, rest = json.loads(rest), ""
    if event["event"] != "video_ipc_send": continue
    frame, ts = event["frame"], event["timestamp_ns"]
    if fault == "crash" and frame == 45: os._exit(7)
    say("video_ipc_receive", frame=frame, timestamp_ns=ts, observed_ns=ts + 2_000_000)
    if fault == "lost" and frame == 45: continue
    say("video_decode_completed", frame=frame, timestamp_ns=ts, submitted_ns=ts + 3_000_000, completed_ns=ts + 8_000_000)
    kind = "superseded" if fault == "superseded" and frame % 10 == 5 else "presented"
    pacing.write(json.dumps(dict(event="video_outcome", kind=kind, frame=frame, timestamp_ns=ts, at_ns=ts + 11_000_000,
                 offered_ns=ts + 9_000_000, owed_since_ns=ts + 9_000_000, last_pass_ns=None, refresh_ns=16666666)) + "\\n")
    if kind == "superseded" or (fault == "silent" and frame == 45): continue
    more = {} if not gpu else dict(drawn_ns=ts + 11_000_000, queued_ns=ts + 12_000_000, cpu_copies=0, cpu_copied_bytes=0,
        gl_uploads=3 if path == "gpu_upload" and fault != "no_upload" else 0)
    if fault == "copy" and frame == 45: more["cpu_copies"] = 1
    say("video_presented", frame=frame, scheduled_ns=ts, completed_ns=ts + 12_000_000, **more)
    if fault == "fence_lost" and frame == 45: say("video_note", observations_lost=2)
    if gpu and not (fault == "fence_unseen" and frame == 45): say("video_fence_seen", frame=frame, scheduled_ns=ts, fence_seen_ns=ts + 20_000_000)
pacing.write('{"event":"pacing_log_end","dropped":0,"io_errors":0}\\n')
if fault != "truncated": say("telemetry_complete")
'''

TERMS = {"commit": "c0ffee", "tree_modified": False, "build_type": "Release", "binaries": {}, "qt": "libQt6Core.so.6.4.2",
         "screen": [], "dpms": None, "graphics_env": {}, "qualification_allowlist": None,
         "hardware": {"machine": "aarch64", "kernel_release": "5.15.0-tegra", "model": "Jetson", "l4t_release": "R36",
                      "power_mode": "15W", "cpufreq_governor": "schedutil"}}


def terms(args) -> dict:
    return {**TERMS, "set": args.targets or "matrix", "seconds": args.seconds, "warmup_s": min(1, args.seconds)}


class Case(unittest.TestCase):
    def setUp(self) -> None:
        holder = tempfile.TemporaryDirectory(prefix="matrix-test-")
        self.addCleanup(holder.cleanup)
        self.root = Path(holder.name)
        self.build = self.root / "build"
        self.build.mkdir()
        for name, text in (("aa-test-receiver", RECEIVER), ("aa-dummy-display", DISPLAY)):
            (self.build / name).write_text(text)
            (self.build / name).chmod(0o755)
        self.out = self.root / "out"
        clip = self.root / "clip"
        clip.write_bytes(b"clip")
        for target, value in (("conditions", terms), ("ensure_clip", lambda out, cell, stop: (clip, "hash")),
                              ("contention", lambda own=(): []), ("WARMUP_S", 1), ("TAIL_S", 1)):
            patcher = patch.object(matrix, target, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        display = patch.dict(os.environ, {"DISPLAY": ":none"})
        display.start()
        self.addCleanup(display.stop)

    def run_matrix(self, *extra: str, fault: str = "", seconds: int = 1) -> int:
        (self.build / "fault").write_text(fault)
        return matrix.main(["--build-dir", str(self.build), "--out", str(self.out), "--seconds", str(seconds), *extra])

    def cell(self, name: str) -> dict:
        return json.loads((self.out / "cells" / f"{name}.json").read_text())

    def one(self, name: str, fault: str = "", *extra: str) -> dict:
        self.run_matrix("--cells", name, *extra, fault=fault)
        return self.cell(name)


class Outcomes(Case):
    def test_a_clean_cell_passes_with_its_figures_and_names_what_it_could_not_read(self) -> None:
        result = self.one("720p30-gpu_zero_copy")
        self.assertEqual((result["outcome"], result["final"]), ("PASS", True), result["reasons"])
        metrics = result["metrics"]
        self.assertEqual(metrics["frames"]["presented"], 30)
        self.assertEqual(metrics["schedule_to_present_ms"]["drawn"]["p50"], 11.0)
        self.assertEqual(metrics["schedule_to_present_ms"]["frame_swapped"]["p99"], 12.0)
        self.assertEqual(metrics["fence_after_draw_ms"]["max"], 9.0)
        self.assertEqual(metrics["per_frame"]["cpu_copies"]["max"], 0)
        self.assertIn("vdd_in_w", result["unreadable"].keys() | metrics.keys())

    def test_each_fault_fails_with_its_gate(self) -> None:
        for fault, reason in (("fallback", "wrong_path"), ("copy", "copies"), ("lost", "frames_lost"),
                              ("silent", "disposition"), ("superseded", "not_presented"),
                              ("truncated", "display_log_incomplete"),
                              ("fence_unseen", "fence_telemetry_incomplete: 1 "),
                              ("fence_lost", "fence_telemetry_incomplete: 0 "), ("crash", "display_exited: 7")):
            with self.subTest(fault):
                self.out = self.root / fault
                result = self.one("720p30-gpu_zero_copy", fault)
                self.assertEqual((result["outcome"], result["final"]), ("FAIL", True))
                self.assertTrue(any(entry.startswith(reason) for entry in result["reasons"]), result["reasons"])
                if fault == "superseded":
                    self.assertIn("pacing causes over the whole run {'unjoined': ", result["reasons"][-1])

    def test_a_refused_path_is_blocked_but_a_build_without_it_is_not_an_answer(self) -> None:
        blocked = self.one("720p30-gpu_blit")
        self.assertEqual((blocked["outcome"], blocked["final"]), ("BLOCKED", True))
        self.assertIn("not implemented", blocked["reasons"][0])
        self.assertEqual(blocked["evidence"]["exit"], 2)
        setup = self.one("720p30-gpu_zero_copy", "not_built")
        self.assertEqual((setup["outcome"], setup["final"]), ("BLOCKED", False))

    def test_a_build_during_the_cell_leaves_it_open(self) -> None:
        seen = iter([[]])
        with patch.object(matrix, "contention", lambda own=(): next(seen, ["build:1 ninja"])):
            result = self.one("720p30-software")
        self.assertEqual((result["outcome"], result["final"], result["measured_outcome"]), ("BLOCKED", False, "PASS"))

    def test_rss_growth_needs_every_sample_of_both_ends(self) -> None:
        def read(rss: list, seconds: int = 100) -> tuple[dict, list[str]]:
            return matrix.read_host([{"monotonic_ns": index * 5_000_000_000, "rss_mb": value, "ticks": None,
                                      "threads": {}, "temps_c": {}} for index, value in enumerate(rss)], {}, seconds)
        metrics, failures = read([100.0] * 10 + [None] + [105.0] * 10)
        self.assertEqual((metrics["display_rss_mb"]["growth_pct"], failures), (5.0, []))
        self.assertTrue(read([100.0] * 10 + [120.0] * 11)[1][0].startswith("rss_growth"))
        for rss in ([], [100.0], [None] * 21, [100.0] * 20, [100.0] * 20 + [None], [None] + [100.0] * 20):
            metrics, failures = read(rss)
            self.assertNotIn("display_rss_mb", metrics)
            self.assertTrue(failures[0].startswith("rss_unmeasured"), rss)

    def test_the_report_says_which_clocks_were_pinned(self) -> None:
        def write(directory: Path, name: str, *values: int) -> None:
            directory.mkdir(parents=True)
            for part, value in zip(("cur", "min", "max"), values):
                (directory / name.format(part)).write_text(f"{value}\n")

        with tempfile.TemporaryDirectory() as holder:
            root = Path(holder)
            engines, cores = root / "class/devfreq", root / "devices/system/cpu/cpufreq"
            write(engines / "1.nvdec", "{}_freq", 166400000, 115200000, 524800000)
            write(engines / "2.vic", "{}_freq", *(435200000,) * 3)
            write(engines / "bwmgr", "{}_freq", 2133000000, 204000000, 3199000000)
            write(engines / "3.ofa", "{}_freq", 1, 1, 1)
            write(engines / "4.gpu", "{}_freq")  # unreadable
            write(cores / "policy0", "scaling_{}_freq", 1728000, 729600, 1728000)
            write(cores / "policy4", "scaling_{}_freq", 729600, 729600, 1728000)
            clocks = matrix.clocks_mhz(root)
        self.assertEqual(clocks, {"cpu": [729.6, 729.6, 1728], "emc": [2133, 204, 3199],
                                  "nvdec": [166.4, 115.2, 524.8], "vic": [435.2] * 3})
        still = {"rss_mb": 1.0, "ticks": None, "threads": {}, "temps_c": {}}
        metrics, _ = matrix.read_host(
            [dict(still, monotonic_ns=0, clocks_mhz=clocks),
             dict(still, monotonic_ns=1, clocks_mhz=dict(clocks, nvdec=[230.4, 115.2, 524.8]))], {}, 5)
        self.assertEqual(metrics["clocks_mhz"]["nvdec"], {"mean": 198.4, "min": 166.4, "max": 230.4, "pinned": False})
        self.assertEqual({name for name, clock in metrics["clocks_mhz"].items() if clock["pinned"]}, {"vic"})

    def test_the_60_fps_targets_gate_only_the_target_cells(self) -> None:
        result = self.one("1080p60-gpu_zero_copy-run1", "", "--targets", "gpu_zero_copy")
        self.assertEqual(result["outcome"], "FAIL")
        self.assertEqual(result["reasons"], ["target vdd_in_w mean: unreadable"])


class Runs(Case):
    def test_a_short_run_of_every_cell_never_completes_the_matrix(self) -> None:
        row = [cell for cell in matrix.cell_set(None) if cell.size == "720p"]
        with patch.object(matrix, "cell_set", lambda target: row):
            self.assertEqual(self.run_matrix(), 3)
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertEqual(summary["gaps"], ["trial: cells ran 1 s, not 1800 s"])
        self.assertIn("Incomplete", (self.out / "table.md").read_text())
        self.assertEqual((self.build / "launched").read_text().split(),
                         ["software", "nvdec_cpu", "gpu_upload", "gpu_zero_copy", "software"])

    def test_only_every_final_full_length_cell_on_a_jetson_completes_it(self) -> None:
        cells = matrix.cell_set(None)
        results = {cell.name: {"outcome": "PASS", "final": True} for cell in cells}
        full = {**TERMS, "set": "matrix", "seconds": 1800, "warmup_s": 30}
        self.assertTrue(matrix.summarize(cells, results, full)["complete"])
        host = {**TERMS["hardware"], "kernel_release": "6.8.0-generic", "l4t_release": None}
        for changed in ({"seconds": 1799}, {"commit": None}, {"tree_modified": True}, {"hardware": host}):
            self.assertFalse(matrix.summarize(cells, results, full | changed)["complete"], changed)
        self.assertFalse(matrix.summarize(cells, dict(list(results.items())[1:]), full)["complete"])

    def test_a_rerun_skips_final_cells_and_refuses_other_conditions(self) -> None:
        self.run_matrix("--cells", "720p30-software,720p30-gpu_zero_copy", fault="not_built")
        self.run_matrix("--cells", "720p30-software,720p30-gpu_zero_copy")
        self.assertEqual((self.build / "launched").read_text().split(), ["software", "gpu_zero_copy"])
        self.assertEqual(self.run_matrix("--cells", "720p30-software", seconds=2), 2)

    def test_the_closing_baseline_runs_again_when_another_cell_ran_after_it(self) -> None:
        both = "720p30-software,720p30-software-again"
        self.run_matrix("--cells", "720p30-software-again")
        first = self.cell("720p30-software-again")["started"]
        self.run_matrix("--cells", "720p30-software")
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertIn("720p30-software-again: ran before the first software cell of its row", summary["gaps"])
        self.assertEqual(summary["software_first_and_last"], {})
        for _ in range(2):  # the second time, everything is in order and nothing runs
            self.run_matrix("--cells", both)
        self.assertGreater(self.cell("720p30-software-again")["started"], first)
        self.assertEqual((self.build / "launched").read_text().split(), ["software"] * 3)
        self.assertIn("720p30", json.loads((self.out / "summary.json").read_text())["software_first_and_last"])

    def test_a_cell_that_ran_before_the_opening_baseline_runs_again(self) -> None:
        for names in ("gpu_upload", "software", "software-again"):
            self.run_matrix("--cells", f"720p30-{names}")
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertIn("720p30-gpu_upload: ran before the first software cell of its row", summary["gaps"])
        self.assertEqual(summary["software_first_and_last"], {})
        for _ in range(2):  # the second time, everything is in order and nothing runs
            self.run_matrix("--cells", "720p30-software,720p30-gpu_upload,720p30-software-again")
        self.assertEqual((self.build / "launched").read_text().split(),
                         ["gpu_upload", "software", "software", "gpu_upload", "software"])
        summary = json.loads((self.out / "summary.json").read_text())
        self.assertFalse([gap for gap in summary["gaps"] if "row" in gap])
        self.assertIn("720p30", summary["software_first_and_last"])

    def test_a_row_waits_for_its_opening_baseline(self) -> None:
        seen = iter([[]])
        with patch.object(matrix, "contention", lambda own=(): next(seen, ["build:1 ninja"])):
            self.run_matrix("--cells", "720p30-software,720p30-gpu_upload")
        self.assertFalse(self.cell("720p30-software")["final"])
        self.assertEqual((self.build / "launched").read_text().split(), ["software"])
        self.run_matrix("--cells", "720p30-software,720p30-gpu_upload")
        self.assertEqual((self.build / "launched").read_text().split(), ["software", "software", "gpu_upload"])

    def test_children_cannot_reach_the_sound_server_the_system_bus_or_the_user_bus(self) -> None:
        with patch.dict(os.environ, {"AA_STRAY_SWITCH": "1", "DBUS_SESSION_BUS_ADDRESS": "unix:path=/user"}):
            self.one("720p30-software")
        env = json.loads((self.build / "display.env").read_text())
        self.assertEqual((env["PULSE_SERVER"], env["PIPEWIRE_REMOTE"]), ("/nonexistent",) * 2)
        self.assertEqual(env["DBUS_SYSTEM_BUS_ADDRESS"], "unix:path=/nonexistent")
        self.assertTrue(env["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:path=/dev/shm/aa-matrix-"))
        self.assertNotIn("AA_STRAY_SWITCH", env)

    def interrupted(self, number: int) -> int:
        """Signal a run in its first cell; the exit status, once its display is known to be gone."""
        script = ("import sys; from unittest.mock import patch; sys.path[:0] = sys.argv[1:3]\n"
                  "import aa_synthetic_matrix as m, test_synthetic_matrix as t, pathlib\n"
                  "m.conditions = t.terms; m.contention = lambda own=(): []\n"
                  "m.ensure_clip = lambda out, cell, stop: (pathlib.Path('/dev/null'), 'hash')\n"
                  "sys.exit(m.main(sys.argv[3:]))")
        run = subprocess.Popen([sys.executable, "-B", "-c", script, str(ROOT / "tools/perf"), str(Path(__file__).parent),
                                "--build-dir", str(self.build), "--out", str(self.out), "--seconds", "60"],
                               stdout=subprocess.DEVNULL)
        pid = self.build / "display.pid"
        deadline = time.monotonic() + 20
        while not (pid.exists() and pid.read_text()) and time.monotonic() < deadline:
            time.sleep(0.05)
        run.send_signal(number)
        status = run.wait(20)
        while Path(f"/proc/{pid.read_text()}").exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(Path(f"/proc/{pid.read_text()}").exists(), "the display outlived the run")
        self.assertEqual(list((self.out / "cells").iterdir()), [])
        self.leftovers = list(Path("/dev/shm").glob(f"aa-matrix-{run.pid}-*"))
        return status

    def test_a_stopped_run_leaves_no_process_or_file_and_the_cell_open(self) -> None:
        self.assertEqual(self.interrupted(signal.SIGTERM), 128 + signal.SIGTERM)
        self.assertEqual(self.leftovers, [])

    def test_a_killed_run_leaves_no_process_and_the_next_one_clears_its_files(self) -> None:
        self.assertEqual(self.interrupted(signal.SIGKILL), -signal.SIGKILL)
        self.assertEqual(len(self.leftovers), 1)
        matrix.remove_leftovers()
        self.assertFalse(self.leftovers[0].exists())


class Clip(unittest.TestCase):
    """Clip generation, with a gst-launch-1.0 that writes half a file and then hangs, fails or finishes."""

    def setUp(self) -> None:
        holder = tempfile.TemporaryDirectory(prefix="matrix-clip-")
        self.addCleanup(holder.cleanup)
        self.root = Path(holder.name)
        (self.root / "out").mkdir()
        self.streams = self.root / "out/streams"
        self.encoder("sleep 60")
        environment = patch.dict(os.environ, {"PATH": f"{self.root}:{os.environ['PATH']}"})
        environment.start()
        self.addCleanup(environment.stop)

    def encoder(self, then: str) -> None:
        program = self.root / "gst-launch-1.0"
        program.write_text(f"""#!/bin/sh
for last; do :; done
printf half > "${{last#location=}}"
echo $$ > {self.root}/pid.new && mv {self.root}/pid.new {self.root}/pid
exec {then}
""")
        program.chmod(0o755)

    def interrupted(self, number: int) -> int:
        script = ("import sys, signal, pathlib; sys.path.insert(0, sys.argv[1]); import aa_synthetic_matrix as m\n"
                  "stop = m.StopFlag(); signal.signal(signal.SIGTERM, stop)\n"
                  "sys.exit(9 if m.ensure_clip(pathlib.Path(sys.argv[2]), m.cell_set(None)[0], stop) is None else 0)")
        run = subprocess.Popen([sys.executable, "-B", "-c", script, str(ROOT / "tools/perf"), str(self.root / "out")])
        deadline = time.monotonic() + 20
        while not (self.root / "pid").exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        run.send_signal(number)
        status = run.wait(20)
        encoder = Path("/proc") / (self.root / "pid").read_text().strip()
        while encoder.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(encoder.exists(), "the encoder outlived the run")
        self.assertFalse((self.streams / "720p30.h264").exists())
        self.leftovers = list(Path("/dev/shm").glob(f"aa-matrix-{run.pid}-*"))
        return status

    def test_a_stop_ends_the_encoder_and_removes_its_file(self) -> None:
        self.assertEqual(self.interrupted(signal.SIGTERM), 9)
        self.assertEqual((list(self.streams.iterdir()), self.leftovers), ([], []))

    def test_a_kill_ends_the_encoder_and_the_next_run_makes_a_whole_clip(self) -> None:
        self.assertEqual(self.interrupted(signal.SIGKILL), -signal.SIGKILL)
        matrix.remove_leftovers()
        self.encoder("true")
        path, _ = matrix.ensure_clip(self.root / "out", matrix.cell_set(None)[0], matrix.StopFlag())
        self.assertEqual(list(self.streams.iterdir()), [path])
        self.assertFalse(any(leftover.exists() for leftover in self.leftovers))

    def test_a_failed_encoder_leaves_no_clip(self) -> None:
        self.encoder("false")
        with self.assertRaises(matrix.ClipError):
            matrix.ensure_clip(self.root / "out", matrix.cell_set(None)[0], matrix.StopFlag())
        self.assertEqual(list(self.streams.iterdir()), [])


class Refusals(Case):
    def test_only_an_up_to_date_build_of_this_checkout_is_accepted(self) -> None:
        def cache(source: Path) -> None:
            (self.build / "CMakeCache.txt").write_text(
                f"CMAKE_HOME_DIRECTORY:INTERNAL={source}\nCMAKE_GENERATOR:INTERNAL=Ninja\n"
                f"CMAKE_MAKE_PROGRAM:FILEPATH={ninja}\n")
        ninja = shutil.which("ninja") or self.skipTest("no ninja")
        (self.build / "source").write_text("1")
        (self.build / "build.ninja").write_text(
            "rule cp\n  command = cp $in $out\n" + "".join(f"build {name}: cp source\n" for name in matrix.PROGRAMS))
        cache(ROOT)
        with self.assertRaisesRegex(matrix.BuildGuardError, "not up to date"):  # never built by this tree
            matrix.require_current_build(self.build)
        subprocess.run([ninja, "-C", str(self.build)], check=True, stdout=subprocess.DEVNULL)
        matrix.require_current_build(self.build)
        cache(self.root)
        with self.assertRaisesRegex(matrix.BuildGuardError, "was built from"):
            matrix.require_current_build(self.build)
        cache(ROOT)
        later = time.time() + 5
        os.utime(self.build / "source", (later, later))
        subprocess.run([ninja, "-C", str(self.build), matrix.PROGRAMS[0]], check=True, stdout=subprocess.DEVNULL)
        with self.assertRaisesRegex(matrix.BuildGuardError, "not up to date"):  # only the other one is stale
            matrix.require_current_build(self.build)

    def test_a_path_that_reports_no_uploads_is_not_gpu_upload(self) -> None:
        self.assertTrue(any(entry.startswith("no_upload_counted")
                            for entry in self.one("720p30-gpu_upload", "no_upload")["reasons"]))

    def test_usage_errors_run_nothing(self) -> None:
        for extra in (["--cells", "720p30-nothing"], ["--seconds", "0"]):
            with self.assertRaises(SystemExit) as stopped, patch.object(sys, "stderr", open(os.devnull, "w")):
                self.run_matrix(*extra)
            self.assertEqual(stopped.exception.code, 2)
        with patch.dict(os.environ, {"DISPLAY": ""}):
            self.assertEqual(self.run_matrix(), 2)
        self.assertFalse((self.build / "launched").exists())


class Tegrastats(unittest.TestCase):
    def test_loads_and_power_are_read_and_missing_ones_stay_missing(self) -> None:
        read = matrix.tegrastats([
            "RAM 1/2MB EMC_FREQ 4%@2133 GR3D_FREQ 20%@[305] NVDEC off VIC 7%@115 cpu@45.5C VDD_IN 4500mW/4400mW",
            "RAM 1/2MB EMC_FREQ 6%@2133 GR3D_FREQ 40%@[305] NVDEC 30%@729 VIC off cpu@45.5C VDD_IN 5500mW/4400mW"])
        self.assertEqual({key: value["mean"] for key, value in read.items()},
                         {"emc_pct": 5, "gpu_pct": 30, "nvdec_pct": 15, "vic_pct": 3.5, "vdd_in_w": 5})
        self.assertEqual(set(matrix.tegrastats(["GR3D_FREQ 0% VDD_IN 4500mW/4400mW"])), {"gpu_pct", "vdd_in_w"})


if __name__ == "__main__":
    unittest.main()
