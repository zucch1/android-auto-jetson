#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for the aa-qa-* programs, the test grantor and the machine's tools (host tests only).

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
ATTEMPT = 1.5  # seconds one wireless attempt lasts; 15 on the real receiver
HOTSPOT, BLUETOOTH_OFF, HANDS_FREE = HOME / "hotspot", HOME / "bluetooth-off", HOME / "hands-free"
BONDS = HOME / "helper-run/state/managed-bonds"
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
    store = Path(sys.argv[sys.argv.index("--store-dir") + 1]) / "approved-phones.json"
    radio = any(word.startswith("--test-managed-radio=") for word in sys.argv)
    if radio and "--ap-channel 44" not in " ".join(sys.argv):
        sys.exit("the channel is not the policy's")
    with state() as s:
        incarnation = s.get("incarnation", 0) + 1
        s.clear()
        s.update(incarnation=incarnation, barrier=1, generation=1, screen=0, number=0, visible=True, attached=0,
                 count=0, retiring=0, session=0, selected=0, projection=0, touches=0, signals=[], prompt=0, ended=0,
                 profile="automatic", stream="", wide=False, restart=False,
                 store=str(store), approved=store.exists(), wifi="idle", wifi_grant=0, bluetooth="idle",
                 bluetooth_grant=0, attempt=0, transport="wired", revoked={}, missed=0)
    say({"event": "ready", "state": "pairing_only"})
    worker, probed, crashed, touches, ticks = None, False, False, 0, 0
    turn, others_done = None, False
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
                crashed = True
            if radio:
                wireless(s)
            wanted = s["selected"] and s["transport"] == "wired" and s["approved"] and (not s["barrier"] or "barrier_leaks" in FAULTS)
            if "autostart" in FAULTS and s["approved"] and not s["barrier"]:
                wanted = True
            ends = s["transport"] == "wireless" and s["session"] and (s["restart"] or not s["selected"])
            if ends or worker and (not wanted or s["restart"] or "new_session_on_crash" in FAULTS and crashed):
                crashed = False
                if worker:
                    worker.terminate()
                    worker.wait()
                worker, s["session"] = None, 0
                detach(s)
                if ends and s["restart"]:
                    s["attempt"] = time.monotonic()
                    say({"event": "wireless_admission"})
                elif ends:
                    radio_free(s)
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
            if not unknown:
                turn = None
            elif not probed and turn is None:
                # One device after the other, by port. Those that are no phone answer "none".
                turn = list((HOME / "usb").glob("*/serial")) if not others_done else []
            if turn is not None and not probed and ticks % 15 == 0:
                say({"event": "enrol_probe"})
                if turn:
                    turn.pop()
                    others_done = True
                    say({"event": "enrol_probe_result", "result": "none", "code": "transport_unavailable"})
                else:
                    probed, turn = True, None
                    say({"event": "enrol_probe_result", "result": "refused"})
                    s["prompt"] += 1
                    s["signals"].append(f"PairingRequest request={s['prompt']} outcome=none")
            if "ask_again" in FAULTS and s.pop("said_no", False):
                probed = False
            for _ in range(s["touches"] - touches):
                say({"event": "input_forwarded", "ok": "true"})
            touches = s["touches"]
            if s["session"] and ticks % 5 == 0 and not ("sound_stops" in FAULTS and not s["visible"]):
                if s["transport"] == "wireless":
                    s["sound"] = s.get("sound", 0) + 2048
                else:
                    say({"event": "audio_chunks", "count": ticks})
            if "receiver_dies" in FAULTS and worker and ticks > 60:
                os._exit(9)
    if worker:
        worker.terminate()
        worker.wait()


def bonded(address):
    return BONDS.exists() and address in BONDS.read_text()


def radio_free(s):
    HOTSPOT.unlink(missing_ok=True)
    s["wifi"] = "granted" if s["wifi_grant"] else "idle"


