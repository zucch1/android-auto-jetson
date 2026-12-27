# SPDX-License-Identifier: GPL-3.0-or-later
"""Android Auto's proofs for a switch of the installation mode (test installations only).

mode.py provisions this file as retire-helper and retire-receiver and runs both
as root while it holds the installation: retire-OWNER NONCE managed|standalone.
Every claim is read from the machine at that moment. Nothing is changed, so a
rerun starts from nothing. `--check` instead prints what each claim finds now,
without a switch and without a proof. docs/installation-modes.md has the evidence.
"""
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import pwd
import re
import stat
import subprocess
import sys
import time

ROOT = Path("/")
CONFIG = "etc/android-auto-receiver"
PATH = "/usr/sbin:/usr/bin:/sbin:/bin"
BUDGET = 20.0  # seconds for all tools together; mode.py allows 30 for the program
DBUS, NM, BLUEZ = "org.freedesktop.DBus", "org.freedesktop.NetworkManager", "org.bluez"
HELPER = "org.custom.AndroidAutoSystemHelper"
AP_UUID = "589c713e-9d8b-452a-9e53-f1f4289ee035"     # src/helper/nm/Platform.hpp
AP_TABLE = "aa_receiver_ap"                          # src/helper/nm/Commands.cpp
AA_PROFILE = "4de17a00-52cb-11e6-bdf4-0800200c9a66"  # src/helper/bluez_adapter/Platform.hpp
AA_CHANNEL = "8"                                     # src/helper/bluez_adapter/Hfp.cpp
STATE = ".local/state/android-auto-receiver"          # the receiver unit's %S/android-auto-receiver
SOCKETS = ("/android-auto-receiver/video.sock", "/android-auto-receiver/input.sock")
COUNTS = ("sound_decoded", "sound_stretched", "sound_handed_over", "sound_trimmed", "sound_compressed",
          "sound_discarded", "sound_packets_undecoded", "pictures_dropped", "input_dropped")
TIME_WAIT = "06"  # both sides closed the connection
deadline = float("inf")


class Unproven(Exception):
    """A plain reason. It never quotes a tool, whose output can name a phone or a network."""


def require(ok, why):
    if not ok:
        raise Unproven(why)


def tool(name, *args, **environment):
    try:
        return subprocess.run([name, *args], stdin=subprocess.DEVNULL, capture_output=True, check=True,
                              timeout=max(0.1, deadline - time.monotonic()),
                              env={"PATH": PATH, "LC_ALL": "C", **environment}).stdout.decode()
    except (OSError, subprocess.SubprocessError):
        raise Unproven(f"{args[-1] if name == 'setpriv' else name} failed or did not answer") from None


def text(relative):
    return (ROOT / relative).read_text()


def table(relative, header):
    """The rows of a /proc/net table, without its header."""
    first, *rows = text(relative).splitlines()
    require(first.split()[:1] == [header], "a kernel socket table has an unknown layout")
    return [row.split() for row in rows]


