#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Executable-level QA for the SHIPPED aa-dummy-display (task 24 gate round 2).

Cases:
  replay  (F1): the shipped binary's real event loop pumps and renders the
                replay fixture - the pump timer must live across app.exec().
  flow    (F4): start projection -> render -> input -> stop against the
                runnable aa-test-receiver over a private bus (also F2: the
                D-Bus state transitions run WITHOUT the autostart flag).
  absent  (F5): receiver-absent runs (with and without the autostart flag)
                assert no helper process/request and no AP/network change
                via PATH-shim recorder + route snapshot sentinels.
  reattach (#214): a display launched before the receiver survives a restart,
                reports unavailable, and retries rejected registrations at
                most once per second before autostarting on the new receiver.
  paced (#85): the receiver's --pace mode sends on schedule and loops the fixture.
  owner-swap: the bus hands the name directly to a queued replacement. The
                interactive display reattaches and waits for F5.
  owner-signal-burst: a broadcast burst leaves the live projection intact.
  owner-bus-restart: the display reconnects after the session bus is replaced.
  stalled (gate r3 F1): an UNPACED 401-key burst against a same-UID input
                endpoint that accepts but never reads must never starve the
                GUI - a fresh status reply and F6 stop completion must both
                land within their deadlines during the burst, with the typed
                backpressure result and the delivery-failure count asserted.
  stopfail (PR #36 F5/F6): a rejected/lost stop - the receiver stops answering
                mid-projection (SIGSTOP fault injection, no production seam
                touched) - exposes stop_failed plus the TYPED error through
                the F6 status, and F5 must issue no second remote
                StartProjection (proven by the receiver's drained call log).
  stopreject (PR #36 gate): the shipped-executable REJECTED-stop case - the
                test-only scripted-receiver MODE (aa-test-receiver --mode
                reject-first-stop) rejects the FIRST StopProjection with a
                typed error and still reports the same consumer projecting on
                GetState: F6 exposes stop_failed plus the TYPED rejection in
                status/stderr with the decode helper retained, F5 must issue
                no second remote StartProjection, and the accepted stop retry
                lands idle with the widget error cleared.
"""

import argparse
import json
import os
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import ExitStack

TIMEOUT = 120.0
HELPER_STUBS = ("aa-system-helper", "nmcli", "iw", "busctl", "ip", "hostapd", "dnsmasq")
ROUTE_SNAPSHOT = ("/proc/net/route", "/proc/net/ipv6_route", "/proc/net/dev")


class Driver:
    def __init__(self, argv, env=None):
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, bufsize=1, env=env)
        self.events = []
        self.taken = set()
        self.lock = threading.Lock()
        self.reader = threading.Thread(target=self._pump, daemon=True)
        self.reader.start()

    def _pump(self):
        for line in self.proc.stdout:
            try:
                obj = json.loads(line.rstrip("\n"))
            except ValueError:
                continue
            with self.lock:
                self.events.append(obj)

    def send(self, command):
        self.proc.stdin.write(command + "\n")
        self.proc.stdin.flush()

    def await_output(self, predicate, timeout=TIMEOUT):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                events = list(self.events)
            for index, obj in enumerate(events):
                if index in self.taken:
                    continue
                if predicate(obj):
                    self.taken.add(index)
                    return obj
            time.sleep(0.05)
        raise AssertionError("timed out waiting for output")

    def await_event(self, kind, timeout=TIMEOUT):
        return self.await_output(lambda o: o.get("event") == kind, timeout)

    def await_status(self, predicate, timeout=TIMEOUT):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.send("status")
            try:
                return self.await_output(
                    lambda o: o.get("event") == "status" and predicate(o), 2.0)
            except AssertionError:
                continue
        raise AssertionError("timed out waiting for status predicate")

    def stop(self, quit_command=True):
        if self.proc.poll() is None:
            if quit_command:
                try:
                    self.send("quit")
                except (BrokenPipeError, OSError):
                    pass
            else:
                self.proc.terminate()
        try:
            self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=10)
        self.reader.join(timeout=5)
        return self.proc.returncode


def route_snapshot():
    # Routing tables plus interface NAMES only: /proc/net/dev byte counters
    # churn with unrelated host traffic and would false-positive.
    out = {}
    for path in ROUTE_SNAPSHOT[:2]:
        with open(path, "rb") as handle:
            out[path] = handle.read()
    with open(ROUTE_SNAPSHOT[2], "r", encoding="utf-8") as handle:
        names = [line.split(":")[0].strip() for line in handle if ":" in line]
    out[ROUTE_SNAPSHOT[2]] = tuple(names)
    return out


def make_path_shim(directory):
    os.makedirs(directory, exist_ok=True)
    record = os.path.join(directory, "invocations.log")
    for name in HELPER_STUBS:
        stub = os.path.join(directory, name)
        with open(stub, "w", encoding="utf-8") as handle:
            handle.write(f'#!/bin/sh\necho "$0 $@" >> "{record}"\nexit 127\n')
        os.chmod(stub, 0o755)
    return record


def start_receiver(args, runtime, mode=None, env=None):
    video = os.path.join(runtime, "android-auto-receiver", "video.sock")
    input_sock = os.path.join(runtime, "android-auto-receiver", "input.sock")
    argv = [args.receiver, "--video-socket", video, "--input-socket", input_sock,
            "--fixture", args.fixture]
    if mode is not None:
        argv += ["--mode", mode]
    proc = Driver(argv, env=env)
    try:
        proc.await_event("ready")
    except AssertionError:
        proc.stop(False)
        raise
    return proc, video, input_sock


def drain_stderr(driver):
    """Whatever the process has written to stderr so far (non-blocking)."""
    fd = driver.proc.stderr.fileno()
    chunks = []
    while True:
        ready, _, _ = select.select([fd], [], [], 0)
        if not ready:
            break
        chunk = os.read(fd, 4096)
        if not chunk:
            break
        chunks.append(chunk.decode("utf-8", errors="replace"))
    return "".join(chunks)


def await_stderr(driver, text, timeout=TIMEOUT):
    """Wait for text on stderr.

    The display writes stdout and stderr from separate threads, so a status
    line can arrive before the diagnostic for the same change.
    """
    deadline = time.monotonic() + timeout
    seen = drain_stderr(driver)
    while text not in seen and time.monotonic() < deadline:
        time.sleep(0.05)
        seen += drain_stderr(driver)
    assert text in seen, f"missing on stderr: {text!r}; got {seen!r}"


def start_display(args, video, input_sock, autostart, env, decoder_backend: str | None = None):
    argv = [args.display, "--test-only-control-stdin", "--video-socket", video,
            "--input-socket", input_sock]
    if args.decode_worker:
        argv.append("--decode-worker")
    if autostart:
        argv.append("--test-only-autostart")
    if decoder_backend is not None:
        argv += ["--decoder-backend", decoder_backend]
    proc = Driver(argv, env=env)
    try:
        proc.await_event("ready")
    except AssertionError:
        proc.stop(False)
        raise
    return proc


def case_replay(args):
    """F1: the shipped event loop pumps and renders without any manual pump."""
    for backend in ("automatic", "software", "nvidia"):
        result = subprocess.run(
            [args.display, "--test-only-control-stdin", "--decoder-backend", backend],
            input="quit\n", capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, (backend, result)
        events = [json.loads(line) for line in result.stdout.splitlines()]
        assert any(event.get("event") == "ready" for event in events), (backend, events)
    # The test-only margins command answers err without a projecting
    # receiver and for malformed edges, and the loop keeps running (#335).
    result = subprocess.run([args.display, "--test-only-control-stdin"],
                            input="margins 0 0 640 0\nmargins 0 0 x 0\nmargins 0 0\nquit\n",
                            capture_output=True, text=True, timeout=15)
    assert result.returncode == 0, result
    replies = [event for event in map(json.loads, result.stdout.splitlines()) if "cmd" in event]
    assert replies == [{"event": "err", "cmd": "margins"}, {"event": "err", "cmd": "margins"},
                       {"event": "err", "cmd": "unknown"}, {"event": "ok", "cmd": "quit"}], replies
    # The test-only description command (#221 phase 4) answers err without
    # a receiver that advertises display.description.
    result = subprocess.run([args.display, "--test-only-control-stdin"],
                            input="description density=240\ndescription density\nquit\n",
                            capture_output=True, text=True, timeout=15)
    assert result.returncode == 0, result
    replies = [event for event in map(json.loads, result.stdout.splitlines()) if "cmd" in event]
    assert replies == [{"event": "err", "cmd": "description"}, {"event": "err", "cmd": "description"},
                       {"event": "ok", "cmd": "quit"}], replies
    # The new options admit capabilities at startup; the legacy flag above
    # intentionally defers decoder admission until projection starts.
    capabilities = subprocess.run([args.display, "--list-video-capabilities"], capture_output=True,
                                  text=True, timeout=15)
    assert capabilities.returncode == 0, capabilities
    by_codec = {entry["codec"]: entry for entry in map(json.loads, capabilities.stdout.splitlines())}
    assert set(by_codec) == {"h264", "h265", "vp9", "av1"}
    h264 = by_codec["h264"]
    nvidia_installed = any(entry["name"] == "nvv4l2decoder" and entry["installed"] for entry in h264["elements"])
    rows = (
        ("--decoder", "hardware", None if h264["hardware"] else "channel_decode_unavailable", None),
        ("--presentation", "gpu", "not yet implemented" if nvidia_installed else "not available on this host",
         None if nvidia_installed else "zerocopy"),
        ("--presentation", "zerocopy", "config_invalid: zerocopy requires --decoder hardware", "nvv4l2decoder"),
        ("--media-thread", "worker", "not yet implemented", None),
    )
    for option, value, expected, forbidden in rows:
        result = subprocess.run([args.display, option, value, "--check-pipeline"],
                                capture_output=True, text=True, timeout=15)
        if expected is None:
            assert result.returncode == 0 and result.stdout == "pipeline_available\n", result
        else:
            assert result.returncode == 2 and expected in result.stderr, (option, value, result)
        if forbidden:
            assert forbidden not in result.stderr, result
    automatic = subprocess.run([args.display,"--decoder","auto","--check-pipeline"],capture_output=True,text=True,timeout=15)
    assert automatic.returncode == 0, automatic
    # Library stdio text (the Jetson NVIDIA codec puts() "Opening in BLOCKING
    # MODE" on every nvv4l2decoder probe) must stay off the JSON stdout and must
    # not block the display when stderr is a full pipe nobody reads.
    stalled_read, stalled_write = os.pipe()
    try:
        os.set_blocking(stalled_write, False)
        try:
            while os.write(stalled_write, b"j" * 4096):
                pass
        except BlockingIOError:
            pass
        os.set_blocking(stalled_write, True)
        for argv, stdin in (([args.display, "--list-video-capabilities"], ""),
                            ([args.display, "--decoder", "auto", "--check-pipeline"], ""),
                            ([args.display, "--decoder", "auto", "--test-only-control-stdin"], "quit\n")):
            try:
                result = subprocess.run(argv, input=stdin, stdout=subprocess.PIPE, stderr=stalled_write,
                                        text=True, timeout=15)
            except subprocess.TimeoutExpired as expired:
                raise AssertionError(("DISPLAY_BLOCKED_ON_STALLED_STDERR", argv)) from expired
            assert result.returncode == 0, (argv, result)
            lines = result.stdout.splitlines()
            if "--check-pipeline" in argv:
                assert lines == ["pipeline_available"], (argv, lines)
            else:
                assert lines and all(json.loads(line) is not None for line in lines), (argv, lines)
    finally:
        os.close(stalled_read)
        os.close(stalled_write)
    for values in (["unknown"], [""], [], ["--help"]):
        result = subprocess.run(
            [args.display, "--decoder-backend", *values],
            capture_output=True, text=True, timeout=15)
        assert result.returncode == 2, (values, result)
        assert result.stderr.startswith("aa-dummy-display: "), (values, result)
        assert "usage: aa-dummy-display" in result.stderr, (values, result)
    with tempfile.TemporaryDirectory(prefix="aa-exec-replay-") as runtime, ExitStack() as children:
        receiver, video, input_sock = start_receiver(args, runtime)
        children.callback(receiver.stop, False)
        display = start_display(args, video, input_sock, True, os.environ.copy(),
                                decoder_backend="software")
        children.callback(display.stop)
        status = display.await_status(lambda s: s.get("frames_presented") == 90)
        assert status["state"] == "projecting", status
        assert status["helper_started"] is True, status
        assert status["render_ok"] is True and status["render_width"] == 1280, status
        # Issue #76: the cumulative decode-loss counters are part of the status
        # and stay zero on a clean replay.
        for key in ("frames_lost_retention", "frames_lost_capacity", "frames_lost_eos",
                    "frames_discarded_awaiting_idr"):
            assert status[key] == 0, (key, status)
        assert status["awaiting_idr"] is False, status
        assert display.stop() == 0
        assert receiver.stop(False) == 0


def case_paced(args):
    """#85 PR 9: --pace loops the fixture at the profile's rate, and each access
    unit's timestamp is the time it is due."""
    for extra in (["--pace", "1280x720@30:h264"], ["--duration-ms", "1000"],
                  ["--pace", "1280x720@30:h264", "--duration-ms", "0"]):
        refused = subprocess.run([args.receiver, "--video-socket", "v", "--input-socket", "i",
                                  "--fixture", args.fixture, *extra], capture_output=True, timeout=15)
        assert refused.returncode == 2, (extra, refused)
    with tempfile.TemporaryDirectory(prefix="aa-disp-paced-") as runtime, ExitStack() as children:
        os.chmod(runtime, 0o700)
        video, input_sock = os.path.join(runtime, "v.sock"), os.path.join(runtime, "i.sock")
        receiver = Driver([args.receiver, "--video-socket", video, "--input-socket", input_sock,
                           "--fixture", args.fixture, "--pace", "1280x720@30:h264", "--duration-ms", "4000"])
        children.callback(receiver.stop, False)
        receiver.await_event("ready")
        display = Driver([args.display, "--video-path=software", "--video-profiles", "1280x720@30:h264",
                          "--video-socket", video, "--input-socket", input_sock, "--test-only-autostart"])
        children.callback(display.stop, False)
        start = receiver.await_event("pace_started")["start_ns"]
        done = receiver.await_event("video_sent")
        assert (done["offered"], done["connected"]) == (120, True), done
        # 120 units of a 90-unit fixture: it looped.
        sent = [event for event in receiver.events if event["event"] == "video_ipc_send"]
        assert len(sent) == done["units"], done
        for event in sent:
            assert event["timestamp_ns"] == start + event["frame"] * 1_000_000_000 // 30, event
            assert event["observed_ns"] >= event["timestamp_ns"], event
        assert sent[-1]["observed_ns"] - sent[0]["observed_ns"] >= 3_800_000_000, "sent faster than the rate"
        display.await_output(lambda event: event.get("event") == "video_presented"
                             and event["scheduled_ns"] >= start + 3_000_000_000)


def case_reattach(args):
    with tempfile.TemporaryDirectory(prefix="aa-restart-") as runtime, ExitStack() as children:
        video = os.path.join(runtime, "android-auto-receiver", "video.sock")
        input_sock = os.path.join(runtime, "android-auto-receiver", "input.sock")
        display = start_display(args, video, input_sock, True, os.environ.copy(),
                                decoder_backend="software")
        children.callback(display.stop)
        initial = display.await_status(lambda s: s["state"] == "unavailable", timeout=10)
        assert initial["helper_started"] is False, initial

        receiver, _, _ = start_receiver(args, runtime)
        children.callback(receiver.stop, False)
        first = display.await_status(lambda s: s["frames_presented"] == 90, timeout=30)
        assert first["state"] == "projecting" and first["helper_started"], first

        assert receiver.stop(False) == 0
        lost = display.await_status(lambda s: s["state"] == "unavailable"
                                    and s["frames_presented"] == 90, timeout=10)
        assert lost["helper_started"] is False and lost["frames_presented"] == 90, lost

        replacement, _, _ = start_receiver(args, runtime, mode="reject-first-registrations")
        children.callback(replacement.stop, False)
        resumed = display.await_status(lambda s: s["frames_presented"] == 180, timeout=30)
        assert resumed["state"] == "projecting" and resumed["helper_started"], resumed
        replacement.await_output(lambda e: e.get("event") == "call"
                                 and e.get("member") == "StartProjection", timeout=10)
        with replacement.lock:
            calls = [e for e in replacement.events if e.get("event") == "call"]
        attach_calls = [e for e in calls if e["member"] in
                        ("RegisterConsumer", "SetDisplayViewport", "StartProjection")]
        assert [e["member"] for e in attach_calls] == ["RegisterConsumer"] * 3 + [
            "SetDisplayViewport", "StartProjection"], attach_calls
        attempts = [e["monotonic_ns"] for e in attach_calls[:3]]
        assert all(b - a >= 1_000_000_000 for a, b in zip(attempts, attempts[1:])), attempts
        assert display.stop() == 0
        assert replacement.stop(False) == 0


def case_owner_swap(args):
    with tempfile.TemporaryDirectory(prefix="aa-swap-") as runtime, ExitStack() as children:
        old_runtime = os.path.join(runtime, "old")
        os.mkdir(old_runtime, 0o700)
        receiver, _, _ = start_receiver(args, old_runtime)
        children.callback(receiver.stop, False)
        # The receiver fixture checks that its RequestName reply is IN_QUEUE.
        # The daemon then hands the name directly from the old owner to it.
        replacement, video, input_sock = start_receiver(args, runtime, mode="queue-for-owner")
        children.callback(replacement.stop, False)
        display = start_display(args, video, input_sock, False, os.environ.copy())
        children.callback(display.stop)
        display.await_status(lambda s: s["state"] == "idle", timeout=10)
        receiver.await_output(lambda e: e.get("event") == "state" and e["consumer"] != 0,
                              timeout=10)

        assert receiver.stop(False) == 0
        replacement.await_output(lambda e: e.get("member") == "SetDisplayViewport", timeout=10)
        idle = display.await_status(lambda s: s["state"] == "idle", timeout=10)
        assert idle["helper_started"] is False and idle["frames_presented"] == 0, idle
        with replacement.lock:
            calls = [e["member"] for e in replacement.events if e.get("event") == "call"]
        # Read-only 1.2.0 feature detection after attach (GetCapabilities, and
        # ListPhones when advertised) is allowed; the control sequence is exact.
        queries = {"GetCapabilities", "GetExtendedCapabilities", "ListPhones"}
        assert [c for c in calls if c not in queries] == ["RegisterConsumer", "SetDisplayViewport"], calls
        assert calls.count("GetCapabilities") <= 1, calls

        display.send("start")
        replacement.await_output(lambda e: e.get("member") == "StartProjection", timeout=10)
        resumed = display.await_status(lambda s: s["frames_presented"] == 90, timeout=20)
        assert resumed["state"] == "projecting" and resumed["helper_started"], resumed
        assert display.stop() == 0
        assert replacement.stop(False) == 0


def case_owner_signal_burst(args):
    with tempfile.TemporaryDirectory(prefix="aa-burst-") as runtime, ExitStack() as children:
        receiver, video, input_sock = start_receiver(args, runtime)
        children.callback(receiver.stop, False)
        display = start_display(args, video, input_sock, True, os.environ.copy())
        children.callback(display.stop)
        display.await_status(lambda s: s["state"] == "projecting", timeout=10)
        # Ensure the entire burst is queued before the next display poll.
        display.proc.send_signal(signal.SIGSTOP)
        try:
            for _ in range(48):
                subprocess.run(["dbus-send", "--session", "--type=signal", "/org/custom/AndroidAutoReceiver",
                                "org.custom.AndroidAutoReceiver1.DiagnosticEvent",
                                "string:info", "string:burst", "uint64:0"], check=True, timeout=5)
        finally:
            display.proc.send_signal(signal.SIGCONT)
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            display.send("status")
            status = display.await_event("status", timeout=5)
            assert status["state"] == "projecting" and status["helper_started"], status
        assert display.stop() == 0
        assert receiver.stop(False) == 0


def start_private_bus(address, children):
    bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", f"--address={address}",
                            "--print-address=1"], stdout=subprocess.PIPE, text=True)
    children.callback(bus.stdout.close)
    children.callback(stop_private_bus, bus)
    assert select.select([bus.stdout], [], [], 5)[0], "private bus did not start"
    assert bus.stdout.readline().startswith(address), "private bus did not bind the test address"
    return bus


def stop_private_bus(bus):
    if bus.poll() is None:
        bus.terminate()
        try:
            bus.wait(timeout=5)
        except subprocess.TimeoutExpired:
            bus.kill()
            bus.wait(timeout=5)


def case_owner_bus_restart(args):
    with tempfile.TemporaryDirectory(prefix="aa-bus-") as runtime, ExitStack() as children:
        address = f"unix:path={runtime}/bus"
        env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
        bus = start_private_bus(address, children)
        receiver, video, input_sock = start_receiver(args, runtime, env=env)
        children.callback(receiver.stop, False)
        display = start_display(args, video, input_sock, True, env, decoder_backend="software")
        children.callback(display.stop)
        display.await_status(lambda s: s["frames_presented"] == 90, timeout=20)

        stop_private_bus(bus)
        assert receiver.stop(False) == 0
        lost = display.await_status(lambda s: s["state"] == "unavailable", timeout=10)
        assert lost["helper_started"] is False and lost["frames_presented"] == 90, lost
        display.await_output(lambda e: e.get("event") == "display_error"
                             and e.get("stage") == "watch_receiver"
                             and e.get("code") == "transport_closed", timeout=5)

        # Reuse the socket address and receiver startup order. A new daemon
        # can assign the same unique name to the new receiver.
        start_private_bus(address, children)
        replacement, _, _ = start_receiver(args, runtime, env=env)
        children.callback(replacement.stop, False)
        resumed = display.await_status(lambda s: s["frames_presented"] == 180, timeout=30)
        assert resumed["state"] == "projecting" and resumed["helper_started"], resumed
        assert display.stop() == 0
        assert replacement.stop(False) == 0


def case_flow(args):
    """F4/F2: start -> render -> input -> stop against the runnable receiver."""
    runtime = tempfile.mkdtemp(prefix="aa-exec-flow-")
    try:
        receiver, video, input_sock = start_receiver(args, runtime)
        display = start_display(args, video, input_sock, False, os.environ.copy())
        idle = display.await_status(lambda s: s.get("state") == "idle")
        assert idle["helper_started"] is False, idle

        display.send("start")
        display.await_status(lambda s: s.get("state") == "projecting")
        receiver.await_output(lambda o: o.get("event") == "state"
                              and o.get("projection") == "projecting")

        display.await_status(lambda s: s.get("frames_presented") == 90)
        assert receiver.await_output(lambda o: o.get("event") == "video_sent"
                                     and o.get("units") == 90)["units"] == 90

        display.send("key up press")
        display.send("key up release")
        display.send("key a press")
        display.send("touch down 10 20")
        display.send("touch move 40 50")
        display.send("touch up 40 50")
        expected = [
            {"kind": "key", "keycode": 19, "pressed": True},
            {"kind": "key", "keycode": 19, "pressed": False},
            {"kind": "key", "keycode": 29, "pressed": True},
            {"kind": "touch", "x": 10, "y": 20, "action": "down"},
            {"kind": "touch", "x": 40, "y": 50, "action": "move"},
            {"kind": "touch", "x": 40, "y": 50, "action": "up"},
        ]
        for wanted in expected:
            got = receiver.await_output(lambda o: o.get("event") == "input")
            for key, value in wanted.items():
                assert got.get(key) == value, (wanted, got)

        display.send("stop")
        display.await_status(lambda s: s.get("state") == "idle")
        receiver.await_output(lambda o: o.get("event") == "state"
                              and o.get("projection") == "stopped")
        assert display.stop() == 0
        assert receiver.stop(False) == 0
    finally:
        shutil.rmtree(runtime, ignore_errors=True)


def case_absent(args):
    """F5: receiver absent - no helper process/request, no AP/network op."""
    runtime = tempfile.mkdtemp(prefix="aa-exec-absent-")
    try:
        shim = os.path.join(runtime, "shim")
        record = make_path_shim(shim)
        before = route_snapshot()
        for autostart in (False, True):
            env = os.environ.copy()
            env["PATH"] = shim + os.pathsep + env.get("PATH", "")
            display = start_display(args, os.path.join(runtime, "absent-video.sock"),
                                    os.path.join(runtime, "absent-input.sock"), autostart, env)
            status = display.await_status(lambda s: s.get("state") == "unavailable")
            assert status["helper_started"] is False, status
            assert status["frames_presented"] == 0, status
            assert display.stop() == 0
        assert route_snapshot() == before, "route snapshot changed with no receiver"
        assert not os.path.exists(record) or os.path.getsize(record) == 0, \
            "helper binary was invoked with no receiver"
    finally:
        shutil.rmtree(runtime, ignore_errors=True)


def case_stopfail(args):
    """PR #36 F5/F6: F6 exposes stop_failed + typed error; F5 sends no
    second remote StartProjection.

    The receiver process is frozen with SIGSTOP so the shipped display's real
    StopProjection/GetState exchanges hit the real read timeout - the exact
    never-replying-receiver shape, with no production code seam. SIGCONT at
    the end drains the receiver's queue so its event log proves what did (and
    did not) reach the remote side.
    """
    runtime = tempfile.mkdtemp(prefix="aa-exec-stopfail-")
    try:
        receiver, video, input_sock = start_receiver(args, runtime)
        display = start_display(args, video, input_sock, False, os.environ.copy())
        idle = display.await_status(lambda s: s.get("state") == "idle")
        assert idle["helper_started"] is False, idle

        display.send("start")
        display.await_status(lambda s: s.get("state") == "projecting")
        render = display.await_status(
            lambda s: s.get("frames_presented") == 90
            and s.get("render_ok") is True
            and s.get("render_width") == 1280, timeout=30)
        assert render["state"] == "projecting", render

        # Freeze the receiver: from here the display's contract calls get no
        # reply at all (the BusIo read timeout is the production behavior).
        os.kill(receiver.proc.pid, signal.SIGSTOP)

        # When: F6 requests a stop the receiver never answers.
        display.send("stop")

        # Then: the shipped status exposes stop_failed and the TYPED error
        # (the real read timeout), exactly as the wiring reports it.
        failed = display.await_status(
            lambda s: s.get("state") == "stop_failed"
            and s.get("last_error") == "stop_failed: StopProjection failed (transport_io)",
            timeout=30)
        assert failed["helper_started"] is True, failed

        # When: F5 requests a start while inactivity is unconfirmed.
        display.send("start")

        # Then: the start is rejected LOCALLY (typed illegal-transition, not a
        # remote timeout) and the state stays stop_failed.
        rejected = display.await_status(
            lambda s: s.get("state") == "stop_failed"
            and s.get("last_error")
            == "stop_failed: StartProjection failed (session_illegal_transition)",
            timeout=30)
        assert rejected["state"] == "stop_failed", rejected

        # When: the receiver is resumed and drains its queue.
        os.kill(receiver.proc.pid, signal.SIGCONT)

        # Then: the drained log shows the frozen StopProjection landing - and
        # NEVER a second remote StartProjection (projection is observed
        # exactly once, at the original F5).
        receiver.await_output(
            lambda o: o.get("event") == "state" and o.get("projection") == "stopped",
            timeout=30)
        with receiver.lock:
            states = [o for o in receiver.events if o.get("event") == "state"]
        projected = [o for o in states if o.get("projection") == "projecting"]
        assert len(projected) == 1, states
        assert display.stop() == 0
        assert receiver.stop(False) == 0
    finally:
        # Never leave a SIGSTOPped receiver behind on a failed assertion.
        if "receiver" in locals() and receiver.proc.poll() is None:
            try:
                os.kill(receiver.proc.pid, signal.SIGCONT)
                receiver.stop(False)
            except (ProcessLookupError, OSError):
                pass
        if "display" in locals():
            display.stop()
        shutil.rmtree(runtime, ignore_errors=True)


def case_stopreject(args):
    """PR #36 gate: the shipped-executable REJECTED-stop case.

    The test-only scripted-receiver MODE (aa-test-receiver --mode
    reject-first-stop) answers the wire contract like the
    DummyDisplayStopRecovery controller tests: the FIRST StopProjection is
    REJECTED with a typed error while GetState keeps reporting the same
    consumer still projecting, and the stop retry is accepted (GetState then
    reports stopped). No production code seam is touched.
    """
    runtime = tempfile.mkdtemp(prefix="aa-exec-stopreject-")
    try:
        receiver, video, input_sock = start_receiver(args, runtime,
                                                     mode="reject-first-stop")
        display = start_display(args, video, input_sock, False, os.environ.copy())
        idle = display.await_status(lambda s: s.get("state") == "idle")
        assert idle["helper_started"] is False, idle

        display.send("start")
        display.await_status(lambda s: s.get("state") == "projecting")
        render = display.await_status(
            lambda s: s.get("frames_presented") == 90
            and s.get("render_ok") is True
            and s.get("render_width") == 1280, timeout=30)
        assert render["state"] == "projecting", render

        # When: F6 requests a stop the scripted receiver REJECTS with a typed
        # error while GetState still reports the same consumer projecting.
        display.send("stop")

        # Then: the shipped status exposes stop_failed and the TYPED
        # rejection, in status AND stderr, with the decode helper retained.
        failed = display.await_status(
            lambda s: s.get("state") == "stop_failed"
            and s.get("last_error")
            == "stop_failed: StopProjection failed (session_illegal_transition)",
            timeout=30)
        assert failed["helper_started"] is True, failed
        assert failed["frames_presented"] == 90, failed
        await_stderr(display, "stop_failed: StopProjection failed (session_illegal_transition)", timeout=30)
        # The one reconcile GetState answered "same consumer still projecting"
        # (a different/zero consumer would have reconciled to unavailable).
        receiver.await_output(
            lambda o: o.get("event") == "call" and o.get("member") == "GetState"
            and o.get("projection") == "projecting" and o.get("consumer") == 1,
            timeout=30)

        # When: F5 requests a start while inactivity is unconfirmed.
        display.send("start")

        # Then: the start is rejected LOCALLY (typed illegal-transition, not a
        # remote call) and the state stays stop_failed.
        rejected = display.await_status(
            lambda s: s.get("state") == "stop_failed"
            and s.get("last_error")
            == "stop_failed: StartProjection failed (session_illegal_transition)",
            timeout=30)
        assert rejected["state"] == "stop_failed", rejected

        # Then: EXACTLY ONE remote StartProjection reached the receiver (the
        # original F5 - never a second one from the rejected retry).
        with receiver.lock:
            starts = [o for o in receiver.events
                      if o.get("event") == "call" and o.get("member") == "StartProjection"]
        assert len(starts) == 1, starts

        # When: the stop retry is accepted (second StopProjection succeeds and
        # GetState reports stopped).
        display.send("stop")

        # Then: the display lands idle with the widget error cleared.
        recovered = display.await_status(
            lambda s: s.get("state") == "idle" and s.get("last_error") == ""
            and s.get("frames_presented") == 90, timeout=30)
        assert recovered["helper_started"] is True, recovered
        receiver.await_output(
            lambda o: o.get("event") == "state" and o.get("projection") == "stopped",
            timeout=30)

        # The drained call log: both stops reached the receiver, one start.
        with receiver.lock:
            calls = [o.get("member") for o in receiver.events if o.get("event") == "call"]
        assert calls.count("StartProjection") == 1, calls
        assert calls.count("StopProjection") == 2, calls

        assert display.stop() == 0
        assert receiver.stop(False) == 0
    finally:
        if "display" in locals():
            display.stop()
        shutil.rmtree(runtime, ignore_errors=True)


def case_stalled(args):
    """Gate r3 F1: an unpaced 401-key burst never starves status or F6 stop."""
    runtime = tempfile.mkdtemp(prefix="aa-exec-stalled-")
    listener = None
    acceptor = None
    held = []
    stop_accept = threading.Event()
    try:
        # A same-UID SOCK_SEQPACKET endpoint that accepts but never reads.
        stalled = os.path.join(runtime, "stalled-input.sock")
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        listener.bind(stalled)
        listener.listen(16)

        def accept_held():
            listener.settimeout(0.2)
            while not stop_accept.is_set():
                try:
                    conn, _ = listener.accept()
                except (socket.timeout, OSError):
                    continue
                held.append(conn)

        acceptor = threading.Thread(target=accept_held, daemon=True)
        acceptor.start()

        receiver, video, _ = start_receiver(args, runtime)
        display = start_display(args, video, stalled, False, os.environ.copy())
        idle = display.await_status(lambda s: s.get("state") == "idle")
        assert idle["helper_started"] is False, idle

        display.send("start")
        display.await_status(lambda s: s.get("state") == "projecting")

        # Rendering completes while the input endpoint is already stalled.
        render = display.await_status(
            lambda s: s.get("frames_presented") == 90
            and s.get("render_ok") is True
            and s.get("render_width") == 1280, timeout=30)
        assert render["state"] == "projecting", render

        # UNPACED 401-key burst (the gate r3 reproduction size): no pacing and
        # never abandoned at the first drop. The status and F6 stop commands
        # ride the same unpaced stream, so both dispatch while the burst is
        # processed and the endpoint stays stalled.
        for index in range(401):
            display.send("key a press" if index % 2 == 0 else "key a release")
        display.send("status")
        display.send("stop")

        # Fresh status responsiveness during the burst: sent+dropped==401 can
        # only hold once all 401 events were dispatched, so a stale reply
        # cannot match; the render probe proves the render path is alive.
        fresh = display.await_output(
            lambda o: o.get("event") == "status"
            and o.get("input_sent", 0) + o.get("input_dropped", 0) == 401,
            timeout=5.0)
        assert fresh["input_last_error"] == "transport_queue_full", fresh
        assert fresh["input_dropped"] >= 1, fresh
        assert fresh["input_sent"] >= 1, fresh
        assert fresh["render_ok"] is True and fresh["render_width"] == 1280, fresh

        # F6 stop completes and reaches idle within the existing deadline
        # while the endpoint is still stalled (the idle+count predicate
        # cannot match any pre-stop status).
        stopped = display.await_status(
            lambda s: s.get("state") == "idle" and s.get("input_dropped", 0) >= 1,
            timeout=10)
        assert stopped["input_last_error"] == "transport_queue_full", stopped

        assert display.stop() == 0
        assert receiver.stop(False) == 0
    finally:
        stop_accept.set()
        if acceptor is not None:
            acceptor.join(timeout=5)
        for conn in held:
            conn.close()
        if listener is not None:
            listener.close()
        shutil.rmtree(runtime, ignore_errors=True)


def case_diagnostics(args: argparse.Namespace) -> None:
    """Bound bootstrap errors and give each actual factory attempt fresh credit."""
    with tempfile.TemporaryDirectory(prefix="aa-exec-diagnostics-") as runtime, ExitStack() as children:
        env = os.environ.copy()
        env["XDG_RUNTIME_DIR"] = runtime
        video = os.path.join(runtime, "missing-video.sock")
        input_sock = os.path.join(runtime, "missing-input.sock")
        if args.case != "diagnostics-bootstrap":
            receiver, _, input_sock = start_receiver(args, runtime)
            children.callback(receiver.stop, False)
        if args.case == "diagnostics-factory":
            plugins = os.path.join(runtime, "empty-plugins")
            os.mkdir(plugins)
            env.update(GST_PLUGIN_SYSTEM_PATH_1_0=plugins, GST_PLUGIN_PATH_1_0=plugins,
                       GST_REGISTRY_1_0=os.path.join(runtime, "registry.bin"))
            early = subprocess.run([args.display, "--decoder", "software", "--check-pipeline"],
                                   capture_output=True, text=True, env=env, timeout=15)
            assert early.returncode == 2 and "channel_decode_unavailable" in early.stderr, early
            assert "h264parse" in early.stderr, early
        # Exercise the original lazy factory seam even though new options
        # now refuse missing plugins before attachment.
        display = start_display(args, video, input_sock, False, env,
                                decoder_backend="software" if args.case == "diagnostics-factory" else None)
        children.callback(display.stop)
        if args.case == "diagnostics-bootstrap":
            # Given no receiver, no request can invoke the helper factory.
            for command in ["start"] * 8 + ["start", "stop"] * 16:
                display.send(command)
            display.send("status")
            status = display.await_event("status", timeout=10)
            assert status["state"] == "unavailable" and not status["helper_started"], status
            assert display.stop() == 0
            errors = [event for event in display.events if event.get("event") == "display_error"]
            print(f"bootstrap commands=40 errors={len(errors)}", flush=True)
            assert 1 <= len(errors) <= 4, errors
        else:
            code = ("channel_decode_unavailable" if args.case == "diagnostics-factory"
                    else "transport_unavailable")
            for attempt in range(2):
                # When the same failure occurs in two distinct factory attempts.
                with display.lock:
                    offset = len(display.events)
                display.send("start")
                display.send("status")
                status = display.await_event("status", timeout=15)
                assert status["state"] == "idle" and not status["helper_started"], status
                assert code in status["last_error"], status
                with display.lock:
                    errors = [event for event in display.events[offset:]
                              if event.get("event") == "display_error"]
                print(f"{args.case} attempt={attempt + 1} errors={len(errors)}", flush=True)
                assert errors == [{"event": "display_error", "stage": "start", "code": code}], errors
                receiver.await_output(lambda event: event.get("event") == "state"
                                      and event.get("projection") == "stopped", timeout=10)
            assert display.stop() == 0
            assert receiver.stop(False) == 0
            assert not [event for event in receiver.events
                        if event.get("event") == "video_accepted"], receiver.events
        for event in errors:
            assert set(event) == {"event", "stage", "code"}, event


def case_sigterm(args):
    """#90 review 4: the runners' normal stop (SIGTERM) drains the telemetry log.

    The shipped display, projecting the replay, must exit cleanly on SIGTERM
    with `telemetry_complete` as the last telemetry record, so a healthy run is
    never BLOCKED by a missing completion proof.
    """
    with tempfile.TemporaryDirectory(prefix="aa-exec-sigterm-") as runtime, ExitStack() as children:
        receiver, video, input_sock = start_receiver(args, runtime)
        children.callback(receiver.stop, False)
        display = start_display(args, video, input_sock, True, os.environ.copy(),
                                decoder_backend="software")
        children.callback(display.stop)
        display.await_status(lambda s: s.get("frames_presented", 0) > 0)
        display.proc.send_signal(signal.SIGTERM)
        try:
            code = display.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            raise AssertionError("display did not exit on SIGTERM")
        display.reader.join(timeout=5)
        assert code == 0, (code, drain_stderr(display))
        with display.lock:
            events = list(display.events)
        assert events and events[-1] == {"event": "telemetry_complete"}, events[-5:]
        assert sum(1 for e in events if e.get("event") == "telemetry_complete") == 1, events[-5:]


def case_worker_fault(args):
    kind = args.case
    mode = {"slow-stop": "slow", "slow-quit": "slow", "open-wedge": "open", "warm-wedge": "warm"}[kind]
    with tempfile.TemporaryDirectory(prefix="aa-exec-decode-fault-") as runtime, ExitStack() as children:
        receiver, video, input_sock = start_receiver(args, runtime)
        children.callback(receiver.stop, False)
        marker = os.path.join(runtime, "decode-marker")
        env = dict(os.environ, LD_PRELOAD=args.fault_shim, AA_TEST_DECODE_FAULT=mode,
                   AA_TEST_DECODE_MARKER=marker)
        display = start_display(args, video, input_sock, False, env, decoder_backend="software")
        children.callback(display.stop)
        display.await_status(lambda status: status["state"] == "idle")
        display.send("start")

        if kind == "open-wedge":
            display.await_output(lambda event: event == {
                "event": "display_error", "stage": "start", "code": "channel_decode_timeout"
            }, timeout=30)
            # Give the outstanding open its one-second quarantine grace.
            time.sleep(1.1)
        else:
            display.await_status(lambda status: status["frames_presented"] == 90)
            if kind == "slow-quit":
                assert display.stop() == 0
                return
            if kind == "slow-stop":
                display.send("stop")
                display.await_status(lambda status: status["state"] == "idle")
                until = time.monotonic() + 5
                while not os.path.exists(marker) and time.monotonic() < until:
                    time.sleep(0.05)
                assert os.path.exists(marker), "the delayed decoder teardown did not return"
                assert display.proc.poll() is None
                assert display.stop() == 0
                return
            with open(marker, "w", encoding="utf-8"):
                pass
            display.await_output(lambda event: event == {
                "event": "display_error", "stage": "pump", "code": "channel_decode_timeout"
            }, timeout=10)
            display.await_status(lambda status: status["state"] == "idle", timeout=10)

        assert display.proc.poll() is None, "the first worker fault must leave the display running"
        display.send("start")
        display.await_output(lambda event: event == {
            "event": "display_error", "stage": "start", "code": "restart_required"
        }, timeout=10)
        assert display.proc.wait(timeout=10) == 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--display", required=True)
    parser.add_argument("--receiver", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--decode-worker", action="store_true")
    parser.add_argument("--fault-shim")
    parser.add_argument("--case", required=True,
                        choices=("replay", "flow", "absent", "stalled", "stopfail",
                                 "stopreject", "diagnostics-bootstrap", "diagnostics-factory",
                                 "diagnostics-connect", "sigterm", "reattach", "paced",
                                 "owner-swap", "owner-signal-burst", "owner-bus-restart",
                                 "slow-stop", "slow-quit", "open-wedge", "warm-wedge"))
    args = parser.parse_args()
    {"replay": case_replay, "flow": case_flow, "absent": case_absent,
     "stalled": case_stalled, "stopfail": case_stopfail,
     "stopreject": case_stopreject, "diagnostics-bootstrap": case_diagnostics,
     "diagnostics-factory": case_diagnostics, "diagnostics-connect": case_diagnostics,
     "sigterm": case_sigterm, "reattach": case_reattach, "paced": case_paced,
     "owner-swap": case_owner_swap, "owner-signal-burst": case_owner_signal_burst,
     "owner-bus-restart": case_owner_bus_restart,
     "slow-stop": case_worker_fault, "slow-quit": case_worker_fault,
     "open-wedge": case_worker_fault, "warm-wedge": case_worker_fault}[args.case](args)
    print(f"PASS: {args.case}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
