#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""The synthetic rows of #85's comparison matrix (docs/gpu-video.md §16, PR 9).

    DISPLAY=:0 python3 -B tools/perf/aa_synthetic_matrix.py \\
        --build-dir build/host-release --out ~/aa-matrix

Run it on the Jetson, in the desktop session, with nothing else running. Each
cell loops one generated H.264 clip through the real video socket
(aa-test-receiver --pace) into the real aa-dummy-display on one explicit path,
measures 1800 s after a 30 s warm-up, and writes cells/<cell>.json. table.md and
summary.json are rewritten after every cell. Running the same command again
continues at the first cell without a final result. A row's software cells must run
first and last: without a final first one the rest of the row is skipped, and a cell
that ran out of that order runs again.

The build must be this checkout's and up to date (``ninja -n`` has nothing to do),
so the recorded commit is the one both programs were built from.

``--targets PATH`` runs §16's 60 fps targets for one path instead: 1080p60 and
1440p60, three runs each. ``--cells`` selects cells and ``--seconds`` shortens
them for a trial; neither can complete the matrix.

Outcomes. PASS and FAIL are measured. BLOCKED is a path this platform refuses,
with the refusal. A cell disturbed by a build or package maintenance is BLOCKED
and not final: the next run repeats it.

Gates of every cell:
* the display names the requested path on every record, and never fell back;
* every frame of the window was sent, received and decoded, and was presented
  once or has a disposition, with ordered stages; no fault, clean teardown,
  complete logs;
* gpu_zero_copy reports no CPU copy and no GL upload, gpu_upload reports uploads;
* a GPU path's fence was observed for every presented frame, and no observation was lost;
* §16's cadence at the cell's rate: 59.5/60 of it in every 60 s window, and at
  most 1.5 % of frames not presented;
* RSS growth under the #85 budget (last tenth of the window over the first), with
  every sample of both tenths readable.
§16's latency, CPU, power and fence targets are defined for 60 fps input, so
they gate --targets cells only; a matrix cell records the same figures.

Not measured here: pixels (§16 gate 1), driver-level copies (gate 2), injected
faults, stalls and reopens (gates 3 to 5), H.265 and 10-bit. Scanout is
unmeasured under X11. Loads that tegrastats does not print are "unreadable".

It uses a private session bus without service activation, private sockets in
/dev/shm, no system bus and no audio server. It never touches a phone, Wi-Fi,
Bluetooth or the helper. Logs are written to /dev/shm (the Jetson's disk stalls
for seconds) and compressed into --out between cells.

Exit: 0 every cell of the set is final and none failed; 1 a cell failed; 2 usage
or changed conditions; 3 the set is incomplete, always so for a trial;
128+N stopped by signal N.
"""
from __future__ import annotations

import argparse
import ctypes
import gzip
import json
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from collections.abc import Iterable, Iterator
from dataclasses import dataclass
from pathlib import Path

import aa_host_preflight as host
import aa_video_pacing as pacing
from aa_build_guard import BuildGuardError, _sha256, cache_path, require_optimized_build
from aa_perf_report import BUDGETS
from aa_projection_collect import (_cpu_ticks, _rss_mb, _target_hardware_state, _terminate,
                                   _thermal_zones, ancestors, build_processes)
from aa_soak_chain import StopFlag

SCHEMA = "aa-synthetic-matrix/1"
PATHS = ("software", "nvdec_cpu", "gpu_upload", "gpu_zero_copy", "gpu_blit")
RASTER = ("software", "nvdec_cpu")
SIZES = {"720p": (1280, 720), "1080p": (1920, 1080), "1440p": (2560, 1440)}
FULL_SECONDS, WARMUP_S, TAIL_S = 1800, 30, 2
TARGET_RUNS = 3
START_TIMEOUT_S = 60.0
SAMPLE_S = 5.0
CLIP_FRAMES = 240
CLIP_TIMEOUT_S = 300.0
RAM = Path("/dev/shm")
RAM_BYTES_PER_FRAME = 4096  # every log of a cell, with margin (about 1.5 KiB measured)
ROOT = Path(__file__).resolve().parents[2]
PROGRAMS = ("aa-dummy-display", "aa-test-receiver")

FPS_SHARE = 59.5 / 60
NOT_PRESENTED_PCT = 1.5
SUPERSEDED_MEDIAN_PCT = 0.5
# metric, statistic, limit, sizes it applies to (§16 "Qualification targets")
TARGETS = (("decode_ms", "p50", 15.0, None), ("decode_ms", "p99", 30.0, None),
           ("submit_to_queued_ms", "p99", 50.0, None), ("fence_after_draw_ms", "p99", 33.0, None),
           ("display_cpu_pct_one_core", None, 35.0, "1080p"), ("vdd_in_w", "mean", 7.5, "1080p"))

# A display refusal that says the platform cannot run the path. Anything else
# (a build without the backend, bad flags) is a setup mistake, not an outcome.
REFUSALS = ("channel_unsupported_capability", "channel_decode_unavailable", "codec_unsupported")
FAULT_EVENTS = frozenset({
    "display_error", "gpu_fault", "gpu_refused", "gpu_pool_unresolved",
    "video_upload_quarantine", "video_path_fallback", "video_path_restart_required",
    "decode_loss_incomplete"})
OTHER_AA = ("aa-dummy-displa", "aa-wired-receiv", "aa-wireless-rec", "aa-test-receive")
BUS_CONFIG = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>session</type><listen>unix:path={path}</listen><auth>EXTERNAL</auth>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/>
<allow own="*"/></policy></busconfig>
"""


@dataclass(frozen=True)
class Cell:
    name: str
    size: str
    fps: int
    path: str
    targets: bool = False

    @property
    def row(self) -> str:
        return f"{self.size}{self.fps}"

    @property
    def profile(self) -> str:
        width, height = SIZES[self.size]
        return f"{width}x{height}@{self.fps}:h264"


def cell_set(target_path: str | None) -> list[Cell]:
    if target_path:
        return [Cell(f"{size}60-{target_path}-run{run}", size, 60, target_path, True)
                for size in ("1080p", "1440p") for run in range(1, TARGET_RUNS + 1)]
    return [Cell(f"{size}30-{path}{suffix}", size, 30, path) for size in ("720p", "1080p")
            for path, suffix in (*((path, "") for path in PATHS), ("software", "-again"))]


class ClipError(Exception):
    """The row's clip could not be generated."""