# ---- what both programs need ---------------------------------------------------
def fenced():
    """mode.py published `switching` and holds the lock that every Android Auto program shares."""
    try:
        switching = text(CONFIG + "/mode.conf") == "switching\n"
    except (OSError, ValueError):
        switching = False
    require(switching, "no mode switch is in progress")
    fd = os.open(ROOT / CONFIG, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except BlockingIOError:
        return
    finally:
        os.close(fd)
    raise Unproven("nobody holds the installation, so Android Auto could still be running")


def policy():
    """The hotspot's interface and projection port, as the helper reads them."""
    fields = text(CONFIG + "/ap.conf").split()
    require(len(fields) in (5, 6) and fields[0] == "v1" and fields[3] == "jurisdiction-confirmed" and
            re.fullmatch(r"[A-Za-z0-9_-]{1,15}", fields[1]) and re.fullmatch(r"[0-9]{4,5}", fields[4]),
            "ap.conf is not a confirmed hotspot policy")
    return fields[1], int(fields[4])


def bus(destination, path, interface, member, *args):
    return json.loads(tool("busctl", "--system", "--json=short", "call", destination, path, interface, member,
                           *args))["data"]


def owned(name):
    answer, = bus(DBUS, "/org/freedesktop/DBus", DBUS, "NameHasOwner", "s", name)
    require(answer in (True, False), "the system bus gave an unknown answer")
    return answer


@contextmanager
def pinned(name, title):
    """The unique name of a service, which must be the same one after the body."""
    def owner():
        require(owned(name), f"{title} is not running, so its state cannot be read")
        unique, = bus(DBUS, "/org/freedesktop/DBus", DBUS, "GetNameOwner", "s", name)
        return unique
    before = owner()
    yield before
    require(owner() == before, f"{title} restarted during the check")


# ---- retire-helper -------------------------------------------------------------
def connections(*only):
    """The UUIDs of NetworkManager's connections, unsaved ones included."""
    found = tool("nmcli", "-t", "-f", "UUID", "connection", "show", *only).lower().split()
    require(all(re.fullmatch(r"[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}", one) for one in found),
            "NetworkManager's connections could not be read")
    return found


def ap_inactive():
    interface, _ = policy()
    with pinned(NM, "NetworkManager"):
        # Also lists a connection that is still coming up or going down.
        require(AP_UUID not in connections("--active"), "the hotspot is still up, starting or stopping")
        modes, name = {}, None
        for line in tool("iw", "dev").splitlines():
            words = line.split()
            if words[:1] == ["Interface"]:
                name = words[1]
                modes[name] = None
            elif words[:1] == ["type"] and name:
                modes[name] = words[1]
        require(modes.get(interface), "the Wi-Fi interface is missing or its state cannot be read")
        require("AP" not in modes.values(), "the Wi-Fi radio is still in hotspot mode")


def credentials_closed():
    require(not owned(HELPER), "a system helper is still running and can hold hotspot credentials")
    with pinned(NM, "NetworkManager"):
        require(AP_UUID not in connections(), "NetworkManager still keeps the hotspot connection and its password")
    try:
        (ROOT / "var/lib/aa-system-helper/ap.credentials.new").lstat()
    except FileNotFoundError:
        return
    raise Unproven("a change of the hotspot credentials was interrupted (ap.credentials.new is left)")


def firewall_removed():
    listed = json.loads(tool("nft", "-j", "list", "tables"))["nftables"]
    require(any("metainfo" in one for one in listed), "the firewall tables could not be read")
    require(all(one["table"]["name"] != AP_TABLE for one in listed if "table" in one),
            "the hotspot's firewall table is still there")


def bootstrap_closed():
    protocols = [row[0] for row in table("proc/net/protocols", "protocol") if row]
    if "RFCOMM" not in protocols:
        return  # this kernel has no RFCOMM socket at all
    for line in text("sys/kernel/debug/bluetooth/rfcomm").splitlines():
        _, _, _, channel = line.split()  # local and phone address, state, channel
        require(channel != AA_CHANNEL, "a Bluetooth socket of the Android Auto service is still open")


def profile_absent():
    with pinned(BLUEZ, "BlueZ") as owner:
        objects, = bus(owner, "/", DBUS + ".ObjectManager", "GetManagedObjects")
        adapters = [one["org.bluez.Adapter1"] for one in objects.values() if "org.bluez.Adapter1" in one]
        require(adapters, "there is no Bluetooth adapter to read")
        for adapter in adapters:
            require(AA_PROFILE not in [uuid.lower() for uuid in adapter["UUIDs"]["data"]],
                    "BlueZ still offers the Android Auto profile")


# ---- retire-receiver -----------------------------------------------------------
def session_user():
    return pwd.getpwuid(int(text(CONFIG + "/session.uid")))


def streams_closed():
    user = session_user()
    objects = json.loads(tool("setpriv", f"--reuid={user.pw_uid}", f"--regid={user.pw_gid}", "--clear-groups",
                              "pw-dump", XDG_RUNTIME_DIR=f"/run/user/{user.pw_uid}"))
    require(any(one["type"] == "PipeWire:Interface:Core" for one in objects), "PipeWire's state could not be read")
    for one in objects:
        properties = (one.get("info") or {}).get("props") or {}
        stream = str(properties.get("media.class", "")).startswith("Stream/")
        if not stream and one["type"] != "PipeWire:Interface:Client":
            continue
        names = [str(properties[key]) for key in ("application.process.binary", "application.name", "node.name")
                 if properties.get(key)]
        require(names or not stream, "a sound stream does not say whose it is")
        require(not any(name.startswith("aa-") for name in names),
                "an Android Auto program is still connected to the sound server")


@contextmanager
def acting_as(user):
    """With the file rights of this user, who controls every folder on the way to these files."""
    before, groups = (os.geteuid(), os.getegid()), os.getgroups()
    try:
        if before[0] == 0:  # else it may not, and need not
            os.setgroups([])
        os.setegid(user.pw_gid)
        os.seteuid(user.pw_uid)
        yield
    finally:
        os.seteuid(before[0])
        os.setegid(before[1])
        if before[0] == 0:
            os.setgroups(groups)


def written(path, user):
    """A small file of the session user, or None."""
    try:
        with acting_as(user):
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except FileNotFoundError:
        return None
    with open(fd, "rb") as file:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == user.pw_uid and info.st_size <= 4096,
                "a record of the receiver is not a small file of the session user")
        return file.read(4096).decode("ascii")


