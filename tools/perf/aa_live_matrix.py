#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Wired live video comparison on the Jetson. See tools/perf/README.md."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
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
from aa_soak_chain import StopFlag, builds

SCHEMA = "aa-live-matrix/1"
PROGRAMS = ("aa-dummy-display", "aa-wired-receiver")
SECONDS = matrix.FULL_SECONDS
IDLE = 30
NS = 10**9
CELLS = [matrix.Cell(f"{row}-{path}{tail}", row[:-2], int(row[-2:]), path)
         for row in setups.LIVE_PROFILES
         for path, tail in [*((path, "") for path in matrix.PATHS), ("software", "-again")]]
RUNNABLE = [cell for cell in CELLS if cell.path != "gpu_blit"]


def conditions(args):
    terms = matrix.conditions(args, PROGRAMS)
    # Keep phone and media identifiers out of the shareable report.
    terms.update(warmup_s=600, workload=hashlib.sha256(json.dumps(
        [args.phone_serial, args.port, args.media_uri, args.media_component, args.media_type,
         getattr(args, "geo_uri", None), args.display_env, args.store]).encode()).hexdigest())
    return terms


def frames(logs, cell, begin, end):
    """Follow each ingress frame to its final disposition, including the drain."""
    source = {e["frame"] for e in matrix.records(logs / "receiver.log")
              if e.get("event") == "video_ingress" and begin <= e["observed_ns"] < end}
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
    raster = cell.path in matrix.RASTER
    ends = {"paint_end" if raster else "frame_swapped":
            matrix.spread([e["completed_ns"] - e["scheduled_ns"] for e in pictures])}
    result = {
        "frames": {"received": len(source), "ipc_received": len(received), "decoded": len(decoded),
                   "presented": len(pictures), "not_presented": {
                       "before_display": len(source - received - presented.keys()),
                       "before_decode": len(received - decoded.keys() - presented.keys()),
                       "after_decode": len(received & decoded.keys() - presented.keys())}},
        "source_fps": len(source) * NS / (end - begin),
        "longest_gap_ms": max((b-a for a, b in zip(times, times[1:])), default=0) / 1e6,
        "presented_fps_60s_min": min(buckets[i] / 60 for i in range(SECONDS // 60)),
        "decode_ms": matrix.spread(list(decoded.values())), "schedule_to_present_ms": ends}
    if not raster:
        ends["drawn"] = matrix.spread([e["drawn_ns"] - e["scheduled_ns"] for e in pictures])
        fence_deltas = [fences[e["frame"]] - e["scheduled_ns"] for e in pictures if e["frame"] in fences]
        if fence_deltas:
            ends["fence_seen"] = matrix.spread(fence_deltas)
        result["per_frame"] = {}
        for name in ("cpu_copies", "cpu_copied_bytes", "gl_uploads"):
            values = [e[name] for e in pictures]
            result["per_frame"][name] = {"mean": sum(values) / len(values), "max": max(values)}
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
    if max(b-a for a, b in zip(stamps, stamps[1:])) > 2 * matrix.SAMPLE_S * NS:
        raise ValueError("gap in display sampling")
    # Sampled inside both bounds. The synthetic sampler also samples the end.
    metrics, _ = matrix.read_host(active, stats, (len(active)-1) * matrix.SAMPLE_S)
    if not all(metrics.get(key) is not None for key in ("display_rss_mb", "display_cpu_pct_one_core",
                                                         "display_cpu_pct_by_thread", "peak_temp_c")):
        raise ValueError("display or temperature sample missing")
    return metrics


def launch(command, directory, stop, observe):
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
                    process.wait(timeout=180)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
    return process.returncode


def commands(args, cell, directory):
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
    # aa_drive_smoke.py check rejects an instrumented drive smoke (drive_smoke_instrumented),
    # so --video-pacing belongs only on the 1800 s comparison stage.
    drive = [sys.executable, "-B", str(tools / "wired-qa/aa_drive_smoke.py"), "run",
             "--serial", args.phone_serial, "--out", str(directory / "drive"), *common]
    soak = [sys.executable, "-B", str(tools / "perf/aa_soak_chain.py"), "--comparison-only",
            "--phone-serial", args.phone_serial, "--drive-smoke", str(directory / "drive/result.json"),
            "--host", "localhost", "--out", str(directory / "soak"), *common, "--video-pacing"]
    return drive, soak


def disturbed(reason):
    return matrix.outcome("BLOCKED", ["disturbed: " + reason], False)


def measure(args, cell, directory, stop):
    drive, soak = commands(args, cell, directory)
    interference = []
    code = launch(drive, directory, stop, lambda: interference.extend(builds()))
    smoke_path = directory / "drive/result.json"
    smoke = json.loads(smoke_path.read_text()) if smoke_path.exists() else {}
    if smoke.get("cleanup_failures"):
        return disturbed("phone cleanup failed")
    if stop or interference:
        return disturbed("drive interrupted or concurrent build")
    if not smoke_path.exists():
        return disturbed(f"drive exited {code} without result.json")
    if code or smoke.get("verdict") != "PASS":
        failed = [c for c in smoke.get("criteria", []) if c.get("passed") is False]
        why = smoke.get("blocked_on") or smoke.get("failure") or json.dumps(failed)
        verdict = smoke.get("verdict")
        if (verdict, code) == ("FAIL", 1):
            return matrix.outcome("FAIL", [f"drive FAIL: {why}. No 1800 s stage"], True)
        if verdict == "BLOCKED" and code == 3:
            return matrix.outcome("BLOCKED", [f"drive BLOCKED: {why}. No 1800 s stage"], False)
        return disturbed(f"drive exit status ({code}) and verdict ({verdict}) disagree: {why}")
    samples = []

    def observe():
        if sample := display_sample(args.build_dir / PROGRAMS[0]):
            samples.append(sample)

    with power() as lines:
        code = launch(soak, directory, stop, observe)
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
                            pacing=report.get("video_pacing"))
    gap = setups.gap(report.get("video_setup"), f"{cell.row}-{cell.path}")
    if gap or report["duration_seconds"] < SECONDS:
        if verdict == "FAIL":
            result["reasons"].append(f"active {report['duration_seconds']} s, setup gap {gap}")
            result["final"] = gap is None and bool(report.get("crashes"))
            return result
        return disturbed("short run or unproven setup")
    try:
        capture = json.loads((base / "stage-1800s-capture.json").read_text())
        begin = capture["monotonic_origin_ns"] + round(status["startup_wait_seconds"] * NS)
        end = begin + SECONDS * NS
        metrics = frames(base / "stage-1800s-logs", cell, begin, end)
        metrics.update(host(samples, lines, begin, end))
        result["metrics"] = metrics
    except (OSError, KeyError, ValueError, TypeError) as error:
        result["final"] = False
        reasons.append(f"disturbed: incomplete comparison evidence ({error})")
    return result


def report(out, terms, results):
    # A path absent from the build has no position in the run order.
    summary = matrix.summarize(RUNNABLE, results, terms)
    summary["outcomes"].update({c.name: "BLOCKED" for c in CELLS if c.path == "gpu_blit"})
    summary["schema"] = SCHEMA
    matrix.write_json(out / "summary.json", summary)
    lines = [matrix.table(CELLS, results, terms, summary),
             "## Wired gates and idle power", "",
             "| Cell | A/V p99 ms | Audio ms | Receiver CPU % | Peak RSS MB | Growth % | Crashes "
             "| Idle before / after W | Source fps | Longest presentation gap ms | Display CPU % by thread |",
             "|" + "---|" * 11]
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
                "receiver_rss_peak_mb", "rss_growth_pct")), str(record.get("crashes", "—")),
            " / ".join(idle_w), fmt(metrics.get("source_fps")), fmt(metrics.get("longest_gap_ms")),
            threads or "—"]) + " |")
    lines += ["", "Display suites, cold start, stale burst replay and 7200 s qualification are separate.",
              "Power is measured at VDD_IN. The 7.5 W target remains unchanged.",
              "Raster copy counters are unavailable. Frame counts follow unique receiver ingress through drain."]
    (out / "table.md").write_text("\n".join(lines) + "\n")
    return summary