# ---- the generated clip ------------------------------------------------------------
def clip_command(cell: Cell, out: Path) -> list[str]:
    """The hardware tests' recipe (tests/consumer/gpu/hardware/HardwareClips.hpp), with the
    access-unit delimiters aa-test-receiver splits on, the baseline profile, and one
    keyframe per loop. Every picture changes everywhere, at a phone's bitrate (7 Mbit/s at
    1080p60): smpte's noise needs 25 at 1080p30, which would measure the clip."""
    width, height = SIZES[cell.size]
    return ["gst-launch-1.0", "-q", "videotestsrc", f"num-buffers={CLIP_FRAMES}", "pattern=zone-plate",
            "kx2=6", "ky2=6", "kt=2", "!",
            f"video/x-raw,format=I420,width={width},height={height},framerate={cell.fps}/1,colorimetry=bt709",
            "!", "x264enc", "pass=quant", "quantizer=28", "speed-preset=ultrafast", "tune=zerolatency",
            "bframes=0", "ref=1", f"key-int-max={CLIP_FRAMES}", "byte-stream=true", "aud=true", "!",
            "video/x-h264,profile=constrained-baseline,stream-format=byte-stream,alignment=au", "!",
            "filesink", f"location={out}"]


# ---- conditions ----------------------------------------------------------------------
def _output(*command: str) -> str:
    try:
        return subprocess.run(command, capture_output=True, text=True, timeout=15).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def require_current_build(build_dir: Path, programs=PROGRAMS) -> None:
    """Refuse programs that this checkout's sources would not produce as they are now."""
    cache = dict(re.findall(r"^(\w+):\w+=(.*)$", cache_path(build_dir).read_text(errors="replace"), re.M))
    source = cache.get("CMAKE_HOME_DIRECTORY", "")
    if not source or Path(source).resolve() != ROOT:
        raise BuildGuardError(f"{build_dir} was built from {source or 'an unknown tree'}, not from {ROOT}")
    if cache.get("CMAKE_GENERATOR") != "Ninja":
        raise BuildGuardError(f"{build_dir} is not a Ninja build, so its age cannot be checked")
    said = _output(cache.get("CMAKE_MAKE_PROGRAM") or "ninja", "-C", str(build_dir), "-n", *programs)
    if "ninja: no work to do." not in said.splitlines():
        raise BuildGuardError(f"{build_dir} is not up to date with this checkout; run `cmake --build {build_dir} "
                              f"--target {' '.join(programs)}` first ({(said.splitlines() or ['no answer'])[-1]})")


def conditions(args: argparse.Namespace, programs=PROGRAMS) -> dict:
    """Everything §16 wants equal within a row; checked again before every cell."""
    build_type = require_optimized_build(args.build_dir)
    require_current_build(args.build_dir, programs)
    git = ("git", "-C", str(ROOT))
    libraries = _output("ldd", str(args.build_dir / "aa-dummy-display"))
    qt = re.search(r"libQt6Core\S* => (\S+)", libraries)
    return {
        "commit": args.commit or _output(*git, "rev-parse", "HEAD") or None,
        "tree_modified": bool(_output(*git, "status", "--porcelain", "--untracked-files=no")),
        "build_type": build_type,
        "binaries": {name: _sha256(args.build_dir / name) for name in programs},
        "qt": os.path.basename(os.path.realpath(qt[1])) if qt else None,
        "screen": [line.strip() for line in _output("xrandr", "--current").splitlines()
                   if " connected" in line or "*" in line],
        "dpms": next((line.strip() for line in _output("xset", "q").splitlines() if "DPMS is" in line), None),
        "graphics_env": {key: value for key, value in sorted(os.environ.items())
                         if key.startswith(("QT_", "QSG_", "__GL", "LIBGL"))},
        "hardware": _target_hardware_state(),
        "qualification_allowlist": _sha256(args.qualification_allowlist) if args.qualification_allowlist else None,
        "set": args.targets or "matrix", "seconds": args.seconds, "warmup_s": min(WARMUP_S, args.seconds),
    }


def changed(before: dict, now: dict) -> list[str]:
    return [f"{key}: {before.get(key)!r} -> {now.get(key)!r}" for key in sorted(before.keys() | now.keys())
            if before.get(key) != now.get(key)]


def contention(own: Iterable[int] = ()) -> list[str]:
    """Builds and other Android Auto processes that would share the machine with a cell."""
    skip = ancestors() | set(own)
    found = [f"build:{entry}" for entry in build_processes(skip)]
    for path in Path("/proc").glob("[0-9]*/comm"):
        try:
            name = path.read_text().strip()
        except OSError:
            continue
        if name in OTHER_AA and int(path.parent.name) not in skip:
            found.append(f"android_auto:{path.parent.name} {name}")
    return found


def wait_ready(seconds: float, limit: float, stop: StopFlag) -> list[str]:
    """Wait for a quiet machine with no package maintenance due; what is left after ``limit``.

    A trial cell only needs the first: it cannot count for the matrix anyway.
    """
    deadline = time.monotonic() + limit
    while True:
        reasons = contention()
        if seconds >= FULL_SECONDS:
            reasons += [*host.check_package_maintenance(host.local_runner)["reasons"],
                        *host.check_apt_timers(host.local_runner, seconds)["reasons"]]
        if not reasons or time.monotonic() >= deadline:
            return reasons
        print(f"waiting: {'; '.join(reasons)}", flush=True)
        if not stop.sleep(min(30.0, max(0.1, deadline - time.monotonic()))):
            return reasons


# ---- one cell's processes ------------------------------------------------------------
def _die_with_parent() -> None:
    ctypes.CDLL(None).prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG: even a killed run leaves nothing


class Processes:
    """The cell's children, stopped in reverse order whatever happens."""

    def __init__(self, ram: Path) -> None:
        self.ram = ram
        self.children: dict[str, subprocess.Popen] = {}
        # AA_* switches would change what runs; audio and the system bus are out of reach.
        self.env = {key: value for key, value in os.environ.items() if not key.startswith("AA_")} | {
            "DBUS_SESSION_BUS_ADDRESS": f"unix:path={ram}/bus",
            "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=/nonexistent",
            "PULSE_SERVER": "/nonexistent", "PIPEWIRE_REMOTE": "/nonexistent",
            "AA_DISPLAY_PACING_LOG": str(ram / "display-pacing.jsonl")}

    def start(self, name: str, command: list[str]) -> subprocess.Popen:
        with (self.ram / f"{name}.log").open("wb") as out, (self.ram / f"{name}.err").open("wb") as err:
            self.children[name] = subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=out, stderr=err, env=self.env,
                start_new_session=True, preexec_fn=_die_with_parent)
        return self.children[name]

    def stop(self, name: str) -> str:
        child = self.children.pop(name, None)
        return _terminate(child)

    def stop_all(self) -> None:
        for name in reversed(list(self.children)):
            self.stop(name)

    def pids(self) -> list[int]:
        return [child.pid for child in self.children.values()]


