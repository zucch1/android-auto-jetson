# SPDX-License-Identifier: GPL-3.0-or-later
"""The test-only managed start (#269): who may run it, and that it works.

usage: test_managed_start.py BIN_DIR [unittest args]. Host only: no phone, no
helper and no radio. The bench binaries take over nothing here: they run on a
private bus, with an empty phone store and private sockets.
"""
import contextlib
import errno
import fcntl
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
BIN = Path(sys.argv.pop(1)).resolve()
SHIPPED = ["aa-wireless-receiver", "aa-wired-receiver", "aa-dummy-display", "aa-system-helper"]
BENCH = ["aa-qa-receiver", "aa-qa-worker", "aa-qa-display", "aa-qa-helper"]
FIXTURE = ROOT / "tests/fixtures/media/h264_720p30_baseline_90f.h264"
INSTALLED = Path("/etc/android-auto-receiver")


def run(*command, **options):
    return subprocess.run([str(part) for part in command], stdin=options.pop("stdin", subprocess.DEVNULL),
                          capture_output=True, text=True, timeout=30, **options)


class Admission(unittest.TestCase):
    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.etc = Path(holder.name)
        self.config = self.etc / "android-auto-receiver"

    @contextlib.contextmanager
    def lock(self, kind, path=None):
        fd = os.open(path or self.config, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, kind | fcntl.LOCK_NB)
            yield fd
        finally:
            os.close(fd)

    def admitted(self, fd):
        result = run(BIN / "aa_managed_qa_admission", self.etc, fd, pass_fds=(fd,) if fd > 2 else ())
        self.assertIn(result.returncode, (0, 2), result.stderr)
        return result.returncode == 0

    def install(self, mode=None):
        self.config.mkdir(mode=0o755)
        if mode is not None:
            (self.config / "mode.conf").write_text(mode)
            (self.config / "mode.conf").chmod(0o644)

    def test_a_machine_without_an_installation_needs_no_lock(self):
        self.assertTrue(self.admitted(0))

    def test_an_installation_needs_its_exclusive_lock(self):
        self.install()
        with self.lock(fcntl.LOCK_EX) as fd:
            self.assertTrue(self.admitted(fd))
        self.assertFalse(self.admitted(0))
        with self.lock(fcntl.LOCK_SH) as fd:
            self.assertFalse(self.admitted(fd))

    def test_a_lock_held_by_someone_else_is_not_enough(self):
        self.install()
        with self.lock(fcntl.LOCK_EX):
            unlocked = os.open(self.config, os.O_RDONLY | os.O_DIRECTORY)
            self.addCleanup(os.close, unlocked)
            self.assertFalse(self.admitted(unlocked))
            self.assertFalse(self.admitted(0))

    def test_a_running_installed_program_keeps_the_bench_out(self):
        self.install()
        with self.lock(fcntl.LOCK_SH):
            with self.assertRaises(BlockingIOError), self.lock(fcntl.LOCK_EX):
                pass
            with self.lock(fcntl.LOCK_SH) as fd:
                self.assertFalse(self.admitted(fd))

    def test_the_bench_keeps_installed_programs_out(self):
        self.install("standalone\n")
        mode = BIN / "aa_mode_admission"
        self.assertEqual(run(mode, self.etc).returncode, 0)
        with self.lock(fcntl.LOCK_EX):
            self.assertEqual(run(mode, self.etc).returncode, 2)

    def test_only_the_same_directory_counts(self):
        self.install()
        other = self.etc / "other"
        other.mkdir()
        with self.lock(fcntl.LOCK_EX), self.lock(fcntl.LOCK_EX, other) as fd:
            self.assertFalse(self.admitted(fd))

    def test_only_an_ordinary_standalone_installation(self):
        self.install("standalone\n")
        with self.lock(fcntl.LOCK_EX) as fd:
            self.assertTrue(self.admitted(fd))
            for mode in ("switching\n", "managed\nconsumer=org.custom.AndroidAutoTestGrantor\n", "",
                         "standalone", "standalone\nmore\n"):
                (self.config / "mode.conf").write_text(mode)
                self.assertFalse(self.admitted(fd), mode)
            (self.config / "mode.conf").unlink()
            (self.config / "mode.py").touch()  # provisioned, but the mode is missing
            self.assertFalse(self.admitted(fd))

    def test_an_untrusted_directory_is_refused(self):
        self.install()
        self.config.chmod(0o777)
        with self.lock(fcntl.LOCK_EX) as fd:
            self.assertFalse(self.admitted(fd))