def run(args, stop):
    out = args.out
    (out / "cells").mkdir(parents=True, exist_ok=True)
    terms = conditions(args)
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
    for cell in CELLS:
        if stop or cell.path == "gpu_blit" or args.cell and args.cell != cell.name:
            continue
        if not args.cell and results.get(cell.name, {}).get("final") and not matrix.out_of_order(cell, RUNNABLE, results):
            continue
        if not args.cell and not matrix.is_opening(cell) and not results.get(cell.row+"-software", {}).get("final"):
            continue
        if terms != conditions(args):
            raise ValueError("conditions changed during run")
        print(f"{cell.name} START", flush=True)
        directory = Path(tempfile.mkdtemp(prefix=cell.name+"-", dir=out))
        path = out / "cells" / (cell.name + ".json")
        record = dict(disturbed("attempt did not finish"), schema=SCHEMA, cell=cell.name,
                      started=time.time(), attempt=directory.name)
        results[cell.name] = record
        matrix.write_json(path, record)
        report(out, terms, results)
        try:
            record["idle_before"] = idle(stop)
            if not stop:
                record.update(measure(args, cell, directory, stop))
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
        if any("cleanup" in reason for reason in record["reasons"]):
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
    parser.add_argument("--port", default="1-2.1")
    parser.add_argument("--media-uri", required=True)
    parser.add_argument("--media-type")
    parser.add_argument("--media-component", required=True)
    parser.add_argument("--geo-uri")
    parser.add_argument("--store", default=str(Path.home() / ".local/state/android-auto-receiver/approved-phones.json"))
    parser.add_argument("--display-env", required=True)
    parser.add_argument("--cell", choices=[c.name for c in RUNNABLE], help="rerun just this cell")
    parser.add_argument("--commit", help="the build's commit, when this tree is not a git checkout")
    parser.add_argument("--list", action="store_true", help="print the cell names and exit")
    parser.set_defaults(qualification_allowlist=None, targets="live", seconds=SECONDS)
    args = parser.parse_args(argv)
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