def wireless(s):
    """One attempt per StartSession: announced at its start, and over after its time is up."""
    if s["selected"] and s["transport"] == "wireless" and not s["session"] and not s["attempt"]:
        s["attempt"], s["wifi"] = time.monotonic(), "acquiring"
        HOTSPOT.touch()
        say({"event": "ready", "state": "waiting_for_consumer"})
        say({"event": "wireless_admission"})
    if not s["attempt"]:
        return
    if "plug_ends_wait" in FAULTS and USB.exists():
        s["attempt"], s["selected"] = 0, 0
        return radio_free(s)
    s["wifi"], lasted = "active", time.monotonic() - s["attempt"]
    # Faults of the first attempts after a revoke.
    phase = "ap_activation" if "hotspot_fails" in FAULTS else "phone_handoff"
    slow = {"hotspot_fails": 1, "slow_phone": 1, "phone_hangs_up": 1, "wifi_stuck": 1, "phone_never_comes": 9}
    if s["revoked"] and s.setdefault("slow", max([0, *(slow.get(name, 0) for name in FAULTS)])):
        if lasted > ATTEMPT:
            s["slow"] -= 1
            s["attempt"], s["selected"] = 0, 0
            if "phone_hangs_up" in FAULTS:
                print("aa-wireless-receiver: wireless link retired: transport_closed", file=sys.stderr, flush=True)
            else:
                say({"event": "wireless_admission_expired", "reason": "attempt_deadline", "phase": phase})
            if "wifi_stuck" not in FAULTS:  # a failed attempt ends the grant too
                s["wifi_grant"] = 0
                radio_free(s)
        return
    if lasted > 0.3 and HANDS_FREE.exists() and not BLUETOOTH_OFF.exists() and bonded("AA:BB:CC:DD:EE:01"):
        s["attempt"] = 0
        s["count_sessions"] = s["session"] = s.get("count_sessions", 0) + 1
        s["stream"] = s["profile"] if s["profile"] != "automatic" else FULL_HD if s["wide"] else HD
        say({"event": "diag", "kind": "session_state_changed", "session": s["session"], "to_state": "active"})
    elif lasted > ATTEMPT:
        s["attempt"], s["selected"] = 0, 0
        say({"event": "wireless_admission_expired", "reason": "no_bluetooth_link", "phase": "bluetooth_link"})
        s["wifi_grant"] = 0
        radio_free(s)


def fields(s):
    radio = {f"{kind}.{field}": s[key] for kind in ("wifi", "bluetooth")
             for field, key in (("state", kind), ("grant", f"{kind}_grant"))}
    released = not (s["screen"] or s["retiring"] or s["session"] or HOTSPOT.exists())
    outcome = "released" if released else "revoking"
    if s["missed"] and time.monotonic() < s["missed"] + 0.4:
        outcome = "unproven" if time.monotonic() > s["missed"] else "revoking"
    return {"barrier": s["barrier"], "barrier.outcome": outcome, "barrier.unproven": "", **radio,
            "screen.gate": "open" if gate(s) else "closed", "screen.grant": s["screen"] or s["ended"],
            "audio.ungranted.media": s.get("sound", 0), "screen.attachment": s["attached"], "screen.retiring_attachment": s["retiring"]}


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
    if word == "grant" and words[1] != "screen":
        if stale or s["barrier"] or s[words[1]] != "idle":
            return "err grant ipc_stale_state"
        s["number"] += 1
        s[words[1]], s[f"{words[1]}_grant"] = "granted", s["number"]
        return f"ok grant resource={words[1]} grant={s['number']}"
    if word == "revoke":
        s["revoked"][words[2]] = time.monotonic() + ("late_proof" in FAULTS and int(words[3]) / 1000 + 0.3)
        s["selected"], s["attempt"] = 0, 0
        if s["session"]:
            s["session"] = 0
            detach(s)
        if words[1] == "bluetooth" and "drops_hands_free" in FAULTS:
            HANDS_FREE.unlink()
        if words[1] == "bluetooth" and "bluez_hangs" in FAULTS:
            (HOME / "bluez-hung").touch()
        if words[1] == "bluetooth" and "phone_stays_away" not in FAULTS:
            (HOME / "refused").touch()
        s[words[1]], s[f"{words[1]}_grant"] = "idle", 0
        radio_free(s)
        return "ok revoke state=revoking"
    if word == "get-grant":
        return "ok get-grant state=" + ("released" if time.monotonic() >= s["revoked"][words[2]] else "revoking")
    if word in ("lookup", "adopt"):
        phones = json.loads(Path(s["store"]).read_text())["phones"] if s["approved"] else []
        known = next((one["phone_id"] for one in phones if one["identity"].get("bond_address") == words[1]), 0)
        if word == "lookup":
            return f"ok lookup phone_id={known}"
        if known or bonded(words[1]) or s["bluetooth"] != "granted":
            return "err adopt session_illegal_transition"
        phones.append({"phone_id": 9, "identity": {"kind": "wireless", "bond_address": words[1], "adapter": words[2]}})
        Path(s["store"]).write_text(json.dumps({"schema_version": 2, "next_phone_id": 10, "phones": phones}))
        BONDS.write_text(words[1])
        s["approved"] = True
        return "ok adopt phone_id=9"
    if word == "grant":
        if stale or s["barrier"] or s["screen"] or s["retiring"]:
            return "err grant ipc_stale_state"
        s["number"] += 1
        s["screen"] = s["number"]
        return f"ok grant resource=screen grant={s['number']}"
    if word == "start":
        s["selected"], s["transport"] = int(words[2]), words[1]
        if s["selected"] and words[1] == "wireless" and s["wifi"] != "granted":
            s["selected"] = 0
            return "err start ipc_stale_state"
        s["projection"] += 1
        return "ok start"
    if word == "release-all":
        if not s["barrier"]:
            s["generation"] += 1
            s["barrier"] = s["generation"]
        s["ended"], s["screen"] = s["screen"] or s["ended"], 0
        s["selected"] = s["attempt"] = 0
        for kind in ("wifi", "bluetooth"):
            s[kind], s[f"{kind}_grant"] = "idle", 0
        if "late_proof" in FAULTS:
            s["missed"] = time.monotonic() + int(words[1]) / 1000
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
        if "slow_disk" in FAULTS:
            s["saving"] = 2
            return "err yes trust_approval_pending"
    if word == "outcome" and s.get("saving"):
        s["saving"] -= 1
        return "ok outcome value=pending"
    if word == "outcome":
        return "ok outcome value=" + ("not_durable" if "not_durable" in FAULTS else "approved")
    return f"ok {word}"