class Binaries(unittest.TestCase):
    def test_shipped_programs_do_not_know_the_bench_start(self):
        for name in SHIPPED:
            image = (BIN / name).read_bytes()
            self.assertNotIn(b"--test-managed-usb", image, name)
            self.assertNotIn(b"--test-managed-radio", image, name)
            for flag in ("--test-managed-usb=0", "--test-managed-radio=0"):
                self.assertEqual(run(BIN / name, flag).returncode, 2, name)

    def test_shipped_programs_still_refuse_managed_mode(self):
        # Without a managed test installation the flag itself is refused.
        for name in SHIPPED:
            result = run(BIN / name, "--test-managed-mode")
            self.assertEqual(result.returncode, 2, name)
            self.assertIn("installation mode refused", result.stderr, name)

    def test_bench_programs_run_only_through_the_bench_start(self):
        for name in BENCH:
            self.assertIn(b"--test-managed-radio", (BIN / name).read_bytes(), name)
            for arguments in ([], ["--help"], ["--test-managed-mode"], ["--test-managed-usb"],
                              ["--test-managed-usb="], ["--test-managed-usb=x"], ["--test-managed-usb=-1"],
                              ["--test-managed-usb=99"], ["--store-dir", "/tmp", "--test-managed-usb=0"]):
                result = run(BIN / name, *arguments)
                self.assertEqual(result.returncode, 2, (name, arguments))
                self.assertIn("managed test start refused", result.stderr, (name, arguments))

    @unittest.skipIf(os.getuid() == 0, "needs an ordinary user")
    def test_the_bench_helper_needs_root(self):
        self.assertIn("refused", run(BIN / "aa-qa-helper", "--test-managed-radio=0").stderr)

    @unittest.skipIf(INSTALLED.exists(), "an installation is present")
    def test_the_worker_runs_only_under_the_bench_supervisor(self):
        result = run(BIN / "aa-qa-worker", "--test-managed-usb=0", "--port", "1-1")
        self.assertEqual(result.returncode, 2)

    def test_the_package_and_the_bench_build_exclude_each_other(self):
        gate = ROOT / "cmake/ManagedQA.cmake"
        for option in ("AA_ENABLE_DEB_PACKAGE", "CMAKE_CROSSCOMPILING"):
            result = run("cmake", "-DAA_MANAGED_QA=ON", f"-D{option}=ON", "-P", gate)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("AA_MANAGED_QA_DISALLOWED", result.stderr)
        self.assertEqual(run("cmake", "-DAA_ENABLE_DEB_PACKAGE=ON", "-P", gate).returncode, 0)
        self.assertNotIn("install(", gate.read_text())
        self.assertNotIn("aa-qa", (ROOT / "cmake/DebPackage.cmake").read_text())


