#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Loopback bench for the managed audio transport (docs/resource-handoff.md section 4.3).

    bench.py build/host-dev/aa-audio-bench --transport socket|pipewire [--seconds N]

A recorded arrival pattern drives the slice 1-3 prototype over one transport into
a native mixer that plays to a private null sink. The sink's monitor is captured
and every sample is matched back to its delivery. Prints one JSON object. Exit
status: 0 all judged limits passed, 1 a limit failed, 2 the bench could not run.

Build it with cmake --preset host-dev -DAA_TEST_AUDIO_BENCH=ON and the target
aa-audio-bench. That needs libpipewire-0.3-dev. TMPDIR takes the raw capture,
about 0.5 GB an hour, and the bench deletes it at the end.

Without --seconds the run takes about a minute, faults included. With it, the
fault round runs before and after that much steady playback.
"""
import argparse
import bisect
from array import array
import json
import os
from pathlib import Path
import queue
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
MS = 1_000_000
RATE = {1: 48000, 2: 16000, 3: 16000}
SINKS = ("aab-sink-1", "aab-sink-2")
# docs/resource-handoff.md section 4.3, and docs/capability-gate.md for the CPU.
P99_MS, WORST_MS, UNKNOWN_MS, LATENCY_MS, CAP_MS, CPU_PERCENT = 5, 10, 100, 200, 700, 50
NOT_JUDGED = [
    "what the HDMI output, the screen or an amplifier adds after the sink (needs the external line capture)",
    "video paint, lighting and the A/V clauses",
    "drift against a real output clock: a null sink runs on the system clock",
    "phone clock drift: the recorded rate and slow wander are removed",
    "a real phone's credits and Wi-Fi, and the real receiver's CPU: only the bench source is measured",
]
# name, roles (bit mask), milliseconds, fault 1.5 s in
FAULTS = [("guidance", 2, 3000, None), ("source_stall", 7, 4000, ("stall", 400)),
          ("consumer_stall", 7, 4000, ("stop", 300)), ("route", 7, 3000, ("route", 2)),
          ("beyond_cap", 7, 4000, ("stall", 1200)), ("disconnect", 7, 4000, ("kill", 0)),
          ("after", 7, 3000, None)]


class Blocked(Exception):
    pass


class Child:
    def __init__(self, argv, log, **options):
        self.name = Path(argv[0]).name if len(argv) < 2 else argv[1]
        self.process = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log,
                                        text=True, **options)
        self.events = queue.Queue()
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        for line in self.process.stdout:
            self.events.put(json.loads(line))
        self.events.put(None)

    def send(self, line):
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()

    def wait(self, event, seconds, keep=None):
        """The next `event`. Others go to `keep`."""
        deadline = time.monotonic() + seconds
        while True:
            try:
                item = self.events.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise Blocked(f"{self.name}: no {event} within {seconds} s") from None
            if item is None:
                raise Blocked(f"{self.name} ended before {event}")
            if keep is not None:
                keep.append(item)
            if item["event"] == event:
                return item

    def finish(self, keep):
        if self.process.poll() is None:
            self.send("quit")
        try:
            status = self.process.wait(20)
        except subprocess.TimeoutExpired:
            raise Blocked(f"{self.name} did not stop") from None
        self.thread.join(5)
        while not self.events.empty():
            item = self.events.get()
            if item:
                keep.append(item)
        if status:
            raise Blocked(f"{self.name} failed with status {status}")

    def cpu_seconds(self):
        fields = Path(f"/proc/{self.process.pid}/stat").read_text().rsplit(") ", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def run(*argv):
    return subprocess.run(argv, capture_output=True, text=True, timeout=10, check=False)


class Session:
    """A PipeWire daemon of our own with two null sinks. It has no session manager
    and loads no device monitor, so no hardware can appear in it."""

    def __init__(self, root, log, quantum):
        home = root / "home"
        home.mkdir()
        for name in list(os.environ):
            if name.startswith(("PIPEWIRE", "PULSE", "WIREPLUMBER")):
                del os.environ[name]
        os.environ.update(HOME=str(home), XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(home),
                          XDG_STATE_HOME=str(home), PIPEWIRE_RUNTIME_DIR=str(root),
                          PULSE_SERVER=f"unix:{root}/none")
        self.daemon = Child(["pipewire"], log)
        self.root = root
        for _ in range(100):
            if (root / "pipewire-0").exists() and run("pw-cli", "info", "0").returncode == 0:
                break
            time.sleep(0.05)
        for sink in SINKS:
            run("pw-cli", "create-node", "adapter",
                "{ factory.name=support.null-audio-sink media.class=Audio/Sink object.linger=true "
                f"node.name={sink} audio.rate=48000 audio.position=[FL FR] "
                "adapter.auto-port-config={ mode=dsp monitor=true } }")
        if quantum:
            run("pw-metadata", "-n", "settings", "0", "clock.force-quantum", str(quantum))

    def check_private(self):
        """Refuse to play unless this is our daemon and it holds only our null sinks."""
        with socket.socket(socket.AF_UNIX) as probe:
            probe.connect(str(self.root / "pipewire-0"))
            pid = struct.unpack("3i", probe.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0]
        objects = json.loads(run("pw-dump").stdout or "[]")
        kinds = [o["type"].rsplit(":", 1)[-1] for o in objects]
        sinks = []
        for item in objects:
            props = (item.get("info") or {}).get("props") or {}
            if "Sink" in props.get("media.class", "") or "alsa" in json.dumps(props):
                sinks.append((props.get("node.name"), props.get("factory.name")))
        bus = os.environ.get("DBUS_SESSION_BUS_ADDRESS")
        expected = [(name, "support.null-audio-sink") for name in SINKS]
        if (pid != self.daemon.process.pid or "Device" in kinds or sorted(sinks) != expected
                or not bus or bus == os.environ.get("AAB_USER_BUS")):
            raise Blocked(f"the audio session is not private: {sinks}, {kinds.count('Device')} devices")

    @staticmethod
    def link(source, target):
        """Connect the ports of two nodes in order. A lone target port takes the first."""
        for _ in range(100):
            ports = [[line for line in run("pw-link", flag).stdout.split("\n") if line.startswith(node)]
                     for flag, node in (("-o", source), ("-i", target))]
            if all(ports):
                for a, b in zip(*ports):
                    if run("pw-link", a, b).returncode:
                        raise Blocked(f"cannot link {a} to {b}")
                return
            time.sleep(0.05)
        raise Blocked(f"no ports to link {source} to {target}")


class Bench:
    def __init__(self, options, root, log):
        self.options, self.root, self.log = options, root, log
        self.session = Session(root, log, options.quantum)
        self.events, self.faults, self.cpu, self.children = [], {}, [], []
        self.source = self.consumer = self.capture = None

    def spawn(self, *arguments):
        child = Child([str(self.options.program), *map(str, arguments)], self.log)
        self.children.append(child)
        child.wait("ready", 10)
        return child

    def start_consumer(self):
        o = self.options
        self.consumer = self.spawn("consumer", self.root, o.transport, o.depth_ms, o.inject or "none")
        for n in (1, 2):
            self.session.link(f"aab-out-{n}:", f"aab-sink-{n}:playback")
        if o.transport == "pipewire":
            for role in RATE:
                self.session.link(f"aab-role-{role}:", f"aab-in-{role}:")
        self.source.wait("granted", 10, self.events)
        time.sleep(0.5)

    def usage(self):
        parts = {"source": self.source, "consumer": self.consumer, "pipewire": self.session.daemon}
        return time.monotonic(), {name: child.cpu_seconds() for name, child in parts.items()}

    def segment(self, name, roles, length, fault=None):
        self.source.send(f"segment {name} {roles} {length}")
        self.source.wait("segment_start", 5, self.events)
        if name.startswith("steady"):
            before = self.usage()
        if fault:
            time.sleep(1.5)
            kind, value = fault
            self.faults[name] = time.monotonic_ns()
            if kind == "stall":
                self.source.send(f"stall {value}")
            elif kind == "stop":
                self.consumer.process.send_signal(signal.SIGSTOP)
                time.sleep(value / 1000)
                self.consumer.process.send_signal(signal.SIGCONT)
            elif kind == "route":
                self.consumer.send("route 2")
                self.faults[name] = self.consumer.wait("route", 5)["at"]
            elif kind == "kill":
                self.consumer.process.kill()
                self.consumer.process.wait()
                self.consumer.thread.join(5)
                while not self.consumer.events.empty():
                    self.events.append(self.consumer.events.get() or {"event": "end"})
        end = self.source.wait("segment_end", length / 1000 + 20, self.events)
        if end["complete"] == bool(fault and fault[0] == "kill"):
            raise Blocked(f"segment {name} ended unexpectedly")
        if name.startswith("steady"):
            after = self.usage()
            self.cpu.append({key: 100 * (after[1][key] - before[1][key]) / (after[0] - before[0]) for key in after[1]})
        if fault and fault[0] == "kill":
            self.start_consumer()

    def play(self):
        o = self.options
        self.session.check_private()
        self.capture = self.spawn("capture", self.root)
        for n in (1, 2):
            self.session.link(f"aab-sink-{n}:monitor", f"aab-tap-{n}:")
        self.source = self.spawn("source", self.root, o.transport,
                                 ROOT / f"tests/fixtures/audio/{o.trace}.txt", o.window, o.block)
        self.start_consumer()
        rounds = [""] if not o.seconds else ["-1", "-2"]
        if o.inject:
            self.segment("steady", 7, 15000)
        elif not o.seconds:
            self.segment("steady", 7, 20000)
        for suffix in rounds if not o.inject else []:
            for name, roles, length, fault in FAULTS:
                self.segment(name + suffix, roles, length, fault)
            if suffix == "-1":
                # Few segments, because the prototype's ledger keeps 64 epochs per grant.
                size = max(600, -(-o.seconds // 10))
                for n, at in enumerate(range(0, o.seconds, size)):
                    self.segment(f"steady-{n}", 7, 1000 * min(size, o.seconds - at))
        self.session.check_private()
        for child in (self.source, self.consumer, self.capture):
            child.finish(self.events)
        located = subprocess.run([str(o.program), "locate", str(self.root)], capture_output=True, text=True, check=False)
        if located.returncode:
            raise Blocked("cannot analyse the capture")
        return json.loads(located.stdout)

    def close(self):
        for child in [*self.children, self.session.daemon]:
            if child.process.poll() is None:
                child.process.kill()
                child.process.wait()


def rows(path):
    with open(path, encoding="ascii") as file:
        for line in file:
            yield line.rstrip("\n").split(",")


class Schedule:
    """What the source knew: schedules as received, withdrawn by each new generation."""

    def __init__(self, root):
        self.starts, self.periods, self.unknown = [], [], []
        for row in rows(root / "schedules.csv"):
            at, kind, route, _, first, end, start, stop = map(int, row)
            if kind == 3:
                self.starts.append(at)
                self.periods.append([])
                if not route:
                    self.unknown.append(at)
            elif kind == 1 and self.periods:
                self.periods[-1].append((first, end, at, start, stop))
        self.holds = len(self.unknown)
        self.states = [(int(at), known == "1") for at, known in rows(root / "states.csv")]
        self.unknown = sorted(self.unknown + [at for at, known in self.states if not known])

    def error(self, content, heard):
        """Signed error of the schedule in force when this content was heard, or None."""
        n = bisect.bisect_right(self.starts, heard) - 1
        if n < 0:
            return None
        ranges = self.periods[n]
        # 48 kHz positions round to within half a frame of the content time.
        i = bisect.bisect_right(ranges, (content + 11_000, float("inf"))) - 1
        if i < 0:
            return None
        first, end, at, start, stop = ranges[i]
        if at > heard or content >= end:
            return None
        return heard - (start + (content - first) * (stop - start) / (end - first))

    def unknown_after(self, onset):
        """Nanoseconds until the source knew it did not know."""
        before = [known for at, known in self.states if at <= onset]
        if not before or not before[-1]:
            return 0
        i = bisect.bisect_left(self.unknown, onset)
        return self.unknown[i] - onset if i < len(self.unknown) else None


def percentile(values, share):
    return values[min(len(values) - 1, int(share * len(values)))]


def score(bench, located):
    schedule = Schedule(bench.root)
    errors, times, heard, submitted, packets = array("d"), array("d"), {}, {}, 0
    latency, late, hold, missing, unscheduled, spans = 0, 0, {}, {}, 0, {}
    for name, role, frames, found, content, phone, arrival, at in rows(bench.root / "slices.csv"):
        role, frames, found, content, phone, arrival, at = map(int, (role, frames, found, content, phone, arrival, at))
        submitted[name] = submitted.get(name, 0) + frames
        heard[name] = heard.get(name, 0) + found
        if found != frames:
            missing[name] = missing.get(name, 0) + frames - found
        if not found:
            continue
        hold[name] = max(hold.get(name, 0), at - phone)
        if name.startswith("steady"):
            latency = max(latency, at - arrival)
            late = max(late, arrival - phone)
            error = schedule.error(content, at)
            if error is None:
                unscheduled += 1
            else:
                errors.append(error / MS)
                times.append(at / MS)
        elif any(name.startswith(x) for x in ("source_stall", "beyond_cap")):
            spans.setdefault(name, []).append((at, at + frames * 10**9 // RATE[role]))

    limits = {}

    def limit(name, passed, **values):
        limits[name] = {"verdict": "pass" if passed else "fail", **values}

    size = sorted(map(abs, errors)) or [float("inf")]
    coverage = len(errors) / max(1, len(errors) + unscheduled)
    limit("schedule_error", percentile(size, 0.99) <= P99_MS and size[-1] <= WORST_MS and coverage >= 0.95,
          p99_ms=round(percentile(size, 0.99), 3), worst_ms=round(size[-1], 3), max_p99_ms=P99_MS, max_worst_ms=WORST_MS,
          mean_ms=round(sum(errors) / max(1, len(errors)), 3), scheduled_share=round(coverage, 4), slices=len(errors))

    # Drift over the whole steady run may not use up the p99 limit.
    count = len(errors)
    slope = 0.0
    if count > 1:
        mt, me = sum(times) / count, sum(errors) / count
        slope = sum((t - mt) * (e - me) for t, e in zip(times, errors)) / sum((t - mt) ** 2 for t in times)
    change = slope * (times[-1] - times[0]) if count > 1 else float("inf")
    span = max(times) - min(times) if count > 1 else 0
    change = slope * span if count > 1 else float("inf")
    limit("drift", abs(change) <= P99_MS, ppm=round(slope * 1e6, 3), change_ms=round(change, 3), max_change_ms=P99_MS,
          steady_s=round(span / 1000, 1))
    limit("latency", 0 < latency <= LATENCY_MS * MS, worst_ms=round(latency / MS, 1), max_ms=LATENCY_MS)

    if not bench.options.inject:
        onsets = dict(bench.faults)
        for name, intervals in spans.items():
            # AA's own stall starts, for the listener, when the output runs dry.
            intervals.sort()
            end, longest = intervals[0][1], 0
            for start, stop in intervals:
                if start - end > longest:
                    longest, onsets[name] = start - end, end
                end = max(end, stop)
        waits = {name: schedule.unknown_after(at) for name, at in onsets.items()}
        limit("unknown_after_fault", len(waits) >= 5 and all(w is not None and w <= UNKNOWN_MS * MS for w in waits.values()),
              max_ms=UNKNOWN_MS, ms={name: None if w is None else round(w / MS, 1) for name, w in waits.items()})

    # Each ledger covers the segments that ended since the previous one.
    exact, names, grants = True, [], []
    for event in bench.events:
        if event["event"] == "segment_start":
            names.append(event["name"])
        elif event["event"] == "ledger":
            total = {key: int(event[key]) for key in ("submitted", "presented", "discarded", "unknown")}
            total["heard"] = sum(heard.get(name, 0) for name in names)
            total["delivered"] = sum(submitted.get(name, 0) for name in names)
            total["reason"] = event["reason"]
            exact &= (total["submitted"] == total["presented"] + total["discarded"] + total["unknown"] == total["delivered"]
                      and total["presented"] <= total["heard"] <= total["presented"] + total["unknown"]
                      and (event["reason"] == "disconnected" or total["unknown"] == total["discarded"] == 0))
            grants.append(total)
            names = []
    exact &= bool(grants) and not names and not located["unexplained_samples"]
    exact &= not any(event["event"] == "late_start" for event in bench.events)
    exact &= bool(bench.options.inject) or all(located["captured_samples"])  # the route change took place
    limit("accounting", exact, grants=grants, unheard_frames=missing,
          captured_samples=located["captured_samples"], unexplained_samples=located["unexplained_samples"])

    beyond = {name: round(ns / MS, 1) for name, ns in hold.items() if ns > CAP_MS * MS}
    limit("hold_cap", all(name.startswith("beyond_cap") for name in beyond), max_ms=CAP_MS,
          worst_ms=round(max((ns for name, ns in hold.items() if not name.startswith("beyond_cap")), default=0) / MS, 1))
    cpu = {key: round(max(part[key] for part in bench.cpu), 2) for key in bench.cpu[0]}
    limit("source_cpu", cpu["source"] <= CPU_PERCENT, percent_of_one_core=cpu, max_percent=CPU_PERCENT)
    return {
        "verdict": "pass" if all(x["verdict"] == "pass" for x in limits.values()) else "fail",
        "limits": limits,
        # Section 4.3: past the 700 ms cap is a measured failure until the owner approves otherwise (#247).
        "beyond_cap": {"verdict": "counted_failure" if beyond else "not_reached", "hold_ms": beyond},
        # The recording alone gives up to about 0.2 s. More means that this machine stalled the source.
        "worst_steady_arrival_ms": round(late / MS, 1),
        "holds": schedule.holds,
        # The daemon's own cycles stopped. That is the machine or PipeWire, not the transport.
        "graph_standstills_ms": [e["ms"] for e in bench.events if e["event"] == "standstill"],
        "worst_capture_lag_ms": located["worst_callback_lag_ms"],
        "not_judged": NOT_JUDGED,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("program", type=Path)
    parser.add_argument("--transport", choices=("socket", "pipewire"), required=True)
    parser.add_argument("--seconds", type=int, default=0, help="steady playback of a long run")
    parser.add_argument("--trace", choices=("r1", "r4", "r6"), default="r4", help="recorded arrival pattern")
    parser.add_argument("--depth-ms", type=int, default=120, help="mixer buffer")
    parser.add_argument("--window", type=int, default=4, help="AAP credits per role; with 1 the prototype cannot keep up, as it returns a credit once heard")
    parser.add_argument("--block", type=int, default=8192, help="largest PCM block in bytes")
    parser.add_argument("--quantum", type=int, default=0, help="force the graph's cycle, in frames")
    parser.add_argument("--inject", choices=("schedule", "loss", "drift"),
                        help="check the judge: succeed only if it fails this fault and nothing else")
    parser.add_argument("--keep", type=Path, help="keep the raw files in this new directory")
    options = parser.parse_args()
    options.program = options.program.resolve()
    if options.seconds < 0 or (options.inject and options.seconds):
        parser.error("--seconds takes a positive duration, and not with --inject")
    if "AAB_USER_BUS" not in os.environ:
        os.environ["AAB_USER_BUS"] = os.environ.get("DBUS_SESSION_BUS_ADDRESS", "none")
        os.execvp("dbus-run-session", ["dbus-run-session", "--", sys.executable, "-B", *sys.argv])

    root = Path(tempfile.mkdtemp(prefix="aab-"))  # mode 0700
    bench = None
    try:
        with open(root / "log", "w", encoding="utf-8") as log:
            bench = Bench(options, root, log)
            located = bench.play()
        result = score(bench, located)
    except (Blocked, OSError, subprocess.SubprocessError) as error:
        print(json.dumps({"verdict": "not_run", "reason": str(error),
                          "log": (root / "log").read_text(errors="replace")[-2000:]}))
        return 2
    finally:
        if bench:
            bench.close()
        if options.keep:
            options.keep.mkdir(parents=True)
            for file in (*root.glob("*.csv"), *root.glob("capture.*"), root / "log"):
                shutil.copy(file, options.keep)
        shutil.rmtree(root)
    settings = {key: getattr(options, key) for key in ("transport", "trace", "depth_ms", "window", "block", "quantum", "seconds")}
    print(json.dumps({**settings, "inject": options.inject, **result}, indent=1))
    if options.inject:
        failed = {name for name, x in result["limits"].items() if x["verdict"] == "fail"}
        expected = {"schedule": [{"schedule_error"}], "loss": [{"accounting"}],
                    "drift": [{"drift"}, {"drift", "schedule_error"}]}[options.inject]
        return 0 if failed in expected else 1
    return 0 if result["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main())
