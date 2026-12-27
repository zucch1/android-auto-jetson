#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Wired live video comparison on the Jetson. See tools/perf/README.md."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from contextlib import contextmanager
from pathlib import Path

import aa_synthetic_matrix as matrix
import aa_video_setup as setups
from aa_soak_chain import STOP_GRACE_S, StopFlag, builds

SCHEMA = "aa-live-matrix/1"
PROGRAMS = ("aa-dummy-display", "aa-wired-receiver")
SECONDS = matrix.FULL_SECONDS
DRIVE_SECONDS = 600
DEFAULT_QUIET_SECONDS = 30.0
IDLE = 30
CELL_OVERHEAD_S = 180
CLEANUP_TIMEOUT_S = STOP_GRACE_S + 30.0
WAIT_READY_LIMIT_S = 7200.0
MIN_PRESENTED_SHARE = 0.95
MAX_NOT_PRESENTED_PCT = matrix.NOT_PRESENTED_PCT
MAX_LATE_FRAME_PCT = 1.5
USB_DEVICES = Path("/sys/bus/usb/devices")
NS = 10**9
CELLS = [matrix.Cell(f"{row}-{path}{tail}", row[:-2], int(row[-2:]), path)
         for row in setups.LIVE_PROFILES
         for path, tail in [*((path, "") for path in matrix.PATHS), ("software", "-again")]]
RUNNABLE = [cell for cell in CELLS if cell.path != "gpu_blit"]


def max_gap_ms(cell: matrix.Cell) -> float:
    return max(250.0, 5.0 * 1000.0 / cell.fps)


def _display_env_vars(display_env: str) -> dict[str, str]:
    parts = display_env.split(",", 1)
    env = {"DISPLAY": parts[0]}
    if len(parts) == 2 and parts[1]:
        env["XAUTHORITY"] = parts[1]
    return env


def _output_env(env: dict[str, str], *command: str) -> str:
    try:
        return subprocess.run(command, capture_output=True, text=True, timeout=15, env=env).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def _screen_blanking_enabled(xset_output: str) -> bool:
    match = re.search(r"Screen Saver:.*?\btimeout:\s*(\d+)", xset_output, re.S)
    return bool(match and int(match[1]) > 0)


def _tool_version(package: str, fallback_cmd: tuple[str, ...]) -> str | None:
    dpkg = matrix._output("dpkg-query", "-W", "-f=${Version}", package)
    if dpkg:
        return dpkg
    out = matrix._output(*fallback_cmd)
    return out.splitlines()[0].strip() if out else None


def conditions(args):
    terms = matrix.conditions(args, PROGRAMS)
    x_env = {**os.environ, **_display_env_vars(args.display_env)}
    xrandr = _output_env(x_env, "xrandr", "--current")
    xset = _output_env(x_env, "xset", "q")
    terms["screen"] = [line.strip() for line in xrandr.splitlines() if " connected" in line or "*" in line]
    terms["dpms"] = next((line.strip() for line in xset.splitlines() if "DPMS is" in line), None)
    terms["screen_blanking"] = _screen_blanking_enabled(xset)
    terms["gstreamer"] = _tool_version("gstreamer1.0-tools", ("gst-launch-1.0", "--version"))
    terms["pipewire"] = _tool_version("pipewire", ("pipewire", "--version"))
    # Keep phone and media identifiers out of the shareable report.
    terms.update(warmup_s=DRIVE_SECONDS, workload=hashlib.sha256(json.dumps(
        [args.phone_serial, args.port, args.media_uri, args.media_component, args.media_type,
         getattr(args, "geo_uri", None), args.display_env, args.store]).encode()).hexdigest())
    return terms


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _source_digest(terms: dict) -> str:
    hasher = hashlib.sha256()
    hasher.update(str(terms.get("commit") or "").encode())
    hasher.update(b"\0")
    try:
        diff = subprocess.run(["git", "-C", str(matrix.ROOT), "diff", "HEAD"],
                              capture_output=True, timeout=15, check=False)
        if diff.returncode == 0:
            hasher.update(diff.stdout)
        else:
            hasher.update(str(bool(terms.get("tree_modified"))).encode())
    except (OSError, subprocess.SubprocessError):
        hasher.update(str(bool(terms.get("tree_modified"))).encode())
    return hasher.hexdigest()


