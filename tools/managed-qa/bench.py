# SPDX-License-Identifier: GPL-3.0-or-later
"""The bench the managed live checks run on (#269): programs, phone and restore.

Everything the runner changes outside its own private directory goes through
Undo, which also writes the commands to OUT/restore.json before the change, so
`managed_qa.py restore` can finish the job if the runner itself is killed.
"""
import contextlib
import ctypes
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time

from judging import Blocked, Failed

INSTALLED = Path("/etc/android-auto-receiver")
RUN = Path("/run/aa-managed-qa")  # where aa-qa-helper reads its policy
USB = Path("/sys/bus/usb/devices")
PROOFS = Path(__file__).resolve().parents[1] / "mode/retire.py"
HFP_TOOL = Path(__file__).resolve().parents[1] / "wireless-qa/aa-hfp-link-test-only.sh"
# Kernel process names (15 characters) that must not be there: another receiver,
# display or bench, or a build that would disturb the run.
RECEIVERS = ("aa-wireless-rec", "aa-wired-receiv", "aa-dummy-displa", "aa-qa-receiver", "aa-qa-worker",
             "aa-qa-helper", "aa-qa-display", "aa-test-grantor", "aa-test-receive", "aa-scripted-pho")
# Longer than an accessory-mode switch, and than the receiver's own 3 s rule.
UNPLUGGED = 4.0
BUILDS = ("ninja", "cmake", "ctest", "cc1plus")
MAC = re.compile(r"(?i)(?<![0-9a-f])(?:[0-9a-f]{2}[:_-]){5}[0-9a-f]{2}(?![0-9a-f])")


def redact(text, secrets=()):
    text = MAC.sub("<address>", text)
    for secret in secrets:
        if secret:
            text = text.replace(secret, "<phone>")
    return text


def command(*argv, timeout=30, **options):
    """Runs a program to its end. A missing program or a timeout is exit 127 or 124."""
    argv = [str(part) for part in argv]
    options.setdefault("stdin", subprocess.DEVNULL if "input" not in options else None)
    if options["stdin"] is None:
        del options["stdin"]
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, **options)
    except FileNotFoundError:
        return subprocess.CompletedProcess(argv, 127, "", f"{argv[0]}: not found")
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(argv, 124, "", f"{argv[0]}: timed out")


def pipewire_node(name):
    """The id of the PipeWire node with this name, or None."""
    try:
        objects = json.loads(command("pw-dump").stdout)
    except ValueError:
        return None
    return next((str(one["id"]) for one in objects if one.get("type") == "PipeWire:Interface:Node" and
                 ((one.get("info") or {}).get("props") or {}).get("node.name") == name), None)


def running(names):
    found = []
    for entry in Path("/proc").glob("[0-9]*/comm"):
        try:
            name = entry.read_text().strip()
        except OSError:
            continue
        if name in names:
            found.append((name, int(entry.parent.name)))
    return found


def wait_for(probe, timeout, what, error=Blocked, step=0.05):
    """Polls until probe() is true and returns its value."""
    end = time.monotonic() + timeout
    while True:
        value = probe()
        if value:
            return value
        if time.monotonic() >= end:
            raise error(f"{what} not seen within {timeout:g} s")
        time.sleep(step)


def read_policy():
    """The hotspot policy: (text, interface, channel or ""). Only root may read ap.conf."""
    path = INSTALLED / "ap.conf"
    shown = command("sudo", "-n", "cat", path)
    if shown.returncode != 0:
        raise Blocked(f"cannot read {path} (root only): it is missing, or sudo needs a password")
    fields = shown.stdout.split()
    if (len(fields) not in (5, 6) or fields[0] != "v1" or fields[3] != "jurisdiction-confirmed" or
            not re.fullmatch(r"[A-Za-z0-9_-]{1,15}", fields[1])):
        raise Blocked(f"{path} is not a confirmed hotspot policy")
    return shown.stdout, fields[1], fields[5] if len(fields) == 6 else ""


# TERM first: only then does the helper take its hotspot and firewall table down.
END_HELPER = """sudo -n pkill -TERM -x aa-qa-helper
for _ in $(seq 100); do pgrep -x aa-qa-helper >/dev/null || exit 0; sleep 0.2; done
sudo -n pkill -KILL -x aa-qa-helper; echo "killed, the hotspot may still be up" >&2; exit 1"""