class Child:
    """A process whose stdout lines are read with a deadline."""

    def __init__(self, test, command, env, **options):
        self.process = subprocess.Popen([str(part) for part in command], env=env, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **options)
        os.set_blocking(self.process.stdout.fileno(), False)
        self.text = ""
        test.addCleanup(self.stop)

    def stop(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()
        self.process.stdin.close()
        self.process.stdout.close()

    def wait(self, needle, start=0, timeout=15):
        end = time.monotonic() + timeout
        while needle not in self.text[start:]:
            self.text += (self.process.stdout.read() or b"").decode(errors="replace")
            if needle not in self.text[start:]:
                if time.monotonic() > end:
                    raise AssertionError(f"no {needle!r} in:\n{self.text[start:][-3000:]}")
                time.sleep(0.02)
        return self.text[start:]

    def ask(self, line, needle, timeout=15):
        """Repeats a query until its reply contains `needle`."""
        end = time.monotonic() + timeout
        while True:
            reply = self.send(line)
            if needle in reply:
                return reply
            if time.monotonic() > end:
                raise AssertionError(f"{line}: no {needle!r} in {reply}")
            time.sleep(0.05)

    def send(self, line):
        start = len(self.text)
        self.process.stdin.write((line + "\n").encode())
        self.process.stdin.flush()
        self.wait("\n", start)
        return self.text[start:]


@unittest.skipIf(INSTALLED.exists(), "an installation is present")
class ManagedRun(unittest.TestCase):
    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.dir = Path(holder.name)
        bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address"],
                               stdout=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (bus.terminate(), bus.wait(), bus.stdout.close()))
        self.env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus.stdout.readline().strip(),
                        XDG_RUNTIME_DIR=str(self.dir), QT_QPA_PLATFORM="offscreen",
                        QT_QUICK_BACKEND="software", PULSE_SERVER="/nonexistent",
                        PIPEWIRE_REMOTE="/nonexistent", HU_KEY_PATH=str(self.dir / "hu.pem"))
        self.video, self.input = self.dir / "v", self.dir / "i"

    def receiver(self, approved=None):
        key, cert = self.dir / "key", self.dir / "cert"
        run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
            "-days", "2", "-subj", "/CN=test").check_returncode()
        (self.dir / "hu.pem").write_text(cert.read_text() + key.read_text())
        (self.dir / "hu.pem").chmod(0o600)
        (self.dir / "store").mkdir(mode=0o700, exist_ok=True)
        if approved:
            (self.dir / "store/approved-phones.json").write_text(json.dumps(
                {"schema_version": 2, "next_phone_id": 2, "phones": [{"phone_id": 1, "identity": approved}]}))
            (self.dir / "store/approved-phones.json").chmod(0o600)
        # Without a worker beside it the receiver never opens a USB device. With
        # one, the approval probe (#455) could switch a phone plugged into this
        # host to accessory mode.
        alone = self.dir / "aa-qa-receiver"
        shutil.copy(BIN / "aa-qa-receiver", alone)
        child = Child(self, [alone, "--test-managed-usb=0", "--store-dir",
                             self.dir / "store", "--pairing-only", "--video-socket", self.video,
                             "--input-socket", self.input, "--duration-ms", "30000"], self.env)
        child.wait('"event":"ready"')
        return child

    def test_media_listeners_belong_to_the_selection_even_while_waiting_for_usb(self):
        receiver = self.receiver({"kind": "wired", "usb_vendor_id": "18d1", "usb_product_id": "4ee1",
                                  "usb_serial": "TEST0001", "aoa_manufacturer": "Android",
                                  "aoa_model": "Android Auto", "aoa_serial": "TEST0001", "port_context": "1-1"})
        grantor = Child(self, [BIN / "aa-test-grantor"], self.env)
        grantor.wait("ok registered")
        self.assertIn("ok resume", grantor.send("resume"))

        def listeners(opened):
            deadline = time.monotonic() + 3
            for path in (self.video, self.input):
                while not (path.is_socket() if opened else not path.exists()):
                    if time.monotonic() >= deadline:
                        self.fail(f"{path}: expected listener open={opened}")
                    time.sleep(0.02)

        listeners(False)
        # Fail the second bind. The first listener must go away and a fresh start must work.
        self.input.touch()
        self.assertIn("ok start", grantor.send("start wired 1"))
        receiver.wait("projection sockets")
        self.assertFalse(self.video.exists())
        self.input.unlink()
        for stop in ("start wired 0", "release-all 1000 sleep"):
            self.assertIn("ok start", grantor.send("start wired 1"))
            listeners(True)
            self.assertIn("ok", grantor.send(stop))
            listeners(False)

    def test_screen_waits_for_the_previous_media_owner(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as previous:
            previous.bind(f"\0aa-managed-screen-{os.getuid()}")
            receiver = self.receiver()
            receiver.wait(f'"event":"screen_baseline_blocked","errno":{errno.EADDRINUSE}')
            grantor = Child(self, [BIN / "aa-test-grantor"], self.env)
            grantor.wait("ok registered")
            self.assertIn("ok resume", grantor.send("resume"))
            self.assertIn("screen.state=unproven", grantor.send("resources"))
            self.assertIn("err grant", grantor.send("grant screen"))
        grantor.ask("resources", "screen.state=idle")
        receiver.wait('"event":"screen_baseline_cleared"')
        self.assertEqual(receiver.text.count("screen_baseline_blocked"), 1)
        self.assertIn("ok grant", grantor.send("grant screen"))

    def test_the_real_supervisor_runs_managed_with_the_test_grantor(self):
        receiver = self.receiver()
        grantor = Child(self, [BIN / "aa-test-grantor"], self.env)
        grantor.wait("ok registered")
        caps = grantor.send("caps")
        for field in ("resources.mode=managed", "transport.wireless.enabled=false"):
            self.assertIn(field, caps)
        self.assertIn("barrier=1 ", grantor.send("resources"))
        self.assertIn("err grant", grantor.send("grant screen"))  # the barrier is up
        self.assertIn("ok resume", grantor.send("resume"))
        self.assertIn("ok grant", grantor.send("grant screen"))
        self.assertIn("count=0", grantor.send("attached"))
        self.assertIn("err start", grantor.send("start wired 1"))  # not an approved phone
        self.assertIn("err start", grantor.send("start wireless 1"))  # no radio in a USB run
        self.assertIn("outcome=released", grantor.send("release-all 1000 sleep"))
        self.assertIn("err grant", grantor.send("grant screen"))

        # A USB run has no radio, so those grants wait for no helper's proof.
        self.assertIn("ok resume", grantor.send("resume"))
        for resource in ("wifi", "bluetooth"):
            self.assertIn("grant=1", grantor.send(f"grant {resource}"))
        self.assertIn("state=released", grantor.send("revoke wifi 1 1000 user"))
        self.assertIn("outcome=released", grantor.send("release-all 1000 sleep"))
        self.assertIn("ok resume", grantor.send("resume"))
        self.assertIn("ok grant", grantor.send("grant wifi"))
        receiver.process.send_signal(signal.SIGTERM)
        self.assertEqual(receiver.process.wait(10), 0)

    def test_the_test_grantor_registers_again_after_the_receiver_restarted(self):
        receiver = self.receiver()
        grantor = Child(self, [BIN / "aa-test-grantor"], self.env)
        grantor.wait("ok registered")
        self.assertIn("err register session_illegal_transition", grantor.send("register"))  # the same receiver
        self.assertIn("ok resume", grantor.send("resume"))
        receiver.process.send_signal(signal.SIGTERM)
        self.assertEqual(receiver.process.wait(10), 0)
        self.receiver()
        self.assertIn("ok register ", grantor.send("register"))
        self.assertIn("registration=1", grantor.send("resources"))
        self.assertIn("ipc_stale_incarnation", grantor.send("resume 1"))  # still speaks to the old receiver
        self.assertIn("barrier=1 ", grantor.send("resources"))

    def display_without_a_phone(self):
        # The approved phone never comes, so the screen waits for video for as long as it likes.
        self.receiver({"kind": "wired", "usb_vendor_id": "18d1", "usb_product_id": "4ee1", "usb_serial": "TEST0001",
                       "aoa_manufacturer": "Android", "aoa_model": "Android Auto", "aoa_serial": "TEST0001",
                       "port_context": "1-1"})
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(ours.close)
        self.addCleanup(theirs.close)
        grantor = Child(self, [BIN / "aa-test-grantor", "--input-token-fd", ours.fileno()], self.env,
                        pass_fds=(ours.fileno(),))
        grantor.wait("ok registered")
        for command in ("resume", "grant screen", "start wired 1"):
            self.assertIn("ok", grantor.send(command))
        display = Child(self, [BIN / "aa-qa-display", "--test-managed-usb=0",
                               f"--test-input-token-fd={theirs.fileno()}", "--test-only-autostart",
                               "--test-only-control-stdin", "--video-path=software", "--video-socket", self.video,
                               "--input-socket", self.input], self.env, pass_fds=(theirs.fileno(),))
        return grantor, display

    def test_a_screen_connection_ends_with_its_session(self):
        grantor, _ = self.display_without_a_phone()
        # The display attaches again by itself, to listeners that belong to the new session.
        grantor.ask("resources", "screen.attachment=1 ")
        for attachment in (2, 3):
            self.assertIn("ok start", grantor.send("start wired 1"))
            grantor.ask("resources", f"screen.attachment={attachment} ")
        self.assertIn("ok start", grantor.send("start wired 0"))
        grantor.ask("resources", "screen.attachment=0 ")

    def test_the_display_makes_no_call_reserved_for_the_consumer(self):
        grantor, display = self.display_without_a_phone()
        display.ask("status", '"state":"projecting"')
        time.sleep(4)  # longer than the wait before the display would ask for a keyframe
        self.assertIn('"state":"projecting"', display.send("status"))
        seen = []
        while "ok signal" in (signal_line := grantor.send("wait-signal 1")):
            seen.append(signal_line.strip())
        self.assertTrue([line for line in seen if "DiagnosticEvent name=" in line], seen)  # it does see them
        self.assertFalse([line for line in seen if "access_denied" in line], seen)

    def test_only_the_test_grantor_may_register(self):
        self.receiver()
        other = Child(self, [BIN / "aa-test-grantor", "--consumer-name", "org.custom.Other"], self.env)
        other.wait("err register")

    def test_the_display_attaches_only_its_screen(self):
        # The scripted phone stands in for the receiver and its phone.
        phone = Child(self, [BIN / "aa-scripted-phone", FIXTURE, self.video, self.input,
                             "org.custom.AndroidAutoTestGrantor"], self.env)
        phone.wait('"event":"ready"')
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(ours.close)
        self.addCleanup(theirs.close)
        grantor = Child(self, [BIN / "aa-test-grantor", "--input-token-fd", ours.fileno()], self.env,
                        pass_fds=(ours.fileno(),))
        grantor.wait("ok registered")
        for command in ("resume", "grant screen", "start wired 7"):
            self.assertIn("ok", grantor.send(command))
        command = [BIN / "aa-qa-display", "--test-managed-usb=0", f"--test-input-token-fd={theirs.fileno()}",
                   "--test-only-autostart", "--test-only-control-stdin", "--video-path=software",
                   "--video-socket", self.video, "--input-socket", self.input]
        display = Child(self, command, self.env, pass_fds=(theirs.fileno(),))
        grantor.ask("resources", "screen.gate=open")
        # The grantor stays the one consumer.
        self.assertIn("registration=1", grantor.send("resources"))
        display.ask("status", '"state":"projecting"')
        display.ask("status", '"awaiting_idr":false')
        self.assertIn("ok", grantor.send("send-input-token"))
        time.sleep(0.2)
        display.send("touch down 200 200")
        display.send("touch up 200 200")
        display.ask("status", '"input_sent":2')

        # A live display that lets go of the screen: the next one waits for the confirmation.
        display.send("stop")
        fields = dict(word.split("=", 1) for word in
                      grantor.ask("resources", "screen.gate=closed").split() if "=" in word)
        self.assertNotEqual(fields["screen.retiring_attachment"], "0")
        display.send("start")
        time.sleep(0.5)
        self.assertIn("screen.gate=closed", grantor.send("resources"))
        self.assertIn("ok", grantor.send(
            f"confirm-screen-retired {fields['screen.grant']} {fields['screen.retiring_attachment']}"))
        grantor.ask("resources", "screen.gate=open")

        # The end of the session closes the socket; the display attaches again by itself.
        self.assertIn("ok", grantor.send("start wired 0"))
        display.wait('"code":"transport_closed"')
        display.process.terminate()
        self.assertEqual(display.process.wait(15), 0)
        self.assertIn("registration=1", grantor.send("resources"))


if __name__ == "__main__":
    unittest.main()