def ensure_clip(out: Path, cell: Cell, stop: StopFlag) -> tuple[Path, str] | None:
    """The row's one clip and its hash, or None when stopped; a rerun uses the same file."""
    path = out / "streams" / f"{cell.row}.h264"
    if not path.exists():
        path.parent.mkdir(exist_ok=True)
        partial = path.with_suffix(".partial")  # a killed run's is overwritten here
        ram = Path(tempfile.mkdtemp(prefix=f"aa-matrix-{os.getpid()}-", dir=RAM))
        processes = Processes(ram)
        try:
            encoder = processes.start("clip", clip_command(cell, partial))
            deadline = time.monotonic() + CLIP_TIMEOUT_S
            while encoder.poll() is None and time.monotonic() < deadline and stop.sleep(0.1):
                pass
            if stop:
                return None
            if encoder.poll() != 0:
                raise ClipError(f"generating {path.name} failed, exit {encoder.poll()}: "
                                + (ram / "clip.err").read_text(errors="replace").strip()[-2000:])
            partial.rename(path)
        finally:
            processes.stop_all()
            partial.unlink(missing_ok=True)
            shutil.rmtree(ram, ignore_errors=True)
    return path, _sha256(path) or ""


def records(path: Path) -> Iterator[dict]:
    """One dict per line; a line that is not a JSON object is an ``unreadable_line`` record."""
    if not path.exists():
        return
    with path.open("rb") as handle:
        for line in handle:
            try:
                value = json.loads(line)
            except ValueError:
                value = None
            yield value if isinstance(value, dict) else {"event": "unreadable_line"}


def wait_event(path: Path, kind: str, timeout: float, stop: StopFlag, alive) -> dict | None:
    deadline = time.monotonic() + timeout
    while True:
        running = alive()
        found = next((record for record in records(path) if record.get("event") == kind), None)
        if found or not running or time.monotonic() >= deadline or not stop.sleep(0.2):
            return found


CLOCKS = ("cpu", "gpu", "emc", "nvdec", "vic")


def clocks_mhz(system: Path = Path("/sys")) -> dict:
    """[now, lowest allowed, highest allowed] in MHz. Decode and draw times depend on them, and
    jetson_clocks pins the CPU, GPU and memory (EMC) until a restart. The CPU is its slowest cluster now."""
    def read(directory: Path, scale: float, name: str) -> list[float]:
        return [int((directory / name.format(part)).read_text()) / scale for part in ("cur", "min", "max")]

    clocks = {}
    engines = {"gpu": "*.gpu", "emc": "bwmgr", "nvdec": "*.nvdec", "vic": "*.vic"}
    for name, pattern in engines.items():
        for device in (system / "class/devfreq").glob(pattern):
            try:
                clocks[name] = read(device, 1e6, "{}_freq")
            except (OSError, ValueError):
                continue
    try:
        clusters = [read(policy, 1e3, "scaling_{}_freq")
                    for policy in (system / "devices/system/cpu/cpufreq").glob("policy*")]
    except (OSError, ValueError):
        clusters = []
    if clusters:
        now, floor, ceiling = zip(*clusters)
        clocks["cpu"] = [min(now), min(floor), max(ceiling)]
    return clocks


def sample(pid: int) -> dict:
    """RSS, CPU ticks per thread, clocks and temperatures of one moment."""
    threads = {}
    for task in Path(f"/proc/{pid}/task").glob("*"):
        try:
            name = (task / "comm").read_text().strip()
            fields = (task / "stat").read_text().rsplit(")", 1)[1].split()
            threads[task.name] = [name, int(fields[11]) + int(fields[12])]
        except (OSError, ValueError, IndexError):
            continue
    return {"monotonic_ns": time.monotonic_ns(), "rss_mb": _rss_mb(pid), "ticks": _cpu_ticks(pid),
            "threads": threads, "clocks_mhz": clocks_mhz(),
            "temps_c": {zone.zone: zone.temp_c for zone in _thermal_zones()}}


def device_nodes(pid: int) -> list[str]:
    nodes = set()
    for fd in Path(f"/proc/{pid}/fd").glob("*"):
        try:
            target = os.readlink(fd)
        except OSError:
            continue
        if target.startswith("/dev/") and not target.startswith(("/dev/shm", "/dev/null", "/dev/pts")):
            nodes.add(target)
    return sorted(nodes)


# ---- reading a cell --------------------------------------------------------------------
def spread(values: list[float]) -> dict | None:
    """p50, p95, p99 and max in milliseconds, of nanosecond samples."""
    if not values:
        return None
    ordered = sorted(values)
    return {"p50": pacing._percentile(ordered, .5), "p95": pacing._percentile(ordered, .95),
            "p99": pacing._percentile(ordered, .99), "max": ordered[-1] / 1e6, "samples": len(ordered)}


def tegrastats(lines: Iterable[str]) -> dict:
    """Mean and maximum of the loads (%) and VDD_IN (W) that tegrastats printed."""
    seen: dict[str, list[float]] = defaultdict(list)
    engines = {"GR3D_FREQ": "gpu_pct", "EMC_FREQ": "emc_pct"}
    for line in lines:
        for name, percent, off in re.findall(r"\b(GR3D_FREQ|EMC_FREQ|VIC(?:_FREQ)?|NVDEC\d*(?:_FREQ)?) "
                                             r"(?:(\d+)%|(off)\b)", line):
            key = engines.get(name) or ("vic_pct" if name.startswith("VIC") else "nvdec_pct")
            seen[key].append(0.0 if off else float(percent))
        power = re.search(r"\bVDD_IN (\d+)(?:mW)?/", line)
        if power:
            seen["vdd_in_w"].append(int(power[1]) / 1000)
    return {key: {"mean": sum(values) / len(values), "max": max(values), "samples": len(values)}
            for key, values in seen.items()}