class Undo:
    """What puts the machine back, last change first."""

    def __init__(self, journal):
        self.journal, self.steps = Path(journal), []

    def _write(self):
        argvs = [step for step, _ in self.steps if isinstance(step, list)]
        temporary = self.journal.with_suffix(".new")
        temporary.write_text(json.dumps(argvs, indent=1) + "\n")
        temporary.chmod(0o600)
        temporary.replace(self.journal)

    def add(self, step, ok=(0,)):
        """`step` is a command (kept in the journal) or a function. Call it before the change."""
        self.steps.append(([str(part) for part in step] if isinstance(step, (list, tuple)) else step, ok))
        self._write()

    def run(self):
        """Undoes everything. Returns what failed; failed commands stay in the journal."""
        problems, failed = [], []
        while self.steps:
            step, ok = self.steps[-1]
            try:
                if isinstance(step, list):
                    if command(*step, timeout=120).returncode not in ok:
                        failed.append(step)
                        problems.append(shlex.join(step))
                else:
                    step()
            except Exception as error:  # keep restoring the rest
                problems.append(f"{getattr(step, '__name__', 'step')}: {error}")
            self.steps.pop()
        if failed:
            self.journal.write_text(json.dumps(failed[::-1], indent=1) + "\n")
        else:
            self.journal.unlink(missing_ok=True)
        return problems


def _die_with_parent():
    ctypes.CDLL(None).prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG


class Child:
    """A program with its output kept as lines, in memory and in a private log."""

    def __init__(self, name, argv, log, env=None, secrets=(), root=False, **options):
        self.name, self.lines, self._new = name, [], threading.Condition()
        if root:
            # No terminal: sudo then passes our standard input through unchanged.
            options["start_new_session"] = True
        else:
            options["preexec_fn"] = _die_with_parent
        options.setdefault("stdin", subprocess.PIPE)
        self.process = subprocess.Popen([str(part) for part in argv], env=env, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, **options)
        self._reader = threading.Thread(target=self._read, args=(log, secrets), daemon=True)
        self._reader.start()

    def _read(self, log, secrets):
        with open(log, "a", encoding="utf-8", opener=lambda path, flags: os.open(path, flags, 0o600)) as out:
            for raw in self.process.stdout:
                line = redact(raw.decode(errors="replace").rstrip("\n"), secrets)
                out.write(f"{time.monotonic():.3f} {line}\n")
                out.flush()
                with self._new:
                    self.lines.append(line)
                    self._new.notify_all()

    @property
    def alive(self):
        return self.process.poll() is None

    def write(self, line):
        try:
            self.process.stdin.write((line + "\n").encode())
            self.process.stdin.flush()
        except (BrokenPipeError, ValueError):
            raise Blocked(f"{self.name} is gone") from None

    def find(self, match, start, timeout, what):
        """The first line from `start` on that `match` accepts."""
        end = time.monotonic() + timeout
        with self._new:
            while True:
                for index in range(start, len(self.lines)):
                    if match(self.lines[index]):
                        return self.lines[index]
                start = len(self.lines)
                left = end - time.monotonic()
                if left <= 0 or (not self.alive and not self._reader.is_alive()):
                    raise Blocked(f"{self.name}: no {what}")
                self._new.wait(min(left, 0.2))

    def events(self, name=None, start=0):
        found = []
        for line in self.lines[start:]:
            if line.startswith("{"):
                try:
                    event = json.loads(line)
                except ValueError:
                    continue
                if isinstance(event, dict) and name in (None, event.get("event")):
                    found.append(event)
        return found

    def stop(self, sig=signal.SIGTERM, timeout=15, reap=None):
        """Ends the program and waits for it, then runs `reap`. Returns its exit status."""
        if self.alive:
            self.process.send_signal(sig)
            try:
                self.process.wait(timeout)
            except subprocess.TimeoutExpired:
                self.process.kill()
        code = self.process.wait()
        if reap:
            reap()
        self._reader.join(5)
        # A reader still waiting means an orphan holds the pipe: closing would hang.
        for stream in (self.process.stdin, None if self._reader.is_alive() else self.process.stdout):
            if stream:
                try:
                    stream.close()
                except BrokenPipeError:
                    pass
        return code