def last_runs():
    """What each receiver program wrote about its last run (tools/RunRecord.hpp)."""
    user = session_user()
    runs = {}
    for kind in ("wireless", "wired"):
        record = written(ROOT / user.pw_dir.lstrip("/") / STATE / f"last-run-{kind}", user)
        # In memory, so it is there even when the disk took nothing. It ends with the boot or the login.
        started = written(ROOT / f"run/user/{user.pw_uid}/aa-last-run-{kind}", user)
        if record is None and started is None:
            continue  # this program never ran
        require(record is not None, f"the {kind} receiver's last run could not write its record")
        lines = [line.split(" ") for line in record.splitlines()]
        run = dict(lines)
        numbers = ["lost_runs", *(COUNTS if run["state"] == "closed" else ())]
        require(len(run) == len(lines) and run["version"] == "1" and run["state"] in ("open", "closed") and
                re.fullmatch(r"[0-9a-f-]{36}", run["boot"]) and re.fullmatch(r"[0-9a-f]{16}", run["run"]) and
                (run["state"] == "open" or run["sound_tail"] in ("played", "unknown")) and
                all(re.fullmatch(r"[0-9]{1,20}", run[name]) for name in numbers),
                f"the {kind} receiver's record has an unknown layout")
        require(started is None or started.strip() == run["run"],
                f"the {kind} receiver's record is of an older run; its last one could not write")
        runs[kind] = {**run, **{name: int(run[name]) for name in numbers}}
    require(runs, "no receiver run has left a record; start the receiver once and stop it")
    return runs


def unknown(runs, what):
    """What nobody can know any more. It is said, and may pass only when nothing of a run can still be going on."""
    lost = [f"the {what} of the {kind} receiver's last run" for kind, run in runs.items() if run["state"] == "open"]
    if lost:
        streams_closed()
        sockets_closed()
    return lost + [f"the {what} of {run['lost_runs']} earlier {kind} run(s) of its boot"
                   for kind, run in runs.items() if run["lost_runs"]]


def audio_accounted():
    runs = last_runs()
    for kind, run in runs.items():
        require(run["state"] == "open" or
                run["sound_decoded"] + run["sound_stretched"] == run["sound_handed_over"] + run["sound_trimmed"] +
                run["sound_compressed"] + run["sound_discarded"],
                f"the {kind} receiver's sound totals contradict each other")
    return unknown(runs, "sound") + [f"the last sound the {kind} receiver gave to an output that failed"
                                     for kind, run in runs.items() if run.get("sound_tail") == "unknown"]


def focus_retired():
    """A focus message is due only while the phone link is up (resource-handoff.md 2.3), so prove the link gone."""
    for device in (ROOT / "sys/bus/usb/devices").iterdir():
        if (device / "idVendor").exists():
            ids = ":".join((device / name).read_text().strip() for name in ("idVendor", "idProduct"))
            require(not re.fullmatch("18d1:2d0[0-5]", ids), "a phone on USB is still in Android Auto mode; unplug it")
    _, port = policy()
    for name in ("tcp", "tcp6"):
        for row in table("proc/net/" + name, "sl"):
            require(int(row[1].rsplit(":", 1)[1], 16) != port or row[3] == TIME_WAIT,
                    "a connection on the projection port is still open or closing")


def sockets_closed():
    for row in table("proc/net/unix", "Num"):
        require(len(row) < 8 or not row[7].endswith(SOCKETS), "the video or input socket is still open")


def video_input_retired():
    sockets_closed()
    return unknown(last_runs(), "dropped pictures and touches")


CLAIMS = {
    "helper": {"ap-inactive": ap_inactive, "credentials-closed": credentials_closed,
               "firewall-removed": firewall_removed, "bootstrap-closed": bootstrap_closed,
               "profile-absent": profile_absent},
    "receiver": {"streams-closed": streams_closed, "audio-accounted": audio_accounted,
                 "focus-retired": focus_retired, "video-input-retired": video_input_retired},
}


def survey(role):
    """For each claim the reason it is not proven, or None, and what stays unknown although it is."""
    found = {}
    for claim, look in CLAIMS[role].items():
        try:
            found[claim] = None, look() or []
        except Unproven as why:
            found[claim] = why, []
        except (OSError, ValueError, LookupError, TypeError, AttributeError):
            found[claim] = "its evidence could not be read", []
    return found


def prove(role, nonce, target):
    require(re.fullmatch("[0-9a-f]{64}", nonce) and target in ("managed", "standalone"), "wrong arguments")
    fenced()
    found = survey(role)
    for claim, (why, _) in found.items():
        require(not why, f"{claim}: {why}")
    fenced()
    for claim, (_, lost) in found.items():  # beside the proof, whose line is fixed
        for one in lost:
            print(f"retire-{role}: {claim}: unknown: {one}", file=sys.stderr)
    print(nonce, role, *CLAIMS[role])


def check(role):
    found = survey(role)
    for claim, (why, lost) in found.items():
        print(f"{claim}: {f'not clear: {why}' if why else '; '.join(['clear', *('unknown: ' + one for one in lost)])}")
    return int(any(why for why, _ in found.values()))


def main(name, *args):
    global deadline
    deadline = time.monotonic() + BUDGET
    role, args = name.removeprefix("retire-"), list(args)
    if role not in CLAIMS and args:  # run from its source, the role comes last: retire.py --check helper
        role = args.pop()
    try:
        require(role in CLAIMS, "wrong arguments")
        if args == ["--check"]:
            return check(role)
        require(len(args) == 2, "wrong arguments")
        prove(role, *args)
        return 0
    except (Unproven, OSError) as why:
        reason = why if isinstance(why, Unproven) else "the installation could not be read"
        print(f"{name}: {reason}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[0]).name, *sys.argv[1:]))
