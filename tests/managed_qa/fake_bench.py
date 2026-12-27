#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for the aa-qa-* programs and the test grantor (host tests only).

Started under each program's name. The processes share one state file and follow
the managed rules just closely enough for the runner to judge them. A name in
FAKE_FAULTS makes them break one rule.
"""
import contextlib
import fcntl
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

HOME = Path(os.environ["FAKE_DIR"])
FAULTS = set(filter(None, os.environ.get("FAKE_FAULTS", "").split(",")))
USB = HOME / "usb/1-1/idVendor"
NAME = Path(sys.argv[0]).name
FULL_HD, HD, SD = "1920x1080@60:h264", "1280x720@30:h264", "800x480@30:h264"


@contextlib.contextmanager
def state():
    kept = HOME / "state.json"
    with open(HOME / "state.lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        now = json.loads(kept.read_text()) if kept.exists() else {}
        yield now
        # Whole or not at all: the runner kills these programs at any moment.
        kept.with_suffix(".new").write_text(json.dumps(now))
        kept.with_suffix(".new").replace(kept)


def say(line):
    print(line if isinstance(line, str) else json.dumps(line, separators=(",", ":")), flush=True)


def commands():
    """Lines typed to this process, without waiting."""
    os.set_blocking(0, False)
    pending = b""
    while True:
        try:
            chunk = os.read(0, 4096)
            if not chunk:
                return
            pending += chunk
        except BlockingIOError:
            pass
        *lines, pending = pending.split(b"\n")
        yield [line.decode() for line in lines]
        time.sleep(0.01)


def gate(s):
    return bool(s["screen"] and s["visible"] and s["attached"] and not s["retiring"] and s["session"])


def detach(s):
    if s["attached"]:
        s["retiring"], s["attached"] = (0 if "no_confirm" in FAULTS else s["attached"]), 0


def receiver():
    store = Path(sys.argv[sys.argv.index("--store-dir") + 1])
    with state() as s:
        incarnation = s.get("incarnation", 0) + 1
        s.clear()
        s.update(incarnation=incarnation, barrier=1, generation=1, screen=0, number=0, visible=True, attached=0,
                 count=0, retiring=0, session=0, selected=0, projection=0, touches=0, signals=[], prompt=0, ended=0,
                 profile="automatic", stream="", wide=False, restart=False,
                 approved=(store / "approved-phones.json").exists())
    say({"event": "ready", "state": "pairing_only"})
    worker, probed, touches, ticks = None, False, 0, 0
    running = [True]
    signal.signal(signal.SIGTERM, lambda *_: running.__setitem__(0, False))
    while running[0]:
        time.sleep(0.02)
        ticks += 1
        with state() as s:
            if not USB.exists():
                probed = False
            if s["attached"] and not Path(f"/proc/{s['ui']}").exists():
                detach(s)
            wanted = s["selected"] and s["approved"] and (not s["barrier"] or "barrier_leaks" in FAULTS)
            if "autostart" in FAULTS and s["approved"] and not s["barrier"]:
                wanted = True
            if worker and (not wanted or s["restart"] or "new_session_on_crash" in FAULTS and s["retiring"]):
                worker.terminate()
                worker.wait()
                worker, s["session"] = None, 0
                detach(s)
                say({"event": "stopping"})
                if s["restart"]:
                    say({"event": "settings_restart"})
                    s["restart"] = False
                    if "state_changed" in FAULTS:
                        s["signals"].append("StateChanged projection=stopped")
            if wanted and not worker and USB.exists():
                worker = subprocess.Popen([Path(sys.argv[0]).parent / "aa-qa-worker", "--store", store],
                                          stdin=subprocess.DEVNULL, env={**os.environ, "FAKE_PARENT": str(os.getpid())})
                s["count_sessions"] = s["session"] = s.get("count_sessions", 0) + 1
                s["stream"] = s["profile"] if s["profile"] != "automatic" else FULL_HD if s["wide"] else HD
                say({"event": "connecting"})
                say({"event": "active", "startup_ms": 1})
            unknown = USB.exists() and not s["approved"] and (not s["barrier"] or "early_probe" in FAULTS)
            if unknown and not probed:
                probed = True
                say({"event": "enrol_probe"})
                say({"event": "enrol_probe_result", "result": "refused"})
                s["prompt"] += 1
                s["signals"].append(f"PairingRequest request={s['prompt']} outcome=none")
            if "ask_again" in FAULTS and s.pop("said_no", False):
                probed = False
            for _ in range(s["touches"] - touches):
                say({"event": "input_forwarded", "ok": "true"})
            touches = s["touches"]
            if worker and ticks % 5 == 0 and not ("sound_stops" in FAULTS and not s["visible"]):
                say({"event": "audio_chunks", "count": ticks})
            if "receiver_dies" in FAULTS and worker and ticks > 60:
                os._exit(9)
    if worker:
        worker.terminate()
        worker.wait()


def fields(s):
    released = not (s["screen"] or s["retiring"] or s["session"])
    return {"barrier": s["barrier"], "barrier.outcome": "released" if released else "revoking",
            "screen.gate": "open" if gate(s) else "closed", "screen.grant": s["screen"] or s["ended"],
            "screen.attachment": s["attached"], "screen.retiring_attachment": s["retiring"]}


def grantor():
    with state() as s:
        incarnation = s["incarnation"]
        if s["barrier"] == 0:
            s["generation"] += 1
            s["barrier"] = s["generation"]
    say("ok registered consumer_id=1")
    for lines in commands():
        for line in lines:
            if line == "wait-signal 200":
                time.sleep(0.1)
            with state() as s:
                say(answer(s, incarnation, line.split()))


def answer(s, incarnation, words):
    word, stale = words[0], incarnation != s["incarnation"]
    if word == "resources":
        return "ok resources " + " ".join(f"{key}={value}" for key, value in fields(s).items())
    if word == "attached":
        here = s["approved"] and USB.exists()
        if here:
            say("ok phone phone_id=7 transport=wired")
        return f"ok attached count={int(here)}"
    if word == "resume":
        if stale:
            return "err resume ipc_stale_incarnation"
        if int(words[1] if len(words) > 1 else s["barrier"]) != s["barrier"] and "old_resume" not in FAULTS:
            return "err resume ipc_stale_state"
        s["barrier"] = 0
        return "ok resume"
    if word == "grant":
        if stale or s["barrier"] or s["screen"] or s["retiring"]:
            return "err grant ipc_stale_state"
        s["number"] += 1
        s["screen"] = s["number"]
        return f"ok grant resource=screen grant={s['number']}"
    if word == "start":
        s["selected"] = int(words[2])
        s["projection"] += 1
        return "ok start"
    if word == "release-all":
        if not s["barrier"]:
            s["generation"] += 1
            s["barrier"] = s["generation"]
        s["ended"], s["screen"] = s["screen"] or s["ended"], 0
        s["selected"] = 0
        return f"ok release-all barrier={s['barrier']} outcome=revoking"
    if word == "confirm-screen-retired":
        s["retiring"] = 0
        return "ok confirm-screen-retired"
    if word == "visible":
        s["visible"] = words[1] == "yes"
        return "ok visible"
    if word == "video":
        return f"ok video projection={s['projection']} effective.profile={s['stream'] if s['session'] else ''}"
    if word == "video-profile":
        s["profile"] = words[1]
        return "ok video-profile"
    if word == "video-support":
        s["wide"] = "no_full_hd" not in FAULTS
        return "ok video-support"
    if word in ("apply", "report-path"):
        s["wide"] = False
        s["restart"] = "no_restart" not in FAULTS
        s["projection"] += "new_projection" in FAULTS
        return "ok apply outcome=applying" if word == "apply" else "ok report-path"
    if word == "wait-signal":
        return "ok signal member=" + s["signals"].pop(0) if s["signals"] else "err wait-signal timeout"
    if word == "no":
        s["said_no"] = True
    if word == "yes":
        s["approved"] = True
    if word == "outcome":
        return "ok outcome value=" + ("not_durable" if "not_durable" in FAULTS else "approved")
    return f"ok {word}"


def display():
    say({"event": "ready"})
    if "--video-path=gpu_zero_copy" in sys.argv:
        say({"event": "gpu_zero_copy_runtime"})
    frames, attached, wanted, open_before = 0, 0, True, False
    for lines in commands():
        with state() as s:
            if attached and s["attached"] != attached:
                attached = 0
                say({"event": "display_error", "code": "transport_closed"})
            if wanted and not attached and s["session"] and not s["attached"]:
                s["count"] += 1
                attached = s["attached"] = s["count"]
                s["ui"] = os.getpid()
            opened = gate(s)
            if opened or "decode_hidden" in FAULTS and s["session"]:
                # A picture that stands still sends only the keyframe of each open.
                frames += "still_picture" not in FAULTS or not open_before
            open_before = opened
            for line in lines:
                if line.startswith("touch") and (opened or "touch_hidden" in FAULTS):
                    s["touches"] += 1
                elif line == "stop":
                    wanted, attached = False, 0
                    detach(s)
                elif line == "start":
                    wanted = True
                elif line.startswith("status"):
                    say({"event": "status", "state": "projecting", "frames_presented": frames, "awaiting_idr": False,
                         "frames_painted": frames, "render_ok": True, "request": line.split()[1]})


def worker():
    while os.getppid() == int(os.environ["FAKE_PARENT"]):  # the real one also ends with its supervisor
        time.sleep(0.05)


ROLES = {"aa-qa-receiver": receiver, "aa-test-grantor": grantor, "aa-qa-display": display, "aa-qa-worker": worker}
if __name__ == "__main__":
    if NAME == "aa-qa-display":
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    ROLES[NAME]()