def read_frames(ram: Path, cell: Cell, start_ns: int, warmup: int, seconds: int) -> tuple[dict, list[str]]:
    """The window's frames joined over the socket, decoder and presenter: metrics and gate failures."""
    first, last = warmup * cell.fps, (warmup + seconds) * cell.fps
    sent: dict[int, tuple[int, int]] = {}
    failures: list[str] = []
    source: dict = {}
    for event in records(ram / "receiver.log"):
        kind = event.get("event")
        if kind == "video_ipc_send":
            sent[event["frame"]] = (event["timestamp_ns"], event["observed_ns"])
        elif kind == "video_sent":
            source = event
        elif kind == "unreadable_line":
            failures.append("receiver_log_corrupt")
    window = [frame for frame in range(first, last) if frame in sent]

    received: dict[int, int] = {}
    decoded: dict[int, tuple[int, int]] = {}
    shown: dict[int, dict] = {}
    fate: dict[int, str] = {}
    fences: dict[int, int] = {}
    paths: Counter = Counter()
    faults: Counter = Counter()
    losses: dict[str, int] = {}
    mismatched = repeated = observations_lost = 0
    last_event = None
    for event in records(ram / "display.log"):
        kind = last_event = event.get("event")
        if kind in FAULT_EVENTS:
            faults[f"{kind}:{event.get('cause') or event.get('code') or event.get('reason') or ''}"] += 1
        elif kind == "decode_loss":  # cumulative
            losses[event["reason"]] = event["count"]
        elif kind == "gpu_access_unit_dropped":
            losses[kind] = losses.get(kind, 0) + 1
        elif kind == "unreadable_line":
            faults["display_log_corrupt"] += 1
        observations_lost += event.get("observations_lost", 0)  # since the line before
        if "video_path" in event:
            paths[str(event["video_path"])] += 1
        frame = event.get("frame")
        if kind not in ("video_ipc_receive", "video_decode_completed", "video_presented", "video_fence_seen",
                        "video_upload_disposition", "video_zero_copy_disposition"):
            continue
        stamp = event.get("scheduled_ns", event.get("timestamp_ns"))
        if frame not in sent or (stamp is not None and stamp != sent[frame][0]):
            mismatched += 1
        elif kind == "video_ipc_receive":
            received[frame] = event["observed_ns"]
        elif kind == "video_decode_completed":
            decoded[frame] = (event["submitted_ns"], event["completed_ns"])
        elif kind == "video_presented":
            repeated += frame in shown
            shown[frame] = event
        elif kind == "video_fence_seen":
            fences.setdefault(frame, event["fence_seen_ns"])
        else:
            fate.setdefault(frame, event["disposition"])
    pacing_end = None
    for event in records(ram / "display-pacing.jsonl"):
        pacing_end = event
        if event.get("event") == "video_outcome" and event["kind"] != "presented":
            fate.setdefault(event["frame"], event["kind"])

    counted = {name: sum(frame in table for frame in window)
               for name, table in (("received", received), ("decoded", decoded), ("presented", shown))}
    not_shown = Counter(fate.get(frame, "unaccounted") for frame in window if frame not in shown)
    expected = last - first
    pictures = [frame for frame in window if frame in shown and frame in decoded and frame in received]
    raster = cell.path in RASTER
    # Paint-end on the raster paths, frameSwapped on the GPU paths (§11).
    done = {frame: shown[frame]["completed_ns"] for frame in pictures}
    drawn = {} if raster else {frame: shown[frame].get("drawn_ns") for frame in pictures}
    disordered = sum(not (received[frame] <= decoded[frame][0] <= decoded[frame][1]
                          <= (done[frame] if raster else drawn[frame] or 0) <= done[frame]) for frame in pictures)
    edges = range(0, max(1, seconds // 60))
    length = min(60, seconds) * 1_000_000_000
    begin = start_ns + warmup * 1_000_000_000
    per_window = Counter((at - begin) // length for at in
                         (event["completed_ns"] for event in shown.values()) if at >= begin)
    fps = [per_window[index] * 1e9 / length for index in edges]
    metrics: dict = {
        "frames": {"expected": expected, "sent": len(window), **counted,
                   "not_presented": dict(not_shown),
                   "not_presented_pct": 100 * (expected - counted["presented"]) / expected,
                   "superseded_pct": 100 * not_shown["superseded"] / expected},
        "presented_fps_60s_min": min(fps),
        "decode_ms": spread([decoded[frame][1] - decoded[frame][0] for frame in pictures]),
        "send_after_schedule_ms": spread([sent[frame][1] - sent[frame][0] for frame in window]),
        "schedule_to_present_ms": {
            ("paint_end" if raster else "frame_swapped"): spread([done[f] - sent[f][0] for f in pictures])},
        "submit_to_queued_ms": spread([done[frame] - decoded[frame][0] for frame in pictures]),
        "source": {key: source.get(key) for key in ("units", "offered", "backpressure", "connected")},
        "display_paths": dict(paths), "decode_loss": losses, "faults": dict(faults)}
    if not raster:
        endpoints = metrics["schedule_to_present_ms"]
        endpoints["drawn"] = spread([drawn[f] - sent[f][0] for f in pictures if drawn[f]])
        endpoints["fence_seen"] = spread([fences[f] - sent[f][0] for f in pictures if f in fences])
        metrics["fence_after_draw_ms"] = spread([fences[f] - drawn[f] for f in pictures
                                                 if f in fences and drawn[f]])
        metrics["fence_unseen"] = sum(frame in shown and frame not in fences for frame in window)
        metrics["observations_lost"] = observations_lost
        for key in ("cpu_copies", "cpu_copied_bytes", "gl_uploads"):
            values = [shown[frame].get(key) for frame in pictures]
            if values and None not in values:
                metrics.setdefault("per_frame", {})[key] = {"mean": sum(values) / len(values),
                                                            "min": min(values), "max": max(values)}

    if set(paths) != {cell.path}:
        failures.append(f"wrong_path: records name {dict(paths)}, not only {cell.path}")
    failures += [f"fault: {name} x{count}" for name, count in sorted(faults.items())]
    # Losses in the warm-up are recorded only; one in the window shows below as a missing frame.
    if source.get("connected") is not True:
        failures.append(f"source: {metrics['source']}")
    if len(window) != expected or counted["received"] != expected or counted["decoded"] != expected:
        failures.append(f"frames_lost: expected {expected}, sent {len(window)}, received "
                        f"{counted['received']}, decoded {counted['decoded']}; decoder losses {losses}, "
                        f"backpressure {source.get('backpressure')}")
    if not_shown["unaccounted"] or not_shown["failed"] or not_shown["hidden"]:
        failures.append(f"disposition: {dict(not_shown)}")
    if mismatched or repeated or disordered:
        failures.append(f"identity: {mismatched} unmatched, {repeated} repeated, {disordered} out of order")
    if last_event != "telemetry_complete":
        failures.append("display_log_incomplete")
    if (pacing_end or {}) != {"event": "pacing_log_end", "dropped": 0, "io_errors": 0}:
        failures.append(f"pacing_log_incomplete: {pacing_end}")

    if metrics.get("fence_unseen") or observations_lost:
        failures.append(f"fence_telemetry_incomplete: {metrics.get('fence_unseen', 0)} presented frames without a "
                        f"fence, {observations_lost} observations lost")

    copies = metrics.get("per_frame", {})
    if cell.path == "gpu_zero_copy" and any(copies.get(key, {}).get("max") != 0 for key in
                                            ("cpu_copies", "cpu_copied_bytes", "gl_uploads")):
        failures.append(f"copies: {copies}")
    if cell.path == "gpu_upload" and not copies.get("gl_uploads", {}).get("min"):
        failures.append(f"no_upload_counted: {copies}")
    if min(fps) < FPS_SHARE * cell.fps:
        failures.append(f"presented_fps: {min(fps):.2f} in the worst window < {FPS_SHARE * cell.fps:.2f}")
    if metrics["frames"]["not_presented_pct"] > NOT_PRESENTED_PCT:
        failures.append(f"not_presented: {metrics['frames']['not_presented_pct']:.2f} % > {NOT_PRESENTED_PCT} %")

    # The pacing analyzer names the cause of each lost frame; the schedule is the slot.
    slots = ram / "receiver-pacing.jsonl"
    with slots.open("w") as out:
        for frame, (stamp, _) in sent.items():
            out.write(json.dumps({"event": "video_release", "frame": frame, "timestamp_ns": stamp,
                                  "slot_ns": stamp, "stream_epoch": 1}) + "\n")
        out.write('{"event":"pacing_log_end","dropped":0,"io_errors":0}\n')
    metrics["pacing_whole_run"] = pacing.summarize_files(slots, ram / "display-pacing.jsonl",
                                                         max_wall_seconds=120.0)
    if any(entry.startswith(("presented_fps", "not_presented")) for entry in failures):
        causes = {name: count for name, count in metrics["pacing_whole_run"].get("causes", {}).items() if count}
        failures.append(f"measured: not presented {dict(not_shown)}, "
                        f"pacing causes over the whole run {causes}, decode p99 "
                        f"{_cells_text(metrics['decode_ms'], 'p99')} ms, sent late p99 "
                        f"{_cells_text(metrics['send_after_schedule_ms'], 'p99')} ms")
    return metrics, failures


def read_host(samples: list[dict], stats: dict, seconds: int) -> tuple[dict, list[str]]:
    """CPU, memory, clocks, power and temperature of the window."""
    metrics: dict = dict(stats)
    failures: list[str] = []
    if len(samples) >= 2:
        a, b = samples[0], samples[-1]
        hz_seconds = os.sysconf("SC_CLK_TCK") * (b["monotonic_ns"] - a["monotonic_ns"]) / 1e9
        if a["ticks"] is not None and b["ticks"] is not None:
            metrics["display_cpu_pct_one_core"] = 100 * (b["ticks"] - a["ticks"]) / hz_seconds
        by_thread: Counter = Counter()
        for tid, (name, ticks) in b["threads"].items():
            by_thread[name] += ticks - a["threads"].get(tid, (name, 0))[1]
        metrics["display_cpu_pct_by_thread"] = {name: round(100 * ticks / hz_seconds, 2)
                                                for name, ticks in by_thread.most_common() if ticks}
    planned = math.ceil(seconds / SAMPLE_S) + 1
    tenth = max(1, planned // 10)
    rss = [item["rss_mb"] for item in samples]
    first, last = ([value for value in end if value] for end in (rss[:tenth], rss[-tenth:]))
    if len(rss) < planned or len(first) < tenth or len(last) < tenth:
        failures.append(f"rss_unmeasured: {len(rss)} of {planned} samples taken; {len(first)} of the first {tenth} "
                        f"and {len(last)} of the last {tenth} readable")
    else:
        before, after = sum(first) / tenth, sum(last) / tenth
        growth = 100 * (after - before) / before
        metrics["display_rss_mb"] = {"max": max(value for value in rss if value), "first_tenth": before,
                                     "last_tenth": after, "growth_pct": growth}
        if growth >= BUDGETS["rss_growth_pct_max"]:
            failures.append(f"rss_growth: {growth:.1f} % >= {BUDGETS['rss_growth_pct_max']} %")
    temps = [(temp, zone) for item in samples for zone, temp in item["temps_c"].items() if temp is not None]
    if temps:
        metrics["peak_temp_c"] = max(temps)
    clocks: dict[str, list[list[float]]] = defaultdict(list)
    for item in samples:
        for name, reading in item.get("clocks_mhz", {}).items():
            clocks[name].append(reading)
    if clocks:
        metrics["clocks_mhz"] = {}
        for name, readings in clocks.items():
            now, floor, ceiling = zip(*readings)
            metrics["clocks_mhz"][name] = {"mean": sum(now) / len(now), "min": min(now), "max": max(now),
                                           "pinned": 0 < max(ceiling) <= min(floor)}
    return metrics, failures


EXPECTED = {"display_cpu_pct_one_core": "/proc was unreadable", "display_rss_mb": "too few readable samples",
            "gpu_pct": "tegrastats printed no GPU load", "nvdec_pct": "tegrastats printed no NVDEC load",
            "vic_pct": "tegrastats printed no VIC load", "emc_pct": "tegrastats printed no EMC load",
            "vdd_in_w": "tegrastats printed no VDD_IN", "peak_temp_c": "no readable thermal zone",
            "clocks_mhz": "no readable clock",
            "per_frame": "the raster paths do not count their copies"}


def target_failures(cell: Cell, metrics: dict) -> list[str]:
    """§16's 60 fps targets; one that cannot be read is a failure of the target, by name."""
    failures = []
    for name, statistic, limit, size in TARGETS:
        if (size and size != cell.size) or (name == "fence_after_draw_ms" and cell.path in RASTER):
            continue
        value = metrics.get(name)
        value = value.get(statistic) if statistic and isinstance(value, dict) else value
        label = f"{name}{' ' + statistic if statistic else ''}"
        if value is None:
            failures.append(f"target {label}: unreadable")
        elif value > limit:
            failures.append(f"target {label}: {value:.2f} > {limit}")
    return failures


# ---- running a cell ----------------------------------------------------------------------
def display_command(args: argparse.Namespace, cell: Cell) -> list[str]:
    command = [str(args.build_dir / "aa-dummy-display"), f"--video-path={cell.path}",
               "--video-profiles", cell.profile]
    if args.qualification_allowlist and cell.path == "gpu_zero_copy":
        command.append(f"--gpu-qualification-allowlist={args.qualification_allowlist}")
    return command


def outcome(kind: str, reasons: list[str], final: bool = True, **more) -> dict:
    return {"outcome": kind, "final": final, "reasons": reasons, **more}


def check_path(command: list[str], processes: Processes) -> dict | None:
    """The display's own admission check; None when the path can run."""
    try:
        check = subprocess.run([*command, "--check-pipeline"], stdin=subprocess.DEVNULL, capture_output=True,
                               text=True, env=processes.env, timeout=60, preexec_fn=_die_with_parent)
    except subprocess.TimeoutExpired:
        return outcome("FAIL", ["check_pipeline: no answer in 60 s"])
    if check.returncode == 0:
        return None
    evidence = {"command": command, "exit": check.returncode, "stderr": check.stderr.strip()[-2000:]}
    said = next((line for line in check.stderr.splitlines() if line.strip()), "no message")
    if check.returncode != 2:
        return outcome("FAIL", [f"check_pipeline: exit {check.returncode}: {said}"], evidence=evidence)
    refused = said.startswith(REFUSALS) and "not_built" not in said
    return outcome("BLOCKED", [said if refused else f"setup: {said}"], refused, evidence=evidence)


def run_cell(args: argparse.Namespace, cell: Cell, clip: Path, stop: StopFlag) -> dict | None:
    """One cell's outcome; None when the run was stopped."""
    warmup, seconds = min(WARMUP_S, args.seconds), args.seconds
    ram = Path(tempfile.mkdtemp(prefix=f"aa-matrix-{os.getpid()}-", dir=RAM))
    processes = Processes(ram)
    try:
        command = display_command(args, cell)
        refusal = check_path(command, processes)
        if refusal or stop:
            return None if stop else refusal
        waited = wait_ready(warmup + seconds, args.max_wait, stop)
        if stop:
            return None
        if waited:
            return outcome("BLOCKED", [f"interference: {reason}" for reason in waited], False)
        (ram / "bus.conf").write_text(BUS_CONFIG.format(path=ram / "bus"))
        processes.start("bus", ["dbus-daemon", f"--config-file={ram}/bus.conf", "--nofork"])
        while not (ram / "bus").exists() and processes.children["bus"].poll() is None and stop.sleep(0.05):
            pass
        receiver = processes.start("receiver", [
            str(args.build_dir / "aa-test-receiver"), "--video-socket", f"{ram}/video.sock",
            "--input-socket", f"{ram}/input.sock", "--fixture", str(clip), "--pace", cell.profile,
            "--duration-ms", str((warmup + seconds + TAIL_S) * 1000)])
        log = ram / "receiver.log"
        if not wait_event(log, "ready", START_TIMEOUT_S, stop, lambda: receiver.poll() is None):
            return None if stop else outcome("BLOCKED", ["setup: aa-test-receiver did not start"], False,
                                             evidence=(ram / "receiver.log").read_text()[-2000:])
        display = processes.start("display", [
            *command, "--test-only-autostart", "--video-socket", f"{ram}/video.sock",
            "--input-socket", f"{ram}/input.sock"])
        started = wait_event(log, "pace_started", START_TIMEOUT_S, stop, lambda: display.poll() is None)
        samples: list[dict] = []
        interference: list[str] = []
        nodes: list[str] = []
        failures: list[str] = []
        if started:
            begin = started["start_ns"] + warmup * 1_000_000_000
            end = begin + seconds * 1_000_000_000
            due = begin
            while not stop and display.poll() is None and receiver.poll() is None:
                now = time.monotonic_ns()
                if now >= due:  # the first sample opens the window, the last one closes it
                    if due == begin and shutil.which("tegrastats"):
                        processes.start("tegrastats", ["tegrastats", "--interval", "1000"])
                    samples.append(sample(display.pid))
                    interference += contention(processes.pids())
                    if due >= end:
                        break
                    due = min(end, due + int(SAMPLE_S * 1e9))
                stop.sleep(min(0.5, max(0.0, (due - time.monotonic_ns()) / 1e9)))
            nodes = device_nodes(display.pid)
            processes.stop("tegrastats")
            wait_event(log, "video_sent", TAIL_S + 10, stop, lambda: display.poll() is None)
            stop.sleep(0.5)  # the last pictures drain
        else:
            failures.append("projection_not_started")
        if stop:
            return None
        if display.poll() is not None:
            failures.append(f"display_exited: {display.returncode}")
        elif (ended := processes.stop("display")) != "clean" or display.returncode != 0:
            failures.append(f"display_teardown: {ended}, exit {display.returncode}")
        processes.stop_all()

        errors = (ram / "display.err").read_text(errors="replace").strip()
        if not started:
            faults = [json.dumps(event) for event in records(ram / "display.log") if event["event"] in FAULT_EVENTS]
            return outcome("FAIL", [*failures, *faults[:5]], evidence=errors[-2000:])
        metrics, frame_failures = read_frames(ram, cell, started["start_ns"], warmup, seconds)
        stats = ram / "tegrastats.log"
        usage, host_failures = read_host(
            samples, tegrastats(stats.read_text(errors="replace").splitlines()) if stats.exists() else {},
            seconds)
        metrics |= usage
        failures += frame_failures + host_failures
        if cell.targets:
            failures += target_failures(cell, metrics)
        unreadable = {name: why for name, why in EXPECTED.items() if name not in metrics}
        with (ram / "samples.jsonl").open("w") as out:
            out.writelines(json.dumps(item) + "\n" for item in samples)
        result = outcome("FAIL" if failures else "PASS", failures, metrics=metrics, unreadable=unreadable,
                         device_nodes=nodes, display_stderr=errors[-2000:])
        if interference:
            result |= {"measured_outcome": result["outcome"], "outcome": "BLOCKED", "final": False,
                       "reasons": [*(f"interference: {entry}" for entry in sorted(set(interference))[:5]),
                                   *failures]}
        return result
    finally:
        processes.stop_all()
        archive(ram, args.out / "logs" / cell.name)
        shutil.rmtree(ram, ignore_errors=True)


def archive(ram: Path, to: Path) -> None:
    shutil.rmtree(to, ignore_errors=True)
    to.mkdir(parents=True)
    for path in sorted(ram.glob("*")):
        if path.suffix in (".log", ".err", ".jsonl") and path.stat().st_size:
            with path.open("rb") as raw, gzip.open(to / f"{path.name}.gz", "wb", compresslevel=3) as out:
                shutil.copyfileobj(raw, out, 1 << 20)


def remove_leftovers() -> None:
    """RAM directories of runs that were killed before they could clean up."""
    for path in RAM.glob("aa-matrix-*"):
        pid = path.name.split("-")[2]
        if path.stat().st_uid == os.getuid() and pid.isdigit() and not Path(f"/proc/{pid}").exists():
            shutil.rmtree(path, ignore_errors=True)


# ---- results --------------------------------------------------------------------------------
def write_json(path: Path, value: dict) -> None:
    partial = path.with_suffix(".partial")
    partial.write_text(json.dumps(value, indent=2) + "\n")
    partial.replace(path)


def load_result(out: Path, cell: Cell) -> dict | None:
    try:
        value = json.loads((out / "cells" / f"{cell.name}.json").read_text())
    except (OSError, ValueError):
        return None
    return value if isinstance(value, dict) and value.get("schema") == SCHEMA else None


def load_results(out: Path, cells: list[Cell]) -> dict[str, dict]:
    return {cell.name: result for cell in cells if (result := load_result(out, cell))}


def is_opening(cell: Cell) -> bool:
    return not cell.targets and cell.name == f"{cell.row}-software"


def out_of_order(cell: Cell, cells: list[Cell], results: dict[str, dict]) -> str | None:
    """Why ``cell`` must run again: its row's software baselines did not run first and last around it."""
    if cell.name not in results or is_opening(cell):
        return None
    peers = [peer for peer in cells if peer.row == cell.row and peer.name in results]
    started = {peer.name: results[peer.name].get("started", 0) for peer in peers}
    if any(is_opening(peer) and started[peer.name] > started[cell.name] for peer in peers):
        return "ran before the first software cell of its row"
    if cell.name.endswith("-again") and max(started.values()) > started[cell.name]:
        return "not the last cell run in its row"
    return None


def summarize(cells: list[Cell], results: dict[str, dict], terms: dict) -> dict:
    """What the whole set amounts to, and why it is not complete."""
    gaps = [f"{cell.name}: {'not run' if cell.name not in results else 'not final'}" for cell in cells
            if not results.get(cell.name, {}).get("final")]
    disorder = {cell: why for cell in cells if (why := out_of_order(cell, cells, results))}
    gaps += [f"{cell.name}: {why}" for cell, why in disorder.items()]
    if terms["seconds"] != FULL_SECONDS:
        gaps.append(f"trial: cells ran {terms['seconds']} s, not {FULL_SECONDS} s")
    if "tegra" not in (terms["hardware"]["kernel_release"] or "") and not terms["hardware"]["l4t_release"]:
        gaps.append("not measured on a Jetson")
    if not terms["commit"] or terms["tree_modified"]:
        gaps.append("the build's commit is unknown or its tree was modified")
    summary = {"schema": SCHEMA, "set": terms["set"], "complete": not gaps, "gaps": gaps,
               "outcomes": {cell.name: results.get(cell.name, {}).get("outcome", "not run") for cell in cells}}
    if terms["set"] in ("matrix", "live"):
        drift = {}
        for size in dict.fromkeys(cell.row for cell in cells):
            first, last = (results.get(f"{size}-software{tail}", {}).get("metrics") for tail in ("", "-again"))
            if first and last and size not in {cell.row for cell in disorder}:
                drift[size] = {name: [value(first), value(last)] for name, value in DRIFT.items()}
        summary["software_first_and_last"] = drift
    else:
        for size in ("1080p60", "1440p60"):
            shares = sorted(result["metrics"]["frames"]["superseded_pct"] for name, result in results.items()
                            if name.startswith(size) and "metrics" in result)
            if len(shares) == TARGET_RUNS:
                median = shares[TARGET_RUNS // 2]
                summary[f"{size}_superseded_pct_median"] = median
                if median > SUPERSEDED_MEDIAN_PCT:
                    summary.setdefault("target_misses", []).append(
                        f"{size}: superseded median {median:.2f} % > {SUPERSEDED_MEDIAN_PCT} %")
    return summary


DRIFT = {"display_cpu_pct_one_core": lambda m: m.get("display_cpu_pct_one_core"),
         "decode_p50_ms": lambda m: (m.get("decode_ms") or {}).get("p50"),
         "vdd_in_w": lambda m: (m.get("vdd_in_w") or {}).get("mean")}


def _cells_text(value: object, *keys: str, digits: int = 1) -> str:
    values = [value.get(key) for key in keys] if isinstance(value, dict) else [value]
    return " / ".join("unreadable" if item is None else f"{item:.{digits}f}" for item in values)


def table(cells: list[Cell], results: dict[str, dict], terms: dict, summary: dict) -> str:
    live = terms["set"] == "live"
    label = "Wired live" if live else "Synthetic"
    lines = [f"# {label} video matrix ({terms['set']})", ""]
    if not summary["complete"]:
        lines += ["**Incomplete. This is not the full set:** " + "; ".join(summary["gaps"]) + ".", ""]
    hardware = terms["hardware"]
    timing = ("s of active projection after the drive and quiet period" if live else
              f"s after {terms['warmup_s']} s warm-up")
    lines += [f"Commit {terms['commit']}, {hardware['model'] or hardware['machine']}, "
              f"power mode {(hardware['power_mode'] or 'unreadable').replace(chr(10), ' ')}, {terms['qt']}, "
              f"{terms['seconds']} {timing}.", "",
              "| Cell | Outcome | Received / presented / not presented | Worst 60 s fps | Decode p50 / p95 / max ms "
              "| Schedule to drawn p50 / p99 / max ms | Schedule to painted or swapped p50 / p99 / max ms "
              "| Display CPU % of a core | RSS max MB | Copies / bytes / uploads per frame "
              "| GPU / NVDEC / VIC / EMC % | CPU / GPU / EMC / NVDEC / VIC MHz | VDD_IN W | Peak °C |", "|" + "---|" * 14]
    notes = []
    for cell in cells:
        result = results.get(cell.name)
        if result is None:
            lines.append(f"| {cell.name} | not run |" + " |" * 12)
            continue
        title = result["outcome"] + ("" if result["final"] else " (not final)")
        notes += [f"- **{cell.name}: {title}.** " + "; ".join(result["reasons"])] if result["reasons"] else []
        metrics = result.get("metrics")
        if not metrics:
            lines.append(f"| {cell.name} | {title} |" + " |" * 12)
            continue
        frames, ends = metrics["frames"], metrics["schedule_to_present_ms"]
        copies = metrics.get("per_frame")
        loads = [_cells_text(metrics.get(name), "mean") if metrics.get(name) else "unreadable"
                 for name in ("gpu_pct", "nvdec_pct", "vic_pct", "emc_pct")]
        clocks = [f"{clock['mean']:.0f}{' (pinned)' if clock['pinned'] else ''}" if clock else "unreadable"
                  for clock in ((metrics.get("clocks_mhz") or {}).get(name) for name in CLOCKS)]
        lines.append("| " + " | ".join([
            cell.name, title,
            f"{frames['received']} / {frames['presented']} / {sum(frames['not_presented'].values())}",
            f"{metrics['presented_fps_60s_min']:.2f}", _cells_text(metrics["decode_ms"], "p50", "p95", "max"),
            "raster" if cell.path in RASTER else _cells_text(ends.get("drawn"), "p50", "p99", "max"),
            _cells_text(ends.get("paint_end") or ends.get("frame_swapped"), "p50", "p99", "max"),
            _cells_text(metrics.get("display_cpu_pct_one_core")), _cells_text(metrics.get("display_rss_mb"), "max"),
            " / ".join(f"{copies[key]['mean']:.0f}" for key in ("cpu_copies", "cpu_copied_bytes", "gl_uploads"))
            if copies else "unreadable", " / ".join(loads), " / ".join(clocks),
            _cells_text(metrics.get("vdd_in_w"), "mean", digits=2),
            _cells_text((metrics.get("peak_temp_c") or [None])[0])]) + " |")
    lines += ["", "## Reasons", "", *notes] if notes else []
    if summary.get("software_first_and_last"):
        lines += ["", "## Drift: software first and last", ""]
        lines += [f"- {row}: " + ", ".join(f"{name} {_cells_text(first, digits=2)} to {_cells_text(last, digits=2)}"
                                           for name, (first, last) in values.items())
                  for row, values in summary["software_first_and_last"].items()]
    lines += [f"- {miss}" for miss in summary.get("target_misses", [])]
    lines += ["", "Raster paths end at the paint, GPU paths at frameSwapped; scanout is unmeasured. Pixels and "
              "driver-level copies are not checked by this tool."]
    return "\n".join(lines) + "\n"


def report(args: argparse.Namespace, cells: list[Cell], terms: dict) -> dict:
    results = load_results(args.out, cells)
    summary = summarize(cells, results, terms)
    write_json(args.out / "summary.json", summary)
    (args.out / "table.md").write_text(table(cells, results, terms, summary))
    return summary


def parse(argv: list[str]) -> tuple[argparse.Namespace, list[Cell], list[Cell]]:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", type=Path, required=True, help="optimized build with both programs")
    parser.add_argument("--out", type=Path, required=True, help="results; an earlier run's directory resumes it")
    parser.add_argument("--targets", choices=PATHS, metavar="PATH",
                        help="run §16's 1080p60 and 1440p60 targets for this path instead of the matrix")
    parser.add_argument("--cells", help="comma-separated cell names; --list prints them")
    parser.add_argument("--seconds", type=int, default=FULL_SECONDS, help="shorter window, for a trial")
    parser.add_argument("--qualification-allowlist", type=Path,
                        help="provisional layout entries for gpu_zero_copy; recorded with the run")
    parser.add_argument("--commit", help="the build's commit, when this tree is not a git checkout")
    parser.add_argument("--max-wait", type=float, default=7200,
                        help="longest wait, in seconds, for builds and package maintenance before a cell")
    parser.add_argument("--list", action="store_true", help="print the cells and stop")
    args = parser.parse_args(argv)
    cells = cell_set(args.targets)
    names = args.cells.split(",") if args.cells else [cell.name for cell in cells]
    unknown = sorted(set(names) - {cell.name for cell in cells})
    if unknown:
        parser.error(f"unknown cells: {', '.join(unknown)}")
    if not 1 <= args.seconds <= 86400 - WARMUP_S - TAIL_S:
        parser.error("--seconds is out of range")
    args.build_dir, args.out = args.build_dir.resolve(), args.out.expanduser().resolve()
    return args, cells, [cell for cell in cells if cell.name in names]


def main(argv: list[str]) -> int:
    args, cells, chosen = parse(argv)
    if args.list:
        print("\n".join(cell.name for cell in cells))
        return 0
    if not os.environ.get("DISPLAY"):
        print("usage error: DISPLAY is not set; run it in the desktop session", file=sys.stderr)
        return 2
    try:
        terms = conditions(args)
    except BuildGuardError as error:
        print(f"usage error: {error}", file=sys.stderr)
        return 2
    if args.seconds >= FULL_SECONDS and terms["dpms"] == "DPMS is Enabled":
        print("usage error: the screen would switch off during the run; `xset s off -dpms` first", file=sys.stderr)
        return 2
    longest = max(cell.fps for cell in chosen) * (args.seconds + WARMUP_S + TAIL_S) * RAM_BYTES_PER_FRAME
    if shutil.disk_usage(RAM).free < longest:
        print(f"usage error: {RAM} needs {longest >> 20} MiB free for a cell's logs", file=sys.stderr)
        return 2
    (args.out / "cells").mkdir(parents=True, exist_ok=True)
    manifest = args.out / "run.json"
    if manifest.exists():
        if difference := changed(json.loads(manifest.read_text()), terms):
            print("usage error: this run started under other conditions; use a new --out\n  "
                  + "\n  ".join(difference), file=sys.stderr)
            return 2
    else:
        write_json(manifest, terms)
    remove_leftovers()
    stop = StopFlag()
    previous = {number: signal.signal(number, stop) for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)}
    unopened = set()  # rows whose first software cell did not finish: their other cells would run out of order
    try:
        for cell in chosen:
            if cell.row in unopened:
                print(f"{cell.name}: skipped, {cell.row}-software is not final", flush=True)
                continue
            results = load_results(args.out, cells)
            done = results.get(cell.name)
            if done and done["final"] and not out_of_order(cell, cells, results):
                print(f"{cell.name}: {done['outcome']} (already done)", flush=True)
                continue
            if difference := changed(terms, conditions(args)):
                print("stopped: conditions changed\n  " + "\n  ".join(difference), file=sys.stderr)
                return 2
            made = ensure_clip(args.out, cell, stop)
            if made is None:
                break
            clip, digest = made
            known = {results[peer.name]["stream_sha256"] for peer in cells
                     if peer.row == cell.row and peer.name in results}
            if known - {digest}:
                print(f"stopped: {clip} is not the stream the row's other cells used", file=sys.stderr)
                return 2
            print(f"{cell.name}: START {time.ctime()}", flush=True)
            began = time.time()
            result = run_cell(args, cell, clip, stop)
            if result is None or stop:
                break
            result = {"schema": SCHEMA, "cell": cell.name, "path": cell.path, "profile": cell.profile,
                      "seconds": args.seconds, "full_length": args.seconds == FULL_SECONDS,
                      "started": began, "ended": time.time(), "stream_sha256": digest, **result}
            write_json(args.out / "cells" / f"{cell.name}.json", result)
            report(args, cells, terms)
            if is_opening(cell) and not result["final"]:
                unopened.add(cell.row)
            print(f"{cell.name}: {result['outcome']}{'' if result['final'] else ' (not final)'} "
                  + "; ".join(result["reasons"]), flush=True)
    except (BuildGuardError, ClipError) as error:
        print(f"stopped: {error}", file=sys.stderr)
        return 2
    finally:
        for number, handler in previous.items():
            signal.signal(number, handler)
    summary = report(args, cells, terms)
    print(f"{args.out / 'table.md'}: {'complete' if summary['complete'] else 'INCOMPLETE'}", flush=True)
    if stop:
        return 128 + stop.signum
    if "FAIL" in summary["outcomes"].values() or summary.get("target_misses"):
        return 1
    return 0 if summary["complete"] else 3


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