def _launched_definitions(terms: dict) -> list[dict[str, str]]:
    """Record the actual binaries the harness launches directly (no systemd units)."""
    binaries = terms.get("binaries") or {}
    defs = [{"name": name, "digest": digest} for name, digest in sorted(binaries.items()) if digest]
    if not defs:
        launcher = matrix.ROOT / "tools/perf/aa-projection-perf.sh"
        defs.append({"name": launcher.name, "digest": _sha256_bytes(launcher.read_bytes())})
    return defs


def provenance(terms: dict, cell: matrix.Cell) -> dict:
    """Build a live provenance document accepted by aa_perf_report.py."""
    setup = setups.SETUPS[f"{cell.row}-{cell.path}"]
    source_digest = _source_digest(terms)
    build_artifact_digest = _sha256_bytes(json.dumps(terms.get("binaries") or {}, sort_keys=True).encode())
    configuration_digest = _sha256_bytes(json.dumps({
        "cell": cell.name, "setup": setup.name, "receiver_flags": setup.receiver_flags,
        "display_flags": setup.display_flags, "build_type": terms.get("build_type"),
        "qt": terms.get("qt"), "graphics_env": terms.get("graphics_env"),
        "workload": terms.get("workload"),
    }, sort_keys=True).encode())
    hardware = terms.get("hardware") or {}
    deps = {
        "python": platform.python_version(),
        "build_type": str(terms.get("build_type") or "unknown"),
    }
    if terms.get("qt"):
        deps["qt6"] = str(terms["qt"])
    if terms.get("gstreamer"):
        deps["gstreamer"] = str(terms["gstreamer"])
    if terms.get("pipewire"):
        deps["pipewire"] = str(terms["pipewire"])
    if hardware.get("kernel_release"):
        deps["kernel"] = str(hardware["kernel_release"])
    if terms.get("commit"):
        deps["source_commit"] = str(terms["commit"])
    return {
        "source_digest": source_digest,
        "build_artifact_digest": build_artifact_digest,
        "configuration_digest": configuration_digest,
        "service_definitions": _launched_definitions(terms),
        "dependency_versions": deps,
        "target_hardware_state": dict(hardware),
        "package_digest": None,
        "equivalence_status": "provisional",
    }


def check_ssh(host: str) -> None:
    """Verify SSH reachability plus HU_KEY_PATH and PULSE_SINK without printing secrets."""
    probe = (
        'if [ -z "${HU_KEY_PATH:-}" ] || [ ! -r "${HU_KEY_PATH}" ]; then '
        'echo "HU_KEY_PATH unset or unreadable in remote ssh session" >&2; exit 11; fi; '
        'if [ -z "${PULSE_SINK:-}" ]; then '
        'echo "PULSE_SINK unset in remote ssh session (audio would route to desktop output)" >&2; exit 12; fi'
    )
    try:
        done = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", host, probe],
            capture_output=True, text=True, timeout=15, check=False)
    except (OSError, subprocess.SubprocessError) as error:
        raise ValueError(f"ssh to {host} failed: {error}") from None
    if done.returncode != 0:
        detail = (done.stderr or done.stdout or f"exit {done.returncode}").strip()
        raise ValueError(f"ssh preflight on {host} failed: {detail}")


def check_usb_port(port: str, usb_root: Path = USB_DEVICES) -> None:
    if not (usb_root / port).is_dir():
        raise ValueError(f"USB port {port} not found under {usb_root}; pass --port (e.g. 1-2.3)")


