#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Loopback bench for the managed audio transport (docs/resource-handoff.md section 4.3).

    bench.py build/host-dev/aa-audio-bench --transport socket|pipewire [--profile wifi|usb] [--seconds N]
    bench.py build/host-dev/aa-audio-bench --judge DIR

A recorded arrival pattern drives the slice 1-3 prototype over one transport into
a native mixer that plays to a private null sink. The sink's monitor is captured
and every sample is matched back to its delivery. Prints one JSON object. Exit
status: 0 every limit has evidence and passed, 1 not so, 2 the bench could not run.
judge.py holds the limits.

Build it with cmake --preset host-dev -DAA_TEST_AUDIO_BENCH=ON and the target
aa-audio-bench. That needs libpipewire-0.3-dev. TMPDIR takes the raw capture,
about 1 GB an hour, and the bench deletes it at the end.

Without --seconds the run takes about a minute, faults included. With it, the
fault round runs before and after that much steady playback.
"""
import argparse
import json
import os
from pathlib import Path
import queue
import resource
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

import judge

ROOT = Path(__file__).resolve().parents[2]
SINKS = ("aab-sink-1", "aab-sink-2")
# What each fault of the judge must make fail, live.
INJECT = {"schedule": "schedule_error", "lifetime": "schedule_error", "loss": "accounting", "mute": "accounting",
          "delay": "drift", "route": "schedule_error"}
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
        return time.clock_gettime((~self.process.pid << 3) | 2)  # clock_getcpuclockid(3)


def run(*argv):
    return subprocess.run(argv, capture_output=True, text=True, timeout=10, check=False)


class Session:
    """A PipeWire daemon of our own with two null sinks. It has no session manager
    and loads no device monitor, so no hardware can appear in it."""

    def __init__(self, root, log, quantum):
        home = root / "home"
        home.mkdir()
        # Nothing inherited is trusted. The bus, like the audio daemon, is our own.
        path = os.environ.get("PATH", os.defpath)
        os.environ.clear()
        os.environ.update(PATH=path, HOME=str(home), DBUS_SESSION_BUS_ADDRESS=f"unix:path={root}/bus",
                          XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(home),
                          XDG_STATE_HOME=str(home), PIPEWIRE_RUNTIME_DIR=str(root),
                          PULSE_SERVER=f"unix:{root}/none")
        self.root, self.daemon = root, None
        self.bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--nopidfile",
                                     f"--address=unix:path={root}/bus"], stderr=log)
        for _ in range(100):
            if (root / "bus").exists():
                break
            time.sleep(0.05)
        self.daemon = Child(["pipewire"], log)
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

    def close(self):
        for process in (self.daemon and self.daemon.process, self.bus):
            if process and process.poll() is None:
                process.kill()
                process.wait()
        if self.daemon:
            self.daemon.thread.join(5)
            self.daemon.process.stdin.close()
            self.daemon.process.stdout.close()

    @staticmethod
    def owner(path):
        """The process that listens on a socket."""
        with socket.socket(socket.AF_UNIX) as probe:
            probe.connect(path)
            return struct.unpack("3i", probe.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0]

    def check_private(self):
        """Refuse to play unless both daemons are ours and ours holds only our null sinks."""
        address = os.environ.get("DBUS_SESSION_BUS_ADDRESS", "")
        ours = address == f"unix:path={self.root}/bus" and self.owner(address.split("=", 1)[1]) == self.bus.pid
        ours = ours and self.owner(f"{os.environ.get('PIPEWIRE_RUNTIME_DIR')}/pipewire-0") == self.daemon.process.pid
        objects = json.loads(run("pw-dump").stdout or "[]")
        kinds = [o["type"].rsplit(":", 1)[-1] for o in objects]
        sinks = []
        for item in objects:
            props = (item.get("info") or {}).get("props") or {}
            if "Sink" in props.get("media.class", "") or "alsa" in json.dumps(props):
                sinks.append((props.get("node.name"), props.get("factory.name")))
        expected = [(name, "support.null-audio-sink") for name in SINKS]
        if not ours or "Device" in kinds or sorted(sinks) != expected:
            raise Blocked(f"the session is not private: own daemons {ours}, {sinks}, {kinds.count('Device')} devices")

    @staticmethod
    def link(source, target):
        """Connect the ports of two nodes in order."""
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
        self.events, self.plan, self.cpu, self.children = [], [], {}, []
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
            for role in judge.RATE:
                self.session.link(f"aab-role-{role}:", f"aab-in-{role}:")
        self.source.wait("granted", 10, self.events)
        time.sleep(0.5)

    def usage(self):
        parts = {"source": self.source, "consumer": self.consumer, "pipewire": self.session.daemon}
        return time.monotonic(), {name: child.cpu_seconds() for name, child in parts.items() if child.process.poll() is None}

    def segment(self, name, roles, length, fault=None):
        planned = {"name": name, "roles": roles, "ms": length, "fault": fault and {"kind": fault[0], "ms": fault[1]}}
        self.plan.append(planned)
        self.source.send(f"segment {name} {roles} {length}")
        self.source.wait("segment_start", 5, self.events)
        before = self.usage()
        if fault:
            time.sleep(1.5)
            # The fault waits until the source knows the schedule and the position.
            self.source.send("arm")
            self.source.wait("armed", 5, self.events)
            kind, value = fault
            at = time.monotonic_ns()
            if kind == "stall":
                self.source.send(f"stall {value}")
                at = self.source.wait("stall", 5)["at"]
            elif kind == "stop":
                self.consumer.process.send_signal(signal.SIGSTOP)
                time.sleep(value / 1000)
                self.consumer.process.send_signal(signal.SIGCONT)
            elif kind == "route":
                self.consumer.send("route 2")
                at = self.consumer.wait("route", 5)["at"]
            elif kind == "kill":
                self.consumer.process.kill()
                self.consumer.process.wait()
                self.consumer.thread.join(5)
                while not self.consumer.events.empty():
                    self.events.append(self.consumer.events.get() or {"event": "end"})
            planned["fault"]["at"] = at
        end = self.source.wait("segment_end", length / 1000 + 20, self.events)
        if end["complete"] == bool(fault and fault[0] == "kill"):
            raise Blocked(f"segment {name} ended unexpectedly")
        after = self.usage()
        self.cpu[name] = {key: 100 * (after[1][key] - before[1][key]) / (after[0] - before[0]) for key in after[1]}
        if fault and fault[0] == "kill":
            self.start_consumer()

    def play(self):
        o = self.options
        self.session.check_private()
        self.capture = self.spawn("capture", self.root)
        for n in (1, 2):
            self.session.link(f"aab-sink-{n}:monitor", f"aab-tap-{n}:")
        self.source = self.spawn("source", self.root, o.transport,
                                 ROOT / f"tests/fixtures/audio/{o.trace}.txt", o.window, o.block, o.profile)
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

    def close(self):
        for child in self.children:
            if child.process.poll() is None:
                child.process.kill()
                child.process.wait()
        self.session.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("program", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--transport", choices=("socket", "pipewire"))
    mode.add_argument("--judge", type=Path, help="rebuild evidence from --keep without playback")
    parser.add_argument("--seconds", type=int, default=0, help="steady playback of a long run")
    parser.add_argument("--profile", choices=tuple(judge.PROFILES), default="wifi",
                        help="wifi uses r4 as recorded, usb assumes r4 scaled to 45 ms peak lateness")
    parser.add_argument("--window", type=int, default=4, help="AAP credits per role; with 1 the prototype cannot keep up, as it returns a credit once heard")
    parser.add_argument("--block", type=int, default=8192, help="largest PCM block in bytes")
    parser.add_argument("--quantum", type=int, default=256, help="force the graph's cycle, in frames")
    parser.add_argument("--inject", choices=tuple(INJECT),
                        help="check the judge: succeed only if it fails this fault")
    parser.add_argument("--keep", type=Path, help="keep the raw files in this new directory")
    options = parser.parse_args()
    options.program = options.program.resolve()
    if options.seconds < 0 or (options.inject and options.seconds):
        parser.error("--seconds takes a positive duration, and not with --inject")
    options.trace = "r4"
    options.depth_ms, _ = judge.PROFILES[options.profile]
    settings = {key: getattr(options, key) for key in ("transport", "profile", "trace", "depth_ms", "window", "block", "quantum", "seconds")}
    settings["long_enough_for_section_4_3"] = options.seconds >= 9000
    if options.judge and (options.keep or options.inject or options.seconds):
        parser.error("--judge takes only the saved directory and program")
    root = Path(tempfile.mkdtemp(prefix="aab-"))  # mode 0700
    bench = None
    (root / "log").touch()
    try:
        if options.judge:
            evidence = json.loads((options.judge / "run.json").read_text())["run"]
            for name in ("capture.idx", "capture.pcm", "packets.csv", "states.csv", "timeline.csv"):
                (root / name).symlink_to((options.judge / name).resolve(strict=True))
        else:
            with open(root / "log", "w", encoding="utf-8") as log:
                bench = Bench(options, root, log)
                bench.play()
            evidence = {"plan": bench.plan, "events": bench.events, "cpu": bench.cpu, "quantum": options.quantum,
                        "inject": options.inject, "settings": settings}
        located = json.loads(subprocess.check_output([options.program, "locate", root]))
        (root / "run.json").write_text(json.dumps({"run": evidence, "located": located}))
        result = judge.score(root, evidence, located)
    except (Blocked, OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(json.dumps({"verdict": "not_run", "reason": str(error),
                          "log": (root / "log").read_text(errors="replace")[-2000:]}))
        return 2
    finally:
        if bench:
            bench.close()
        if options.keep:
            options.keep.mkdir(parents=True)
            for file in (*root.glob("*.csv"), *root.glob("capture.*"), *root.glob("run.json"), root / "log"):
                shutil.copy(file, options.keep)
        shutil.rmtree(root)
    settings = evidence.get("settings", {"settings": "not recorded"})
    peak = {"locate": located["peak_mb"], "judge": resource.getrusage(resource.RUSAGE_SELF).ru_maxrss // 1024}
    print(json.dumps({**settings, "inject": evidence["inject"], **result, "analysis_peak_mb": peak}, indent=1))
    if options.inject:
        failed = {name for name, x in result["limits"].items() if x["verdict"] == "fail"}
        required = {INJECT[options.inject]}
        if options.inject == "route":
            required.add("observed_position")
        return 0 if required == failed else 1
    return 0 if result["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main())