def display():
    say({"event": "ready"})
    if "--video-path=gpu_zero_copy" in sys.argv:
        say({"event": "gpu_zero_copy_runtime"})
    frames, attached, wanted, open_before, back = 0, 0, True, False, 0
    for lines in commands():
        if "display_dies" in FAULTS and frames > 20:
            os._exit(9)
        with state() as s:
            if attached and s["attached"] != attached:
                # Like the real one: unavailable, then attached again by its own receiver poll.
                attached, back = 0, time.monotonic() + 0.3
                say({"event": "display_error", "code": "transport_closed"})
            if wanted and not attached and time.monotonic() > back and s["session"] and not s["attached"]:
                s["count"] += 1
                attached = s["attached"] = s["count"]
                s["ui"] = os.getpid()
            opened = gate(s)
            if "no_new_picture" in FAULTS and s["session"] > 1:
                pass  # the new phone session is up, but nothing of it is ever decoded
            elif opened or "decode_hidden" in FAULTS and s["session"]:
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
                    say({"event": "status", "state": "projecting" if attached else "unavailable" if wanted else "idle", "frames_presented": frames, "awaiting_idr": False,
                         "frames_painted": frames, "render_ok": True, "request": line.split()[1]})


def worker():
    parent = int(os.environ.get("FAKE_PARENT", os.getppid()))
    while os.getppid() == parent:  # the real one also ends with its supervisor
        time.sleep(0.05)


def helper():
    """Refuses a policy others can read, and takes the hotspot down only when it may end by itself."""
    if (HOME / "helper-run/ap.conf").stat().st_mode & 0o077:
        sys.exit("system-helper: invalid ap.conf; explicitly confirm jurisdiction")
    signal.signal(signal.SIGTERM, lambda *_: (HOTSPOT.unlink(missing_ok=True), sys.exit(0)))
    while True:
        if (HOME / "refused").exists():
            (HOME / "refused").unlink()
            print("system-helper: wireless_refused count=1", file=sys.stderr, flush=True)
        time.sleep(0.05)


def helpers():
    """This test's helpers. Processes come and go while /proc is read."""
    found = []
    for entry in Path("/proc").glob("[0-9]*"):
        with contextlib.suppress(OSError):
            if ((entry / "comm").read_text().strip() == "aa-qa-helper" and
                    f"FAKE_DIR={HOME}".encode() in (entry / "environ").read_bytes().split(b"\0")):
                found.append(int(entry.name))
    return found