class Grantor(Child):
    """aa-test-grantor: the registered consumer, as infotainmentd will be."""

    def ask(self, line):
        """Sends one command. Returns (ok, reply line, fields)."""
        start = len(self.lines)
        self.write(line)
        word = line.split()[0]
        # `attached` and signals answer with more lines than the last one.
        done = "attached" if word == "attached" else "signal" if word == "wait-signal" else word
        reply = self.find(lambda text: text.startswith((f"ok {done}", f"err {word}", "err unknown")),
                          start, 45, f"reply to {word}")
        return reply.startswith("ok "), reply, dict(w.split("=", 1) for w in reply.split() if "=" in w)

    def must(self, line, error=Blocked):
        ok, reply, fields = self.ask(line)
        if not ok:
            raise error(f"{line.split()[0]}: {reply}")
        return fields

    def resources(self):
        return self.must("resources")

    def attached(self, transport=None):
        start = len(self.lines)
        self.must("attached")
        rows = [dict(w.split("=", 1) for w in line.split() if "=" in w)
                for line in self.lines[start:] if line.startswith("ok phone")]
        return [row["phone_id"] for row in rows if transport in (None, row.get("transport"))]

    def signals(self, milliseconds=1):
        """Signals waiting now, or the next one within `milliseconds`."""
        found = []
        while True:
            ok, _, fields = self.ask(f"wait-signal {milliseconds}")
            if not ok:
                return found
            found.append(fields)
            milliseconds = 1


class Screen(Child):
    """aa-qa-display: the screen process, attached to the video next to the grantor."""

    count = 0

    def status(self):
        Screen.count += 1
        request, start = f"q{Screen.count}", len(self.lines)
        self.write(f"status {request}")
        return json.loads(self.find(lambda line: f'"request":"{request}"' in line, start, 10, "status reply"))