def frames(logs, cell, begin, end):
    """Follow each ingress frame to its final disposition, including the drain."""
    source_times = {e["frame"]: e["observed_ns"] for e in matrix.records(logs / "receiver.log")
                    if e.get("event") == "video_ingress" and begin <= e["observed_ns"] < end}
    source = set(source_times)
    received, decoded, presented, fences = set(), {}, {}, {}
    for e in matrix.records(logs / "display.log"):
        key = e.get("frame")
        if key not in source:
            continue
        kind = e.get("event")
        if kind == "video_ipc_receive":
            received.add(key)
        elif kind == "video_decode_completed":
            decoded[key] = e["completed_ns"] - e["submitted_ns"]
        elif kind == "video_presented":
            if e.get("video_path") != cell.path:
                raise ValueError("unexpected presentation path")
            presented.setdefault(key, e)
        elif kind == "video_fence_seen" and e.get("fence_seen_ns") is not None:
            fences.setdefault(key, e["fence_seen_ns"])
    if not source or not received or not decoded or not presented:
        raise ValueError("missing ingress, decode or presentation evidence")
    pictures = list(presented.values())
    times = sorted(e["completed_ns"] for e in pictures)
    buckets = Counter((t - begin) // (60 * NS) for t in times)
    arrived_buckets = Counter((t - begin) // (60 * NS) for t in source_times.values())
    presented_by_arrival = Counter((source_times[e["frame"]] - begin) // (60 * NS) for e in pictures)
    window_shares = [presented_by_arrival[i] / arrived_buckets[i]
                     for i in range(SECONDS // 60) if arrived_buckets[i] > 0]
    presented_share_min = min(window_shares) if window_shares else 0.0
    raster = cell.path in matrix.RASTER
    ends = {"paint_end" if raster else "frame_swapped":
            matrix.spread([e["completed_ns"] - e["scheduled_ns"] for e in pictures])}
    not_presented_pct = 100.0 * (len(source) - len(pictures)) / len(source)
    longest_gap = max((b - a for a, b in zip(times, times[1:])), default=0) / 1e6
    fps_min = min(buckets[i] / 60 for i in range(SECONDS // 60))
    flags = []
    if not_presented_pct > MAX_NOT_PRESENTED_PCT:
        flags.append(f"not_presented={not_presented_pct:.2f}% > {MAX_NOT_PRESENTED_PCT}%")
    gap_limit = max_gap_ms(cell)
    if longest_gap > gap_limit:
        flags.append(f"longest_gap_ms={longest_gap:.1f} > {gap_limit:.1f}")
    if presented_share_min < MIN_PRESENTED_SHARE:
        flags.append(f"presented_share_60s_min={presented_share_min * 100:.1f}% < {MIN_PRESENTED_SHARE * 100:.1f}%")
    result = {
        "frames": {"received": len(source), "ipc_received": len(received), "decoded": len(decoded),
                   "presented": len(pictures), "not_presented_pct": not_presented_pct,
                   "not_presented": {
                       "before_display": len(source - received - presented.keys()),
                       "before_decode": len(received - decoded.keys() - presented.keys()),
                       "after_decode": len(received & decoded.keys() - presented.keys())}},
        "source_fps": len(source) * NS / (end - begin),
        "longest_gap_ms": longest_gap,
        "presented_fps_60s_min": fps_min,
        "presented_share_60s_min": presented_share_min,
        "decode_ms": matrix.spread(list(decoded.values())), "schedule_to_present_ms": ends,
        "flags": flags}
    if not raster:
        ends["drawn"] = matrix.spread([e["drawn_ns"] - e["scheduled_ns"] for e in pictures])
        fence_deltas = [fences[e["frame"]] - e["scheduled_ns"] for e in pictures if e["frame"] in fences]
        fence_unseen = len(pictures) - len(fence_deltas)
        result["fence_unseen"] = fence_unseen
        if fence_deltas:
            ends["fence_seen"] = matrix.spread(fence_deltas)
        if fence_unseen:
            flags.append(f"fences_missing={fence_unseen}/{len(pictures)}")
        result["per_frame"] = {}
        for name in ("cpu_copies", "cpu_copied_bytes", "gl_uploads"):
            values = [e[name] for e in pictures]
            result["per_frame"][name] = {"mean": sum(values) / len(values), "max": max(values)}
        if cell.path == "gpu_zero_copy" and any(
                result["per_frame"][name]["max"] != 0
                for name in ("cpu_copies", "cpu_copied_bytes", "gl_uploads")):
            flags.append("zero_copy_violation: non-zero copies or uploads")
        if cell.path == "gpu_upload" and result["per_frame"]["gl_uploads"]["max"] == 0:
            flags.append("no_gl_upload_counted")
    return result


@contextmanager
def power():
    """Timestamp each tegrastats sample on the collector's monotonic clock."""
    lines = []
    if not shutil.which("tegrastats"):
        yield lines
        return
    process = subprocess.Popen(["tegrastats", "--interval", "1000"], stdout=subprocess.PIPE,
                               text=True, start_new_session=True)

    def read():
        for line in process.stdout:
            lines.append((time.monotonic_ns(), line))

    reader = threading.Thread(target=read)
    reader.start()
    try:
        yield lines
    finally:
        matrix._terminate(process)
        reader.join()
        process.stdout.close()


def idle(stop):
    with power() as lines:
        stop.sleep(IDLE)
    return matrix.tegrastats(line for _, line in lines).get("vdd_in_w")


def display_sample(binary):
    pids = []
    for exe in Path("/proc").glob("[0-9]*/exe"):
        try:
            if exe.samefile(binary):
                pids.append(int(exe.parent.name))
        except OSError:
            continue
    if len(pids) == 1:
        sample = matrix.sample(pids[0])
        # Linux truncates comm and several workers may have the same name.
        for tid, thread in sample["threads"].items():
            thread[0] += f" ({tid})"
        return dict(sample, pid=pids[0])
    return None


def host(samples, lines, begin, end):
    active = [s for s in samples if begin <= s["monotonic_ns"] < end]
    stats = matrix.tegrastats(line for stamp, line in lines if begin <= stamp < end)
    if len({s["pid"] for s in active}) != 1 or len(active) < 2:
        raise ValueError("display process missing or changed")
    stamps = [begin, *(s["monotonic_ns"] for s in active), end]
    if max(b - a for a, b in zip(stamps, stamps[1:])) > 2 * matrix.SAMPLE_S * NS:
        raise ValueError("gap in display sampling")
    # Sampled inside both bounds. The synthetic sampler also samples the end.
    metrics, _ = matrix.read_host(active, stats, (len(active) - 1) * matrix.SAMPLE_S)
    if not all(metrics.get(key) is not None for key in ("display_rss_mb", "display_cpu_pct_one_core",
                                                         "display_cpu_pct_by_thread", "peak_temp_c")):
        raise ValueError("display or temperature sample missing")
    return metrics


def launch(command, directory, stop, observe):
    killed = False
    with (directory / (command[2].split("/")[-1] + ".log")).open("w") as log:
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            while process.poll() is None and not stop:
                observe()
                stop.sleep(matrix.SAMPLE_S)
        finally:
            if process.poll() is None:
                process.terminate()  # let the harness restore the phone and reap its own children
                try:
                    process.wait(timeout=CLEANUP_TIMEOUT_S)
                except subprocess.TimeoutExpired:
                    killed = True
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
    return process.returncode, killed


def commands(args, cell, directory, provenance_path: Path | None = None, drive_dir: Path | None = None):
    common = ["--video-setup", f"{cell.row}-{cell.path}", "--port", args.port,
              "--build-dir", str(args.build_dir), "--display", str(args.build_dir / PROGRAMS[0]),
              "--receiver", str(args.build_dir / PROGRAMS[1]), "--store", args.store,
              "--media-uri", args.media_uri, "--media-component", args.media_component,
              "--display-env", args.display_env]
    if args.media_type:
        common += ["--media-type", args.media_type]
    if getattr(args, "geo_uri", None):
        common += ["--geo-uri", args.geo_uri]
    tools = matrix.ROOT / "tools"
    drive_out = drive_dir or (directory / "drive")
    # aa_drive_smoke.py check rejects an instrumented drive smoke (drive_smoke_instrumented),
    # so --video-pacing belongs only on the 1800 s comparison stage.
    drive = [sys.executable, "-B", str(tools / "wired-qa/aa_drive_smoke.py"), "run",
             "--serial", args.phone_serial, "--out", str(drive_out), *common]
    prov = provenance_path or (directory / "provenance.json")
    quiet_s = getattr(args, "quiet_seconds", DEFAULT_QUIET_SECONDS)
    soak = [sys.executable, "-B", str(tools / "perf/aa_soak_chain.py"), "--comparison-only",
            "--phone-serial", args.phone_serial, "--drive-smoke", str(drive_out / "result.json"),
            "--host", getattr(args, "host", "localhost"), "--provenance", str(prov),
            "--quiet-seconds", str(quiet_s), "--forward-graphics-env",
            "--out", str(directory / "soak"), *common, "--video-pacing"]
    return drive, soak


def disturbed(reason):
    return matrix.outcome("BLOCKED", ["disturbed: " + reason], False)


def _pacing_flags(pacing: object) -> list[str]:
    """Inspect real aa_video_pacing.summarize_files() fields (available, complete, late, presented)."""
    if not isinstance(pacing, dict):
        return ["pacing_missing"]
    flags = []
    if pacing.get("available") is not True or pacing.get("complete") is False:
        flags.append(f"pacing_incomplete:{pacing.get('reason') or 'incomplete'}")
    late = pacing.get("late")
    presented = pacing.get("presented")
    if isinstance(late, int) and isinstance(presented, int) and presented > 0:
        pct = 100.0 * late / presented
        if pct > MAX_LATE_FRAME_PCT:
            flags.append(f"late_frames={pct:.2f}% ({late}/{presented}) > {MAX_LATE_FRAME_PCT}%")
    return flags


def _run_drive(args, cell, directory, drive_dir: Path, prov_path: Path, stop):
    drive, soak = commands(args, cell, directory, prov_path, drive_dir)
    interference = []
    code, killed = launch(drive, directory, stop, lambda: interference.extend(builds()))
    if killed:
        return None, soak, disturbed("drive killed after cleanup timeout")
    smoke_path = drive_dir / "result.json"
    smoke = json.loads(smoke_path.read_text()) if smoke_path.exists() else {}
    if smoke.get("cleanup_failures"):
        return None, soak, disturbed("phone cleanup failed")
    if stop or interference:
        return None, soak, disturbed("drive interrupted or concurrent build")
    if not smoke_path.exists():
        return None, soak, disturbed(f"drive exited {code} without result.json")
    setup_name = f"{cell.row}-{cell.path}"
    if code == 0 and smoke.get("verdict") == "PASS":
        return smoke, soak, None
    failed = [c for c in smoke.get("criteria", []) if c.get("passed") is False]
    why = smoke.get("blocked_on") or smoke.get("failure") or json.dumps(failed)
    verdict = smoke.get("verdict")
    smoke_gap = setups.gap(smoke.get("video_setup"), setup_name)
    display_exit = smoke.get("display_exit")
    display_exited_nonzero = isinstance(display_exit, int) and display_exit != 0
    setup_rec = setups.normalized(smoke.get("video_setup"))
    profile_proven = (setup_rec["name"] == setup_name
                      and setup_rec["negotiated_profiles"] == [setups.SETUPS[setup_name].profile])
    if (verdict, code) == ("FAIL", 1):
        if smoke_gap is None or (profile_proven and display_exited_nonzero and not setup_rec["presented_paths"]):
            return smoke, soak, matrix.outcome("FAIL", [f"drive FAIL: {why}. No 1800 s stage"], True)
        return smoke, soak, matrix.outcome("BLOCKED", [f"drive FAIL (unproven setup {smoke_gap}): {why}. No 1800 s stage"], False)
    if verdict == "BLOCKED" and code == 3:
        return smoke, soak, matrix.outcome("BLOCKED", [f"drive BLOCKED: {why}. No 1800 s stage"], False)
    return smoke, soak, disturbed(f"drive exit status ({code}) and verdict ({verdict}) disagree: {why}")


def measure(args, cell, directory, stop, terms=None):
    prov_path = directory / "provenance.json"
    if terms is not None:
        matrix.write_json(prov_path, provenance(terms, cell))
    _, soak, drive_outcome = _run_drive(args, cell, directory, directory / "drive", prov_path, stop)
    # Real opening drives occasionally fail once (e.g. waiting_idr_max) and pass on immediate retry.
    if (drive_outcome is not None and matrix.is_opening(cell) and not stop
            and not any(k in r for r in drive_outcome["reasons"] for k in ("cleanup", "killed", "interrupted", "concurrent build"))):
        first_reasons = list(drive_outcome["reasons"])
        _, soak, drive_outcome = _run_drive(args, cell, directory, directory / "drive-retry", prov_path, stop)
        if drive_outcome is not None:
            drive_outcome["reasons"] = [f"first drive attempt: {'; '.join(first_reasons)}", *drive_outcome["reasons"]]
    if drive_outcome is not None:
        return drive_outcome
    samples = []

    def observe():
        if sample := display_sample(args.build_dir / PROGRAMS[0]):
            samples.append(sample)

    with power() as lines:
        code, killed = launch(soak, directory, stop, observe)
    if killed:
        return disturbed("stage killed after cleanup timeout")
    base = directory / "soak"
    marker = base / "stage-1800s-not-run.json"
    if marker.exists():
        return disturbed(str(json.loads(marker.read_text()).get("reason", "preflight blocked")))
    if stop or (base / "stage-1800s-interference.json").exists():
        return disturbed("stage interrupted or build during stage")
    result_path = base / "stage-1800s-result.json"
    if not result_path.exists():
        return disturbed(f"stage exited {code} without result.json")
    report = json.loads(result_path.read_text())
    status = report["run_status"]
    verdict = report["verdict"]
    if status.get("concurrent_builds") or status.get("interference"):
        return disturbed("concurrent build or collector sampling gap")
    if report.get("workload", {}).get("cleanup_failures"):
        return disturbed("phone cleanup failed")
    if verdict == "BLOCKED":
        return matrix.outcome("BLOCKED", [str(report["blocked_on"])], False)
    if (verdict, code) not in (("PASS", 0), ("FAIL", 1)) or report["measurement_origin"] != "live":
        return disturbed("launcher and result disagree")
    reasons = [f"{v['metric']}={v['value']} ({v.get('detail', '')})" for v in report["violations"]]
    result = matrix.outcome(verdict, reasons, gates=report["metrics"], crashes=report["crashes"],
                            pacing=report.get("video_pacing"),
                            graphics_env=dict((terms or {}).get("graphics_env") or {}))
    setup_name = f"{cell.row}-{cell.path}"
    gap = setups.gap(report.get("video_setup"), setup_name)
    display_failed = (status.get("display_survived") is False
                      or (isinstance(status.get("display_exit_code"), int)
                          and status["display_exit_code"] != 0))
    if gap or report["duration_seconds"] < SECONDS:
        if verdict == "FAIL":
            result["reasons"].append(f"active {report['duration_seconds']} s, setup gap {gap}")
            result["final"] = gap is None and (bool(report.get("crashes")) or display_failed)
            return result
        return disturbed("short run or unproven setup")
    try:
        capture = json.loads((base / "stage-1800s-capture.json").read_text())
        begin = capture["monotonic_origin_ns"] + round(status["startup_wait_seconds"] * NS)
        end = begin + SECONDS * NS
        metrics = frames(base / "stage-1800s-logs", cell, begin, end)
        metrics.update(host(samples, lines, begin, end))
        flags = [*metrics.get("flags", []), *_pacing_flags(report.get("video_pacing"))]
        if flags:
            result["flags"] = flags
            result["reasons"].extend(f"flag: {flag}" for flag in flags)
        if cell.path == "gpu_zero_copy" and any(f.startswith("zero_copy_violation") for f in flags):
            result["outcome"] = "FAIL"
        result["metrics"] = metrics
    except (OSError, KeyError, ValueError, TypeError) as error:
        result["final"] = False
        reasons.append(f"disturbed: incomplete comparison evidence ({error})")
    return result


def report(out, terms, results):
    # A path absent from the build has no position in the run order.
    summary = matrix.summarize(RUNNABLE, results, terms)
    summary["outcomes"].update({c.name: "BLOCKED" for c in CELLS if c.path == "gpu_blit"})
    # #85 acceptance: every implemented path at 720p30 must have a live 1800 s stage.
    for cell in RUNNABLE:
        if cell.row == "720p30":
            rec = results.get(cell.name, {})
            if rec.get("final") and not rec.get("metrics") and not rec.get("gates"):
                summary["gaps"].append(f"{cell.name}: no 1800 s stage")
                summary["complete"] = False
    not_comparable = []
    for row in setups.LIVE_PROFILES:
        opening = results.get(f"{row}-software", {})
        if opening and not opening.get("metrics"):
            not_comparable.append(row)
    if not_comparable:
        summary["not_comparable_rows"] = not_comparable
    summary["graphics_env"] = dict(terms.get("graphics_env") or {})
    summary["schema"] = SCHEMA
    matrix.write_json(out / "summary.json", summary)
    lines = [matrix.table(CELLS, results, terms, summary),
             "## Wired gates and idle power", "",
             "| Cell | A/V p99 ms | Audio ms | Receiver CPU % | Peak RSS MB | Growth % | Display RSS growth % "
             "| Crashes | Idle before / after W | Source fps | Longest presentation gap ms | Display CPU % by thread |",
             "|" + "---|" * 12]
    fmt = matrix._cells_text
    for cell in CELLS:
        record = results.get(cell.name, {})
        metrics = record.get("metrics", {})
        gates = record.get("gates", {})
        idle_w = [fmt(record.get(key), "mean", digits=2) for key in ("idle_before", "idle_after")]
        threads = ", ".join(f"{key} {value}" for key, value in metrics.get("display_cpu_pct_by_thread", {}).items())
        lines.append("| " + " | ".join([
            cell.name, *(fmt(gates.get(key), "value") for key in (
                "av_p99_abs_ms", "audio_latency_ms", "receiver_cpu_sustained_pct_one_core",
                "receiver_rss_peak_mb", "rss_growth_pct")),
            fmt(metrics.get("display_rss_mb"), "growth_pct"),
            str(record.get("crashes", "—")),
            " / ".join(idle_w), fmt(metrics.get("source_fps")), fmt(metrics.get("longest_gap_ms")),
            threads or "—"]) + " |")
    if not_comparable:
        lines += ["", "## Comparability", ""]
        for row in not_comparable:
            lines.append(f"- **{row}: not comparable** (opening `{row}-software` baseline has no 1800 s metrics).")
    gfx = terms.get("graphics_env") or {}
    gfx_text = ", ".join(f"{k}={v}" for k, v in sorted(gfx.items())) if gfx else "none"
    lines += ["", f"Forwarded graphics env: {gfx_text}.",
              "Display suites, cold start, stale burst replay and 7200 s qualification are separate.",
              "Power is measured at VDD_IN. The 7.5 W target remains unchanged.",
              f"Comparison flags: presented < {MIN_PRESENTED_SHARE * 100:.0f}% of arrived frames per 60 s window, "
              f"not_presented > {MAX_NOT_PRESENTED_PCT}%, late_frames > {MAX_LATE_FRAME_PCT}%, "
              "longest gap > max(250 ms, 5 frame periods), missing fences, pacing incomplete; "
              "zero-copy copies/uploads > 0 is FAIL.",
              "Raster copy counters are unavailable. Frame counts follow unique receiver ingress through drain."]
    (out / "table.md").write_text("\n".join(lines) + "\n")
    return summary


def cell_budget_seconds(args) -> float:
    return IDLE + DRIVE_SECONDS + getattr(args, "quiet_seconds", DEFAULT_QUIET_SECONDS) + SECONDS + IDLE + CELL_OVERHEAD_S


def run(args, stop):
    out = args.out
    (out / "cells").mkdir(parents=True, exist_ok=True)
    terms = conditions(args)
    if terms.get("dpms") == "DPMS is Enabled" or terms.get("screen_blanking"):
        raise ValueError("the screen would switch off during the run; run `xset s off -dpms` first")
    manifest = out / "run.json"
    if manifest.exists() and json.loads(manifest.read_text()) != terms:
        raise ValueError("conditions changed, use a new --out")
    matrix.write_json(manifest, terms)
    results = {}
    for cell in CELLS:
        path = out / "cells" / (cell.name + ".json")
        if cell.path == "gpu_blit":
            matrix.write_json(path, dict(matrix.outcome("BLOCKED", ["gpu_blit is not built"]),
                                         schema=SCHEMA, cell=cell.name))
        if path.exists():
            saved = json.loads(path.read_text())
            if saved["schema"] != SCHEMA or saved["cell"] != cell.name:
                raise ValueError("invalid cell result")
            results[cell.name] = saved
    preflight_checked = False
    deadline = (time.monotonic() + args.time_limit_minutes * 60.0
                if getattr(args, "time_limit_minutes", None) is not None else None)
    budget_s = cell_budget_seconds(args)
    max_wait_s = getattr(args, "max_wait", WAIT_READY_LIMIT_S)
    selected_row = getattr(args, "row", None)
    for cell in CELLS:
        if stop or cell.path == "gpu_blit":
            continue
        if args.cell and args.cell != cell.name:
            continue
        if selected_row and cell.row != selected_row:
            continue
        if not args.cell and results.get(cell.name, {}).get("final") and not matrix.out_of_order(cell, RUNNABLE, results):
            continue
        if not args.cell and not matrix.is_opening(cell):
            opening = results.get(cell.row + "-software", {})
            if not opening.get("final") or not opening.get("metrics"):
                print(f"{cell.name} skipped: opening {cell.row}-software has no 1800 s metrics", flush=True)
                continue
        if not args.cell and cell.name.endswith("-again"):
            peers = [p for p in RUNNABLE if p.row == cell.row and p.name != cell.name]
            missing_peers = [p.name for p in peers if not results.get(p.name, {}).get("final")]
            if missing_peers:
                print(f"{cell.name} held: waiting for {', '.join(missing_peers)}", flush=True)
                continue
        if deadline is not None:
            remaining = deadline - time.monotonic()
            if remaining < budget_s:
                print(f"{cell.name} deferred: {remaining / 60:.1f} min left < {budget_s / 60:.1f} min needed", flush=True)
                break
        if not preflight_checked:
            check_usb_port(args.port)
            check_ssh(getattr(args, "host", "localhost"))
            preflight_checked = True
        if terms != conditions(args):
            raise ValueError("conditions changed during run")
        wait_cap = max_wait_s
        if deadline is not None:
            wait_cap = max(0.0, min(wait_cap, deadline - time.monotonic() - budget_s))
        ready_reasons = matrix.wait_ready(budget_s, wait_cap, stop)
        if stop:
            break
        if deadline is not None:
            remaining = deadline - time.monotonic()
            if remaining < budget_s:
                print(f"{cell.name} deferred after wait: {remaining / 60:.1f} min left < {budget_s / 60:.1f} min needed",
                      flush=True)
                break
        if ready_reasons:
            path = out / "cells" / (cell.name + ".json")
            record = dict(disturbed("preflight: " + "; ".join(ready_reasons)),
                          schema=SCHEMA, cell=cell.name, started=time.time())
            results[cell.name] = record
            matrix.write_json(path, record)
            report(out, terms, results)
            print(cell.name, record["outcome"], *record["reasons"], flush=True)
            continue
        print(f"{cell.name} START", flush=True)
        directory = Path(tempfile.mkdtemp(prefix=cell.name + "-", dir=out))
        path = out / "cells" / (cell.name + ".json")
        record = dict(disturbed("attempt did not finish"), schema=SCHEMA, cell=cell.name,
                      started=time.time(), attempt=directory.name)
        results[cell.name] = record
        matrix.write_json(path, record)
        report(out, terms, results)
        try:
            record["idle_before"] = idle(stop)
            if not stop:
                record.update(measure(args, cell, directory, stop, terms))
            if not stop:
                record["idle_after"] = idle(stop)
                if terms != conditions(args):
                    record.update(disturbed("conditions changed"))
        except (OSError, ValueError, KeyError, TypeError) as error:
            record.update(disturbed(str(error)))
        if stop:
            record.update(disturbed("interrupted"))
        matrix.write_json(path, record)
        report(out, terms, results)
        print(cell.name, record["outcome"], *record["reasons"], flush=True)
        if any("cleanup" in reason or "killed" in reason for reason in record["reasons"]):
            break
    summary = report(out, terms, results)
    if stop:
        return 128 + stop.signum
    if "FAIL" in summary["outcomes"].values():
        return 1
    return 0 if summary["complete"] else 3


def main(argv):
    if "--list" in argv:
        print("\n".join(cell.name for cell in CELLS))
        return 0
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--phone-serial", required=True)
    parser.add_argument("--host", default="localhost", help="SSH host for the 1800 s stage (default: localhost)")
    parser.add_argument("--port", default="1-2.1")
    parser.add_argument("--media-uri", required=True)
    parser.add_argument("--media-type")
    parser.add_argument("--media-component", required=True)
    parser.add_argument("--geo-uri")
    parser.add_argument("--store", default=str(Path.home() / ".local/state/android-auto-receiver/approved-phones.json"))
    parser.add_argument("--display-env", required=True)
    parser.add_argument("--quiet-seconds", type=float, default=DEFAULT_QUIET_SECONDS,
                        help="pre-soak quiet wait forwarded to aa_soak_chain.py (default: 30)")
    parser.add_argument("--max-wait", type=float, default=WAIT_READY_LIMIT_S,
                        help="seconds to wait for apt timers / package maintenance before a cell (default: 7200)")
    parser.add_argument("--row", choices=list(setups.LIVE_PROFILES), help="run only this row's cells")
    parser.add_argument("--cell", choices=[c.name for c in RUNNABLE], help="rerun just this cell")
    parser.add_argument("--time-limit-minutes", type=float,
                        help="stop before starting a cell that would exceed this window")
    parser.add_argument("--commit", help="the build's commit, when this tree is not a git checkout")
    parser.add_argument("--list", action="store_true", help="print the cell names and exit")
    parser.set_defaults(qualification_allowlist=None, targets="live", seconds=SECONDS)
    args = parser.parse_args(argv)
    if args.row and args.cell:
        print("usage error: --row and --cell are mutually exclusive", file=sys.stderr)
        return 2
    if args.time_limit_minutes is not None and args.time_limit_minutes <= 0:
        print("usage error: --time-limit-minutes must be positive", file=sys.stderr)
        return 2
    args.build_dir = args.build_dir.resolve()
    args.out = args.out.resolve()
    os.umask(0o077)
    stop = StopFlag()
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, stop)
    try:
        return run(args, stop)
    except (OSError, ValueError, matrix.BuildGuardError) as error:
        print(error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