def tool(words):
    """The system tools and the hands-free tool. Returns the exit status."""
    line = " ".join([NAME, *words])
    with open(os.environ["SHIM_LOG"], "a") as log:
        log.write(line + "\n")

    def is_there(name):
        return int(not (HOME / name).exists())
    if NAME == "sudo":
        return root(words[1:])
    if NAME == "pgrep":
        return int(not helpers())
    if line.startswith("pw-cli create-node"):
        (HOME / "sink").write_text(line.split("node.name=")[1].split()[0])
    elif line.startswith("pw-cli destroy aa_managed_qa_"):
        (HOME / "sink").unlink(missing_ok=True)
    elif NAME == "pw-dump":
        sink = {"id": 42, "type": "PipeWire:Interface:Node",
                "info": {"props": {"node.name": (HOME / "sink").read_text()}}} if (HOME / "sink").exists() else None
        print(json.dumps([{"id": 0, "type": "PipeWire:Interface:Core"}, *([sink] if sink else [])]))
    elif line.startswith("systemctl --user is-active"):
        return is_there("installed-receiver")
    elif line == "systemctl is-active --quiet display-manager":
        return is_there("desktop")
    elif line.startswith("systemctl is-active"):
        return is_there("helper")
    elif line == "busctl --list tree org.bluez":
        print("/org/bluez/hci0\n/org/bluez/hci0/dev_AA_BB_CC_DD_EE_01\n/org/bluez/hci0/dev_AA_BB_CC_DD_EE_02")
    elif NAME == "busctl" and "Adapter1" in line and (HOME / "bluez-hung").exists():
        return 1
    elif NAME == "busctl":
        phone = words[2].endswith("_01")
        print({"Address": 's "AA:BB:CC:DD:EE:FF"', "Alias": "s \"Test\\'s phone\"" if phone else 's "Other"',
               "Trusted": "b false", "Connected": f"b {str(phone and not BLUETOOTH_OFF.exists()).lower()}"}.get(words[4], "b true"))
    elif line.startswith("nmcli -t"):
        up = is_there("uplink") == 0
        print("GENERAL.STATE:100 (connected)\nGENERAL.CON-UUID:u-1\nIP4.ADDRESS[1]:192.0.2.5/24\n"
              "IP4.GATEWAY:192.0.2.1\nIP4.DNS[1]:192.0.2.1" if up else "GENERAL.STATE:30 (disconnected)")
    elif line == "iw dev":
        print("type AP" if HOTSPOT.exists() else "type managed")
    elif line.startswith("ip -o addr"):
        print("3: wlan0    inet 192.0.2.5/24 brd 192.0.2.255 scope global wlan0")
    elif NAME == "aa-hfp-link":
        # `status` answers in text and always ends with 0, as the real tool.
        if words[0] == "connect":
            if BLUETOOTH_OFF.exists():
                return 1
            HANDS_FREE.touch()
        elif words[0] == "disconnect":
            HANDS_FREE.unlink(missing_ok=True)
        up = HANDS_FREE.exists() and not BLUETOOTH_OFF.exists()
        print(f"HFP={'up' if up else 'down'} Connected=b true (source=journal pw=absent)")
    elif NAME != "resolvectl":
        return 1
    return 0


def root(words):
    line = " ".join(words)
    if (HOME / "no-sudo").exists():
        return 1
    if words[0] == "cat":  # a file only root can read
        os.chmod(words[1], 0o600)
        try:
            print(Path(words[1]).read_text(), end="")
        finally:
            os.chmod(words[1], 0)
    elif words[0] == "install":
        words = [word for word in words if word not in ("-o", "-g", "root")]
        return subprocess.run(words).returncode
    elif words[0] in ("tee", "rm"):
        return subprocess.run(words, stdout=subprocess.DEVNULL).returncode
    elif words[0] == "pkill":
        for pid in helpers():
            os.kill(pid, getattr(signal, "SIG" + words[1][1:]))
    elif words[0] == "/usr/bin/python3":  # a proof program of the installation mode
        return subprocess.run(words).returncode
    elif words[0].endswith("aa-qa-helper"):
        os.execv(words[0], words)
    elif line.startswith("systemctl stop"):
        (HOME / "helper").unlink()
    elif line.startswith("systemctl start"):
        if (HOME / "helper-broken").exists():
            return 1
        (HOME / "helper").touch()
    elif "disconnect" in words:
        (HOME / "uplink").unlink(missing_ok=True)
    elif words[0] == "nmcli" and "up" in words:
        if HOTSPOT.exists():
            return 1
        (HOME / "uplink").touch()
    return 0


ROLES = {"aa-qa-helper": helper, "aa-qa-receiver": receiver, "aa-test-grantor": grantor, "aa-qa-display": display, "aa-qa-worker": worker}
if __name__ == "__main__":
    if NAME == "aa-qa-display":
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    if NAME not in ROLES:
        sys.exit(tool(sys.argv[1:]))
    ROLES[NAME]()