class Bench:
    """One run: the lease, a private bus, sound sink and phone list, and the programs."""

    def __init__(self, options, undo):
        self.options, self.undo = options, undo
        self.radio = options.transport == "radio"
        self.build, self.raw = Path(options.build).resolve(), Path(options.out) / "raw"
        self.receiver = self.grantor = self.screen = self.helper = None
        self.generation, self.lease, self.env, self.dir = 0, None, dict(os.environ), None
        self.tokens = ()
        self.secrets, self.phone, self.expected_exit = [], None, False
        self.channel, self.notes = "", []
        # Wi-Fi: the phone list after AdoptBondedPhone, and whether the helper has bonds of its own.
        self.adopted, self.helper_clean = None, False

    # ---- preparation -------------------------------------------------------
    def prepare(self):
        self.dir = Path(tempfile.mkdtemp(prefix="aa-managed-qa.", dir=os.environ["XDG_RUNTIME_DIR"]))
        self.undo.add(("rm", "-rf", "--", self.dir))
        self.exclude_installed()
        self.take_lease()
        bus = Child("dbus-daemon", ["dbus-daemon", "--session", "--nofork", "--print-address"], self.raw / "bus.log")
        self.undo.add(bus.stop)
        self.env["DBUS_SESSION_BUS_ADDRESS"] = bus.find(lambda line: line.startswith("unix:"), 0, 10, "bus address")
        self.env["HU_KEY_PATH"] = str(self.options.credential)
        self.silence()
        self.undo.add(self.stop_programs)
        if self.radio:
            self.prepare_radio()

    def exclude_installed(self):
        """Installed programs hold the installation's lock shared, so they must be stopped."""
        if command("systemctl", "is-active", "--quiet", "aa-system-helper.service").returncode != 0:
            return
        stop = ("sudo", "-n", "systemctl", "stop", "aa-system-helper.service")
        if command("sudo", "-n", "true").returncode != 0:
            raise Blocked("the installed helper is running and sudo needs a password; run: "
                          "sudo systemctl stop aa-system-helper.service")
        self.undo.add(self.check_helper_is_back)
        self.undo.add(("sudo", "-n", "systemctl", "start", "aa-system-helper.service"))
        if command(*stop).returncode != 0:
            raise Blocked("cannot stop the installed helper: " + " ".join(stop))

    @staticmethod
    def check_helper_is_back():
        # A helper that refuses its start exits within its first second.
        time.sleep(2)
        if command("systemctl", "is-active", "--quiet", "aa-system-helper.service").returncode != 0:
            raise RuntimeError("aa-system-helper.service did not come back")

    def take_lease(self):
        if self.lease is not None:
            return
        try:
            fd = os.open(INSTALLED, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        except FileNotFoundError:
            self.lease = os.open("/dev/null", os.O_RDONLY)  # nothing installed: nothing to exclude
            return
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(fd)
            raise Blocked("an installed Android Auto program is running") from None
        self.lease = fd
        self.undo.add(self.drop_lease)

    def drop_lease(self):
        if self.lease is not None:
            os.close(self.lease)
            self.lease = None

    def silence(self):
        """Phone sound goes to a null sink of this run, not to the speakers."""
        sink = f"aa_managed_qa_{os.getpid()}"
        # pw-cli comes with PipeWire; pactl is a separate package that a Jetson may lack.
        # Undone by name: a node id can belong to something else after PipeWire was restarted.
        self.undo.add(("pw-cli", "destroy", sink))
        made = command("pw-cli", "create-node", "adapter",
                       "{ factory.name=support.null-audio-sink media.class=Audio/Sink object.linger=true "
                       f"node.name={sink} audio.position=[FL FR] priority.session=0 priority.driver=0 }}")
        try:
            wait_for(lambda: pipewire_node(sink), 5, "the private sound sink")
        except Blocked as missing:
            raise Blocked(f"{missing}: pw-cli create-node failed {made.stderr.strip()}".strip()) from None
        self.env["PULSE_SINK"] = sink

    def prepare_radio(self):
        if RUN.exists():
            raise Blocked(f"{RUN} is left over from another run; finish it with: managed_qa.py restore --out OUT")
        policy, self.interface, self.channel = read_policy()
        self.find_phone()
        self.authorize_phone()
        # Before the helper's own steps, so the uplink returns after the hotspot has gone.
        before = self.uplink()
        self.uplink_uuid = before["uuid"] if before["association"] else ""
        if self.uplink_uuid:
            self.undo.add(("sudo", "-n", "nmcli", "-w", "90", "connection", "up", "uuid", self.uplink_uuid))
        self.undo.add(("sudo", "-n", "nmcli", "device", "set", self.interface, "autoconnect", "yes"))
        self.uplink_down()
        self.undo.add(("sudo", "-n", "rm", "-rf", RUN))
        # State first: the helper keeps its own bonds list here, not the installation's.
        for mode, path in (("755", RUN), ("700", RUN / "state")):
            self.root("install", "-d", "-o", "root", "-g", "root", "-m", mode, path)
        digest = hashlib.sha256((self.build / "aa-qa-receiver").read_bytes()).hexdigest()
        for name, text in (("session.uid", str(os.getuid())), ("receiver.sha256", digest),
                           ("ap.conf", policy.strip())):
            # The helper refuses a policy that others can read.
            self.root("install", "-o", "root", "-g", "root", "-m", "600", "/dev/null", RUN / name)
            self.root("tee", RUN / name, input=text + "\n")
        self.undo.add(("sh", "-c", END_HELPER))
        self.undo.add(self.stop_helper)
        self.start_helper()
        self.helper_clean = True

    def root(self, *argv, **options):
        result = command("sudo", "-n", *argv, **options)
        if result.returncode != 0:
            raise Blocked(f"sudo {argv[0]} failed: {redact(result.stderr.strip(), self.secrets)[:200]}")
        return result.stdout

    def start_helper(self):
        # sudo closes other descriptors, so the lease is the helper's standard input.
        self.helper = Child("aa-qa-helper", ["sudo", "-n", self.build / "aa-qa-helper", "--test-managed-radio=0"],
                            self.raw / "helper.log", secrets=self.secrets, root=True, stdin=self.lease)
        time.sleep(1)  # a refusal ends it at once
        if not self.helper.alive:
            raise Blocked("aa-qa-helper did not start: " + " | ".join(self.helper.lines[-2:]))
        wait_for(lambda: running(("aa-qa-helper",)), 10, "aa-qa-helper")

    def forget_bonds(self):
        """A helper that knows no phone, as AdoptBondedPhone wants it."""
        self.adopted = None
        if self.helper_clean:
            return
        self.stop_programs()
        self.stop_helper()
        self.root("rm", "-f", *(RUN / "state" / name for name in
                                ("managed-bonds", "provisional-adoptions", "pending-removals", "revoked-bonds")))
        self.start_helper()
        self.helper_clean = True

    def adopt(self):
        """AdoptBondedPhone for the phone under test. Later rows start from this phone list."""
        self.helper_clean = False
        phone = self.grantor.must(f"adopt {self.device['address']} {self.adapter}")["phone_id"]
        if self.approved:
            self.adopted = (self.store / "approved-phones.json").read_text()
        return phone

    def stop_helper(self):
        if self.helper is None:
            return
        # TERM lets it take the hotspot and its firewall table down.
        command("sudo", "-n", "pkill", "-TERM", "-x", "aa-qa-helper")
        wait_for(lambda: not running(("aa-qa-helper",)), 20, "aa-qa-helper's exit", RuntimeError)
        self.helper.stop()
        self.helper = None

    # ---- programs ----------------------------------------------------------
    def argument(self):
        return f"--test-managed-{'radio' if self.radio else 'usb'}={self.lease}"

    def new_store(self, approved=True):
        """A private phone list: a copy of the installation's, or an empty one.

        Over Wi-Fi the bench helper has its own list of bonds, so an approval copied from the
        installation means nothing to it. The phone is adopted once instead.
        """
        self.approved = approved
        if self.radio and not (approved and self.adopted):
            self.forget_bonds()
        self.generation += 1
        store = self.dir / f"store{self.generation}"
        store.mkdir(mode=0o700)
        if approved:
            source = Path(self.options.store) / "approved-phones.json"
            if not source.exists():
                raise Blocked(f"no approved phones at {source}")
            text = self.adopted or source.read_text()
            if self.radio and not self.adopted:
                kept = json.loads(text)
                kept["phones"] = [one for one in kept["phones"] if one["identity"].get("kind") != "wireless"]
                text = json.dumps(kept)
            (store / source.name).touch(mode=0o600)
            (store / source.name).write_text(text)
        return store

    def start(self, store):
        """The receiver and its registered consumer, with the startup barrier still up."""
        self.stop_programs()
        self.sockets = self.dir / f"v{self.generation}", self.dir / f"i{self.generation}"
        self.store, self.phone = store, None
        self.start_receiver()
        self.start_grantor()

    def start_receiver(self):
        self.expected_exit = False
        argv = [self.build / "aa-qa-receiver", self.argument(), "--store-dir", self.store, "--pairing-only",
                "--video-socket", self.sockets[0], "--input-socket", self.sockets[1]]
        if self.radio:
            # An established wireless session is only visible in the diagnostics.
            argv += ["--diagnostics", *(["--ap-channel", self.channel] if self.channel else [])]
        self.receiver = Child("aa-qa-receiver", argv, self.raw / "receiver.log", self.env, self.secrets,
                              pass_fds=(self.lease,))
        try:
            self.receiver.find(lambda line: '"event":"ready"' in line, 0, 30, "ready event")
        except Blocked as why:
            self.expected_exit = True  # it never ran: a setup problem, not a crash
            raise Blocked(f"{why}: " + " | ".join(self.receiver.lines[:2])) from None

    def start_grantor(self):
        self.close_tokens()
        self.tokens = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.grantor = Grantor("aa-test-grantor", [self.build / "aa-test-grantor", "--input-token-fd",
                                                   self.tokens[0].fileno()], self.raw / "grantor.log", self.env,
                               self.secrets, pass_fds=(self.tokens[0].fileno(),))
        self.grantor.find(lambda line: line.startswith("ok registered"), 0, 15, "registration")

    def start_screen(self):
        argv = [self.build / "aa-qa-display", self.argument(), f"--test-input-token-fd={self.tokens[1].fileno()}",
                "--test-only-autostart", "--test-only-control-stdin", f"--video-path={self.options.video_path}",
                "--video-socket", self.sockets[0], "--input-socket", self.sockets[1]]
        self.screen = Screen("aa-qa-display", argv, self.raw / "display.log", self.env, self.secrets,
                             pass_fds=(self.lease, self.tokens[1].fileno()))
        self.screen.find(lambda line: '"event":"ready"' in line, 0, 30, "ready event")

    def kill_screen(self):
        """A crash. The process is reaped here, so its decoder and GPU memory are gone."""
        if self.screen:
            self.screen.stop(signal.SIGKILL)
            self.screen = None

    def stop_programs(self):
        self.expected_exit = True
        for name in ("screen", "grantor", "receiver"):
            child = getattr(self, name)
            if child:
                if name == "receiver":
                    child.stop(reap=self.stop_workers)
                else:
                    child.stop()
                setattr(self, name, None)
        self.close_tokens()

    def stop_workers(self):
        """The worker ends with its receiver. One that did not still holds the phone."""
        def left():
            mine = []
            for _, pid in running(("aa-qa-worker",)):
                try:
                    if os.fsencode(self.dir) in Path(f"/proc/{pid}/cmdline").read_bytes():
                        mine.append(pid)
                except OSError:
                    pass
            return mine
        try:
            wait_for(lambda: not left(), 5, "the worker's exit")
        except Blocked:
            for pid in left():
                with contextlib.suppress(ProcessLookupError):
                    os.kill(pid, signal.SIGKILL)

    def close_tokens(self):
        for end in self.tokens:
            end.close()
        self.tokens = ()

    def health(self):
        """Raises Failed when the receiver or the screen process ended although nobody asked it to."""
        if self.screen and not self.expected_exit and not self.screen.alive:
            raise Failed(f"the screen process ended by itself with status {self.screen.process.returncode}")
        if self.receiver and not self.expected_exit and not self.receiver.alive:
            raise Failed(f"the receiver ended by itself with status {self.receiver.process.returncode}")

    # ---- what the session does ---------------------------------------------
    def workers(self):
        """(pid, start time) of the receiver's wired session workers, probes excluded."""
        found = []
        for name, pid in running(("aa-qa-worker",)):
            try:
                fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
                words = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
            except OSError:
                continue
            if int(fields[1]) == self.receiver.process.pid and b"--managed-enrol-probe" not in words:
                found.append((pid, fields[19]))
        return found

    def session(self):
        """What identifies the running phone session. It changes with every new one."""
        if self.radio:
            return tuple(event.get("session") for event in self.receiver.events("diag")
                         if event.get("kind") == "session_state_changed" and event.get("to_state") == "active")
        return tuple(self.workers())

    def sessions_begun(self):
        """How many phone sessions this receiver has brought up."""
        return len(self.session() if self.radio else self.receiver.events("active"))

    def forwarded(self):
        """Count successful input submissions reported by the receiver."""
        return sum(event.get("ok") == "true" for event in self.receiver.events("input_forwarded"))

    def audio(self):
        """How much phone sound the receiver has taken, 0 without sound."""
        if self.radio:
            # Handed to infotainment. Nothing here takes the `audio` grant, so all of it is counted as
            # ungranted frames (docs/audio-handoff.md).
            return int(self.grantor.resources()["audio.ungranted.media"])
        # The wired worker still plays it, and counts blocks.
        counts = [event.get("count", 0) for event in self.receiver.events("audio_chunks")]
        return counts[-1] if counts else 0

    def audio_faults(self):
        """Events of a sound path that was opened again or failed."""
        return sum(str(event.get("event")) in ("audio_sink_selected", "audio_sink_failure") or
                   (event.get("event") == "err" and str(event.get("detail")).startswith("audio"))
                   for event in self.receiver.events())

    def screen_closed(self, start):
        """Waits until the screen process has seen its video connection close."""
        try:
            self.screen.find(lambda line: '"transport_closed"' in line, start, 15, "closed video connection")
        except Blocked as why:
            raise Failed(str(why)) from None

    # ---- the phone and the radio -------------------------------------------
    @staticmethod
    def tell(text):
        print(f"\n>>> {text}", flush=True)

    def other_usb(self):
        """USB devices besides the phone that the approval probe also tries: any with a serial, hubs aside."""
        found = 0
        for device in USB.iterdir():
            if not re.fullmatch(r"[0-9]+-[0-9.]+", device.name) or device.name == self.options.usb_port:
                continue
            try:
                found += (bool((device / "serial").read_text().strip()) and
                          (device / "bDeviceClass").read_text().strip() != "09")
            except OSError:
                pass
        return found

    def person(self, text, answer=False):
        """Asks the person at the Jetson. Without one, the step is not observed."""
        if not self.options.attended:
            raise Blocked(f"needs a person (--attended): {text}")
        try:
            return input(f"\n>>> {text}\n>>> {'Your answer: ' if answer else 'Press Enter when done: '}").strip()
        except EOFError:
            raise Blocked(f"nobody answered: {text}") from None

    def plugged(self):
        if not self.options.usb_port:
            raise Blocked("needs --usb-port to see the phone being unplugged")
        return (USB / self.options.usb_port / "idVendor").exists()

    def unplug(self):
        if not self.plugged():
            raise Blocked(f"no USB device on port {self.options.usb_port}")
        if self.options.unplug:
            self.undo.add(["sh", "-c", self.options.plug])
            if command("sh", "-c", self.options.unplug, timeout=60).returncode != 0:
                raise Blocked("the --unplug command failed")
        else:
            self.person("Unplug the phone's USB cable")
        self.wait_absent()

    def wait_absent(self):
        since = [None]

        def absent():
            now = time.monotonic()
            since[0] = None if self.plugged() else since[0] or now
            return since[0] and now - since[0] >= UNPLUGGED
        wait_for(absent, 60, "the phone leaving USB")

    def plug(self):
        if self.options.plug:
            if command("sh", "-c", self.options.plug, timeout=60).returncode != 0:
                raise Blocked("the --plug command failed")
        else:
            self.person("Plug the phone's USB cable back in")
        wait_for(self.plugged, 60, "the phone on USB")

    def bluez(self):
        """BlueZ's devices as dictionaries. Addresses stay in memory."""
        tree = command("busctl", "--list", "tree", "org.bluez").stdout.split()
        devices = []
        for path in tree:
            if not re.fullmatch(r"/org/bluez/hci\d+/dev_[0-9A-F_]+", path):
                continue
            device = {"path": path, "address": path.rsplit("/dev_", 1)[1].replace("_", ":")}
            for name in ("Alias", "Paired", "Bonded", "Connected", "Trusted"):
                value = command("busctl", "get-property", "org.bluez", path, "org.bluez.Device1", name).stdout.strip()
                # busctl escapes quotes: s "Somebody\'s phone"
                device[name] = value == "b true" if value.startswith("b ") else re.sub(r"\\([\"'\\])", r"\1",
                                                                                     value[3:-1])
            devices.append(device)
        return devices

    def find_phone(self):
        named = [device for device in self.bluez() if device["Alias"] == self.options.phone_name]
        if not self.options.phone_name or len(named) != 1:
            raise Blocked(f"--phone-name must name one Bluetooth device, it names {len(named)}")
        self.device = named[0]
        self.secrets += [self.options.phone_name, self.device["address"], self.device["address"].replace(":", "_")]
        adapter = self.device["path"].rsplit("/", 1)[0]
        self.adapter = command("busctl", "get-property", "org.bluez", adapter, "org.bluez.Adapter1",
                               "Address").stdout.strip()[3:-1]
        if not self.device["Bonded"] or not MAC.fullmatch(self.adapter):
            raise Blocked("the named phone is not paired and bonded with this Jetson")

    def authorize_phone(self):
        """Infotainment's Bluetooth agent lets its phone open the Android Auto service. Here BlueZ's trust stands in."""
        if self.device["Trusted"]:
            return
        trust = ("busctl", "set-property", "org.bluez", self.device["path"], "org.bluez.Device1", "Trusted", "b")
        self.undo.add((*trust, "false"))
        if command(*trust, "true").returncode != 0:
            raise Blocked("BlueZ would not trust the phone, so it would refuse its Android Auto connection")

    def bluez_answers(self):
        adapter = self.device["path"].rsplit("/", 1)[0]
        return command("busctl", "get-property", "org.bluez", adapter, "org.bluez.Adapter1", "Powered",
                       timeout=5).returncode == 0

    def device_now(self):
        return next((one for one in self.bluez() if one["path"] == self.device["path"]), {"Connected": False})

    def hands_free(self):
        """Infotainment owns the hands-free link; for this run the operator tool stands in."""
        if self.hands_free_state() == "up":
            return
        step = [str(HFP_TOOL), "disconnect", self.options.phone_name]
        if all(one != step for one, _ in self.undo.steps):
            self.undo.add(step)
        done = command(HFP_TOOL, "connect", self.options.phone_name, timeout=60)
        if done.returncode != 0:
            why = redact((done.stderr.strip() or done.stdout.strip()).split("\n")[-1], self.secrets)
            raise Blocked(f"the phone's hands-free link did not come up: {why[:200]}")

    def hands_free_state(self):
        """up, down or unknown. The tool answers in its text; its status is 0 for all three."""
        found = re.match(r"HFP=(up|down) ", command(HFP_TOOL, "status", self.options.phone_name).stdout)
        return found[1] if found else "unknown"

    def uplink(self):
        """The Wi-Fi client connection: association, address, route and DNS apart."""
        shown = command("nmcli", "-t", "-f", "GENERAL.STATE,GENERAL.CON-UUID,IP4.ADDRESS,IP4.GATEWAY,IP4.DNS",
                        "device", "show", self.interface).stdout
        values = dict(line.split(":", 1) for line in shown.splitlines() if ":" in line)
        dns = bool(values.get("IP4.DNS[1]")) and command(
            "resolvectl", "query", f"--interface={self.interface}", "--cache=no", "example.com",
            timeout=8).returncode == 0
        return {"uuid": values.get("GENERAL.CON-UUID", ""),
                "association": values.get("GENERAL.STATE", "").startswith("100"),
                "address": bool(values.get("IP4.ADDRESS[1]")),
                "route": values.get("IP4.GATEWAY", "--") not in ("", "--"), "dns": dns}

    def uplink_down(self):
        """Infotainment's part before it grants Wi-Fi: the radio is free and stays free."""
        self.root("nmcli", "device", "set", self.interface, "autoconnect", "no")
        if self.uplink()["association"]:
            self.root("nmcli", "-w", "20", "device", "disconnect", self.interface)

    def uplink_up(self):
        self.root("nmcli", "device", "set", self.interface, "autoconnect", "yes")
        command("sudo", "-n", "nmcli", "-w", "5", "connection", "up", "uuid", self.uplink_uuid)

    @staticmethod
    def proof(*arguments, root=()):
        """One of mode.py's proof programs, straight from its source. It only reads."""
        return command(*root, "/usr/bin/python3", "-I", "-B", PROOFS, *arguments, timeout=40)

    def hotspot(self):
        return re.search(r"type AP\b", command("iw", "dev").stdout) is not None


def preflight(options):
    """Reasons not to start at all. Changes nothing."""
    why = []
    if Path(options.busy_flag).expanduser().exists():
        why.append(f"a measurement is running ({options.busy_flag} exists)")
    why += [f"{name} is running (pid {pid})" for name, pid in running(RECEIVERS + BUILDS)]
    if command("systemctl", "--user", "is-active", "--quiet", "aa-receiver.service").returncode == 0:
        why.append("the installed receiver is running: systemctl --user stop aa-receiver.service")
    wanted = ["aa-qa-receiver", "aa-qa-worker", "aa-qa-display", "aa-test-grantor"]
    wanted += ["aa-qa-helper"] if options.transport == "radio" else []
    why += [f"{name} is not built in {options.build}" for name in wanted
            if not os.access(Path(options.build) / name, os.X_OK)]
    credential = Path(options.credential)
    if not credential.is_file() or credential.stat().st_mode & 0o077:
        why.append(f"no private head-unit credential at {credential}")
    if not Path(os.environ.get("XDG_RUNTIME_DIR", "/nonexistent")).is_dir():
        why.append("XDG_RUNTIME_DIR is not set")
    if not any(os.environ.get(name) for name in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM")):
        why.append("no screen: set DISPLAY and XAUTHORITY of the Jetson's desktop session")
    if bool(options.unplug) != bool(options.plug):
        why.append("--unplug and --plug go together")
    if options.transport == "radio":
        try:
            _, interface, _ = read_policy()
        except Blocked as unreadable:
            return [*why, str(unreadable)]
        # The run takes the Wi-Fi interface down: not from under its own terminal.
        address = (os.environ.get("SSH_CONNECTION", "").split() or [""] * 4)[2]
        shown = command("ip", "-o", "addr", "show", "dev", interface)
        if address and shown.returncode != 0:
            why.append(f"cannot tell whether this ssh session uses {interface}, which the run takes down")
        elif address and f" {address}/" in shown.stdout:
            why.append("this ssh session uses the Wi-Fi the run takes down; connect over the cable")
    return why
