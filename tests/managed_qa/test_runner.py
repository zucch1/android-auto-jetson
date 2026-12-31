# SPDX-License-Identifier: GPL-3.0-or-later
"""The managed live runner (#269): what it judges, how it stops, what it puts back.

usage: test_runner.py BIN_DIR [unittest args]. Host only: no phone, no helper,
no radio, no sound output. Fake programs play a Jetson that behaves, and one
rule broken at a time. `RealPrograms` runs the same rows against the real grantor
and display, so the fakes cannot drift from the real answers unnoticed.
"""
import contextlib
import fcntl
import io
import itertools
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import unittest
import unittest.mock

ROOT = Path(__file__).resolve().parents[2]
BIN = Path(sys.argv.pop(1)).resolve()
sys.path.insert(0, str(ROOT / "tools/managed-qa"))
import bench  # noqa: E402
import judging  # noqa: E402
import managed_qa  # noqa: E402
import rows  # noqa: E402

EMPTY = '{"schema_version":2,"next_phone_id":1,"phones":[]}\n'
PROGRAMS = ("aa-qa-receiver", "aa-qa-worker", "aa-qa-helper", "aa-qa-display", "aa-test-grantor")
TOOLS = ("pw-cli", "pw-dump", "systemctl", "sudo", "busctl", "nmcli", "iw", "ip", "resolvectl", "pgrep", "aa-hfp-link")


class Judging(unittest.TestCase):
    def row(self, body):
        return judging.Row("x", "x", {"a": "first", "b": "second"}).run(body)

    def test_only_observed_checks_pass(self):
        self.assertEqual(self.row(lambda row: None).status, "BLOCKED")
        self.assertEqual(self.row(lambda row: row.passed("a")).status, "BLOCKED")
        self.assertEqual(self.row(lambda row: (row.passed("a"), row.passed("b"))).status, "PASS")
        self.assertEqual(judging.worst([]), "BLOCKED")

    def test_a_stop_blocks_what_was_not_reached(self):
        def body(row):
            row.passed("a")
            raise judging.Blocked("no phone")
        row = self.row(body)
        self.assertEqual([(status, why) for _, _, status, why in row.judged()],
                         [("PASS", ""), ("BLOCKED", "not reached: no phone")])

    def test_a_failure_counts_wherever_it_happens(self):
        def body(row):
            row.passed("a")
            row.passed("b")
            raise judging.Failed("the receiver ended")
        self.assertEqual(self.row(body).status, "FAIL")

        def later(row):
            row.failed("a", "wrong once")
            row.passed("a")
            row.passed("b")
        self.assertEqual(self.row(later).status, "FAIL")

    def test_addresses_and_phone_names_are_redacted(self):
        text = bench.redact("dev_AA_BB_CC_DD_EE_FF aa:bb:cc:dd:ee:01 My Phone", ["My Phone"])
        self.assertEqual(text, "dev_<address> <address> <phone>")


class Fixture(unittest.TestCase):
    """A machine with an installation, a USB phone and the fake programs."""

    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.dir = Path(holder.name)
        for name in ("bin", "build", "usb/1-1", "state", "etc", "run"):
            (self.dir / name).mkdir(parents=True, mode=0o700)
        for name in TOOLS:
            (self.dir / "bin" / name).symlink_to(ROOT / "tests/managed_qa/fake_bench.py")
        # The helper's standard input is a directory, the lease, which a Python program cannot start with.
        (self.dir / "bin/sudo").rename(self.dir / "etc/sudo")
        (self.dir / "bin/sudo").write_text('#!/bin/sh\ncase "$*" in *aa-qa-helper\\ --*) exec </dev/null;; esac\n'
                                           'exec "$FAKE_DIR/etc/sudo" "$@"\n')
        (self.dir / "bin/sudo").chmod(0o755)
        for name in PROGRAMS:
            (self.dir / "build" / name).symlink_to(ROOT / "tests/managed_qa/fake_bench.py")
        self.phone = self.dir / "usb/1-1/idVendor"
        self.phone.touch()
        self.approved = self.dir / "state/approved-phones.json"
        self.approved.write_text(EMPTY)
        (self.dir / "key").touch(mode=0o600)
        self.log = self.dir / "shims"
        self.log.touch()
        environment = {"PATH": f"{self.dir}/bin:{os.environ['PATH']}", "SHIM_LOG": str(self.log),
                       "FAKE_DIR": str(self.dir), "FAKE_FAULTS": "", "XDG_RUNTIME_DIR": str(self.dir / "run"),
                       "QT_QPA_PLATFORM": "offscreen", "PYTHONDONTWRITEBYTECODE": "1"}
        patched = unittest.mock.patch.dict(os.environ, environment)
        patched.start()
        self.addCleanup(patched.stop)
        self.patch(bench, RUN=self.dir / "helper-run", HFP_TOOL=self.dir / "bin/aa-hfp-link")
        self.patch(bench, INSTALLED=self.dir / "etc", USB=self.dir / "usb", RECEIVERS=(), BUILDS=(), UNPLUGGED=0.2)
        everywhere = bench.running  # other tests may run at the same time
        self.patch(bench, running=lambda names: [(name, pid) for name, pid in everywhere(names)
                                                 if self.owned(Path(f"/proc/{pid}/environ"))])
        self.patch(rows, QUIET=0.4, SETTLE=0.15, START=6.0, WAIT=3.0, RELEASE_MS=2000)

    def patch(self, target, **values):
        for name, value in values.items():
            self.addCleanup(setattr, target, name, getattr(target, name))
            setattr(target, name, value)

    def run_rows(self, names, *arguments, faults="", make_bench=bench.Bench, out="out"):
        os.environ["FAKE_FAULTS"] = faults
        options = managed_qa.parse([
            "run", "--build", str(self.dir / "build"), "--out", str(self.dir / out), "--rows", names,
            "--store", str(self.dir / "state"), "--credential", str(self.dir / "key"), "--usb-port", "1-1",
            "--busy-flag", str(self.dir / "busy"), "--unplug", f"rm {self.phone}", "--plug", f"touch {self.phone}",
            "--kills", "2", "--cycles", "2", *arguments])
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            code = managed_qa.run(options, make_bench)
        self.result = json.loads((self.dir / out / "result.json").read_text())
        return code

    def status(self, row, check=None):
        found = next(one for one in self.result["rows"] if one["row"] == row)
        if check is None:
            return found["status"]
        return next(one["status"] for one in found["checks"] if one["check"] == check)

    def assert_clean(self, out="out"):
        self.assertEqual(self.result["not_restored"], [])
        self.assertFalse((self.dir / out / "restore.json").exists())
        self.assertEqual(list((self.dir / "run").glob("aa-managed-qa.*")), [])
        calls = self.log.read_text().splitlines()
        self.assertEqual(sum(call.startswith("pw-cli destroy aa_managed_qa_") for call in calls),
                         sum(call.startswith("pw-cli create-node") for call in calls))
        self.assertEqual(sum(call.endswith("Trusted b false") for call in calls),
                         sum(call.endswith("Trusted b true") for call in calls))
        ours = [entry for entry in Path("/proc").glob("[0-9]*/environ") if entry.parent.name != str(os.getpid()) and
                self.owned(entry)]
        self.assertEqual(ours, [])
        with open(self.dir / "etc/.probe", "w"):
            pass
        fd = os.open(self.dir / "etc", os.O_RDONLY)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)  # the lease was given back
        os.close(fd)

    def kill_runner(self, *arguments):
        """Kills a runner while its screen process shows row 5."""
        code = ("import sys, pathlib; sys.path.insert(0, sys.argv[1]); import bench, managed_qa;"
                "root = pathlib.Path(sys.argv[2]); bench.INSTALLED = root / 'etc'; bench.USB = root / 'usb';"
                "bench.RUN = root / 'helper-run'; bench.HFP_TOOL = root / 'bin/aa-hfp-link';"
                "bench.RECEIVERS = bench.BUILDS = (); managed_qa.main(sys.argv[3:])")
        runner = subprocess.Popen(
            [sys.executable, "-c", code, ROOT / "tools/managed-qa", self.dir, "run", "--build", self.dir / "build",
             "--out", self.dir / "out", "--rows", "5", "--store", self.dir / "state", "--credential",
             self.dir / "key", "--usb-port", "1-1", "--busy-flag", self.dir / "busy", *arguments],
            stdout=subprocess.DEVNULL)
        try:
            bench.wait_for(lambda: (self.dir / "out/raw/display.log").exists(), 20, "the screen process")
        finally:
            runner.kill()
            runner.wait()

    def restore(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(managed_qa.main(["restore", "--out", str(self.dir / "out")]), 0)

    def owned(self, entry):
        try:
            return f"FAKE_DIR={self.dir}".encode() in entry.read_bytes().split(b"\0")
        except OSError:
            return False


class RowFixture(Fixture):
    def check(self, row, faults, wrong, *arguments):
        code = self.run_rows(row, *arguments, faults=faults)
        self.assertEqual(self.status(row, wrong), "FAIL", json.dumps(self.result["rows"], indent=1))
        self.assertEqual(code, 1)
        self.assert_clean()


class Rows(RowFixture):
    def test_a_receiver_that_follows_the_rules(self):
        # Row 9 stays BLOCKED without a real sleep, and #455 without a person.
        code = self.run_rows("4,5,496,455,9", "--video-path", "gpu_zero_copy")
        self.assertEqual({one["row"]: one["status"] for one in self.result["rows"]},
                         {"4": "PASS", "5": "PASS", "496": "PASS", "455": "BLOCKED", "9": "BLOCKED"},
                         json.dumps(self.result["rows"], indent=1))
        blocked = [one["check"] for row in self.result["rows"] for one in row["checks"] if one["status"] != "PASS"]
        self.assertEqual(blocked, ["phone_shows", "suspend"])
        self.assertEqual(code, 3)
        self.assert_clean()

    def test_row_2_judges_the_proof_programs(self):
        self.phone.unlink()  # no standalone session here
        proofs = self.dir / "proofs.py"
        self.patch(bench, PROOFS=proofs)
        # No shipped program counts as present: a host test must not start an installed one.
        self.patch(rows, command=lambda *argv, **_: subprocess.CompletedProcess(argv, 1, "", ""))
        answers = "print(sys.argv[2] + ': clear'); sys.exit()\n"
        quiet = "sys.exit('no mode switch is in progress')\n"
        left = "print('a: clear'); print('b: not clear: a table is left'); sys.exit(1)\n"
        for name, check, proof, code, refused, helper in (
                ("clear", answers, quiet, 3, "PASS", "PASS"), ("left", left, quiet, 3, "PASS", "BLOCKED"),
                ("silent", "sys.exit()\n", quiet, 3, "PASS", "BLOCKED"),
                ("eager", answers, "print('proven')\n", 1, "FAIL", "PASS")):
            with self.subTest(name):
                proofs.write_text(f"import sys\nif sys.argv[1] == '--check':\n    {check}{proof}")
                self.assertEqual(self.run_rows("2", out=name), code)
                self.assertEqual([self.status("2", one) for one in ("proof_refused", "proof_helper", "switch")],
                                 [refused, helper, "BLOCKED"])
                self.assertEqual("a table is left" in json.dumps(self.result), name == "left")
                self.assert_clean(name)

    def test_row_4_a_session_nobody_asked_for(self):
        self.check("4", "autostart", "no_start")

    def test_row_9_a_late_resume(self):
        self.check("9", "old_resume", "old_resume")

    def test_row_9_a_sleep_that_did_not_happen(self):
        self.assertEqual(self.run_rows("9", "--suspend", "10"), 3)
        self.assertEqual(self.status("9", "suspend"), "BLOCKED")
        self.assertEqual(self.status("9", "restart"), "PASS")
        self.assertIn("sudo -n rtcwake -d /dev/rtc0 -m mem -s 10", self.log.read_text())

    def test_row_9_no_sleep_with_the_desktop_running(self):
        (self.dir / "desktop").touch()
        self.assertEqual(self.run_rows("9", "--suspend", "10"), 3)
        self.assertEqual(self.status("9", "suspend"), "BLOCKED")
        self.assertNotIn("rtcwake", self.log.read_text())

    def test_row_9_a_proof_after_the_deadline(self):
        self.patch(rows, RELEASE_MS=500)
        self.check("9", "late_proof", "cycles")

    def test_row_455_other_usb_devices(self):
        for name, kind in (("1-2", "02"), ("1-3", "09")):
            (self.dir / "usb" / name).mkdir()
            (self.dir / "usb" / name / "bDeviceClass").write_text(kind + "\n")
        (self.dir / "usb/1-2/serial").write_text("1\n")
        self.run_rows("455")
        self.assertEqual((self.status("455", "prompt"), self.status("455", "yes")), ("PASS", "PASS"))

    def test_row_455_a_probe_under_the_barrier(self):
        self.patch(rows, QUIET=2.0)  # a busy computer needs a moment to show the probe
        self.check("455", "early_probe", "barrier")

    def test_row_455_asking_again(self):
        self.patch(rows, QUIET=2.0)  # a busy computer needs a moment to ask again
        self.check("455", "ask_again", "no")

    def test_row_455_an_approval_that_was_not_saved(self):
        self.check("455", "not_durable", "yes")

    def test_row_455_an_approval_on_a_slow_disk(self):
        self.run_rows("455", faults="slow_disk")
        self.assertEqual(self.status("455", "yes"), "PASS")

    def test_row_455_never_touches_the_real_phone_list(self):
        before = self.approved.stat()
        self.run_rows("455")
        self.assertEqual(self.status("455", "yes"), "PASS")
        self.assertEqual((self.approved.stat().st_mtime_ns, self.approved.read_text()), (before.st_mtime_ns, EMPTY))

    def test_row_496_no_restart(self):
        self.patch(rows, START=2.0)
        self.check("496", "no_restart", "apply")

    def test_row_496_a_new_session_without_a_picture(self):
        # The old session's frames arrive until its video closes, and the screen process keeps its count.
        self.patch(rows, START=2.0)
        self.check("496", "no_new_picture", "apply")

    def test_row_496_a_restart_the_consumer_can_see(self):
        self.check("496", "state_changed", "apply")
        self.check_again("new_projection")

    def check_again(self, fault):
        self.assertEqual(self.run_rows("496", faults=fault, out="again"), 1)
        self.assertEqual(self.status("496", "apply"), "FAIL")

    def test_row_496_a_phone_that_never_took_1080p60(self):
        self.assertEqual(self.run_rows("496", faults="no_full_hd"), 3)
        self.assertEqual((self.status("496", "apply"), self.status("496", "fallback")), ("PASS", "BLOCKED"))


class ScreenRow(RowFixture):
    def test_row_5_decoding_while_hidden(self):
        self.check("5", "decode_hidden", "hidden")

    def test_row_5_touches_while_hidden(self):
        self.check("5", "touch_hidden", "input")

    def test_row_5_silence_while_hidden(self):
        self.check("5", "sound_stops", "sound")

    def test_row_5_a_new_screen_that_did_not_wait(self):
        self.check("5", "no_confirm", "live_ui")

    def test_row_5_a_crash_that_ends_the_session(self):
        self.check("5", "new_session_on_crash", "kills")

    def test_row_5_a_screen_process_that_crashes_by_itself(self):
        self.assertEqual(self.run_rows("5", faults="display_dies"), 1)
        self.assertEqual(self.status("5"), "FAIL")

    def test_row_5_does_not_pass_on_a_still_picture_or_the_wrong_path(self):
        self.assertEqual(self.run_rows("5", faults="still_picture"), 3)
        self.assertEqual(self.status("5", "hidden"), "BLOCKED")
        self.assertEqual(self.status("5", "gpu"), "BLOCKED")
        self.assertEqual(self.status("5", "kills"), "PASS")


class Radio(RowFixture):
    """The Wi-Fi rows with a helper, a hotspot, an uplink and a person who does what is asked."""

    def setUp(self):
        super().setUp()
        self.policy = self.dir / "etc/ap.conf"
        self.policy.write_text("v1 wlan0 US jurisdiction-confirmed 5277 44\n")
        self.policy.chmod(0)  # only root may read it
        (self.dir / "uplink").touch()
        self.approved.write_text(json.dumps({"schema_version": 2, "next_phone_id": 9, "phones": [
            {"phone_id": 7, "identity": {"kind": "wired"}},
            {"phone_id": 8, "identity": {"kind": "wireless", "bond_address": "AA:BB:CC:DD:EE:01",
                                         "adapter": "AA:BB:CC:DD:EE:FF"}}]}))
        self.asked = []
        self.patch(bench.Bench, person=self.person)
        self.patch(rows, ATTEMPT=4.0, PLUG=0.6)

    def person(self, text, answer=False):
        self.asked.append(text)
        if "Bluetooth off" in text:
            (self.dir / "bluetooth-off").touch()
        if "Bluetooth back on" in text:
            (self.dir / "bluetooth-off").unlink()
            self.phone.unlink(missing_ok=True)

    def run_radio(self, names, *arguments, **options):
        return self.run_rows(names, "--transport", "radio", "--phone-name", "Test's phone", "--attended", *arguments,
                             **options)

    def assert_clean(self, out="out"):
        super().assert_clean(out)
        self.assertEqual([name for name in ("hotspot", "helper-run", "hands-free", "bluetooth-off")
                          if (self.dir / name).exists()], [])
        self.assertTrue((self.dir / "uplink").exists())

    def test_a_receiver_that_follows_the_rules(self):
        code = self.run_radio("4,7,5,496", "--video-path", "gpu_zero_copy")
        self.assertEqual([one["check"] for row in self.result["rows"] for one in row["checks"]
                          if one["status"] != "PASS"], [], json.dumps(self.result["rows"], indent=1))
        self.assertEqual(code, 0)
        self.assertNotIn("AA:BB", json.dumps(self.result))
        self.assert_clean()

    def test_row_5_touches_while_hidden(self):
        code = self.run_radio("5", faults="touch_hidden")
        self.assertEqual(self.status("5", "input"), "FAIL", json.dumps(self.result["rows"], indent=1))
        self.assertEqual(code, 1)
        self.assert_clean()

    def test_sleep_and_revoke(self):
        self.patch(bench.Bench, hotspot=lambda one: (self.dir / "hotspot").exists())
        self.patch(rows, MINUTE=1.0)
        self.run_radio("9,6", "--revoke-minutes", "1")
        self.assertEqual([one["check"] for row in self.result["rows"] for one in row["checks"]
                          if one["status"] != "PASS"], ["suspend"], json.dumps(self.result["rows"], indent=1))
        self.assert_clean()

    def test_row_4_a_wait_the_cable_ended(self):
        self.run_radio("4", faults="plug_ends_wait")
        self.assertNotEqual(self.status("4", "wait_kept"), "PASS")
        self.assertIn("Bluetooth back on", self.asked[-1])  # also when the row stops midway
        self.assert_clean()

    def test_row_6_a_proof_after_the_deadline(self):
        self.patch(rows, MINUTE=0.2, RELEASE_MS=500)
        self.assertEqual(self.run_radio("6", "--revoke-minutes", "1", faults="late_proof"), 1)
        self.assertEqual(self.status("6", "proof_1"), "FAIL")
        self.assert_clean()

    def after_a_revoke(self, fault, status):
        self.patch(rows, MINUTE=0.2)
        self.run_radio("6", "--revoke-minutes", "1", faults=fault)
        self.assertEqual((self.status("6", "proof_1"), self.status("6", "again_1")), ("PASS", status),
                         json.dumps(self.result["rows"], indent=1))
        self.assert_clean()

    def test_row_6_a_slow_phone_is_asked_again(self):
        self.after_a_revoke("slow_phone", "PASS")
        self.assertIn("ended in phone_handoff", self.result["rows"][0]["notes"][0])

    def test_row_6_a_phone_that_hangs_up_is_asked_again(self):
        self.after_a_revoke("phone_hangs_up", "PASS")
        self.assertIn("ended in phone_hung_up", self.result["rows"][0]["notes"][0])

    def test_row_6_a_phone_that_never_comes_back(self):
        self.after_a_revoke("phone_never_comes", "FAIL")

    def test_row_6_a_hotspot_that_does_not_come_back(self):
        self.after_a_revoke("hotspot_fails", "FAIL")
        self.assertIn("ap_activation", json.dumps(self.result))

    def test_row_6_wifi_that_stays_taken_after_an_attempt(self):
        self.after_a_revoke("wifi_stuck", "FAIL")

    def test_row_7_a_revoke_that_drops_hands_free(self):
        self.check("7", "drops_hands_free", "hands_free", "--transport", "radio", "--phone-name", "Test's phone")

    def test_row_535_bluetooth_taken_back_again_and_again(self):
        self.patch(rows, TAKES=3, RETRY=0.1)
        self.assertEqual(self.run_radio("535"), 0, json.dumps(self.result["rows"], indent=1))
        self.assert_clean()

    def test_row_535_a_bluetooth_service_that_hangs(self):
        self.patch(rows, TAKES=3, RETRY=0.1)
        self.assertEqual(self.run_radio("535", faults="bluez_hangs"), 1)
        self.assertEqual(self.status("535", "alive"), "FAIL")
        self.assertIn("release 1", json.dumps(self.result))

    def test_row_535_without_a_phone_that_connects_proves_nothing(self):
        self.patch(rows, TAKES=3, RETRY=0.1)
        self.assertEqual(self.run_radio("535", faults="phone_stays_away"), 3)
        self.assertEqual(self.status("535", "met"), "BLOCKED")

    def test_a_policy_it_cannot_read_stops_the_run(self):
        (self.dir / "no-sudo").touch()
        self.assertEqual(self.run_radio("5"), 3)
        self.assertIn("ap.conf", self.result["refused"][0])
        self.assertTrue((self.dir / "uplink").exists())

    def test_it_refuses_from_an_ssh_session_over_that_wifi(self):
        os.environ["SSH_CONNECTION"] = "192.0.2.9 50000 192.0.2.5 22"
        self.addCleanup(os.environ.pop, "SSH_CONNECTION")
        self.assertEqual(self.run_radio("5"), 3)
        self.assertIn("connect over the cable", self.result["refused"][0])

    def test_restore_after_a_kill_takes_the_hotspot_down(self):
        self.kill_runner("--transport", "radio", "--phone-name", "Test's phone")
        self.assertTrue((self.dir / "hotspot").exists())
        self.restore()
        self.assertEqual([name for name in ("hotspot", "helper-run") if (self.dir / name).exists()], [])
        self.assertTrue((self.dir / "uplink").exists())


class Stops(Fixture):
    def test_a_receiver_that_dies_fails_the_row(self):
        self.assertEqual(self.run_rows("5", faults="receiver_dies"), 1)
        self.assertEqual(self.status("5"), "FAIL")
        self.assert_clean()

    def test_a_receiver_that_cannot_start_is_blocked(self):
        (self.dir / "build/aa-qa-receiver").unlink()
        (self.dir / "build/aa-qa-receiver").symlink_to("/bin/false")
        self.assertEqual(self.run_rows("4"), 3)
        self.assertIn("no ready event", json.dumps(self.result))
        self.assert_clean()

    def test_no_phone_is_blocked(self):
        self.phone.unlink()
        self.assertEqual(self.run_rows("5,496"), 3)
        self.assertEqual({one["status"] for row in self.result["rows"] for one in row["checks"]}, {"BLOCKED"})
        self.assert_clean()

    def test_it_refuses_without_changing_anything(self):
        for name, reason in (("busy", "measurement"), ("installed-receiver", "installed receiver")):
            (self.dir / name).touch()
            self.assertEqual(self.run_rows("4", out=name + "-out"), 3)
            self.assertIn(reason, self.result["refused"][0])
            self.assertFalse((self.dir / "out/restore.json").exists())
            self.assertNotIn("load-module", self.log.read_text())
            (self.dir / name).unlink()
        with self.running_receiver():
            self.assertEqual(self.run_rows("4", out="other"), 3)
            self.assertIn("aa-qa-worker is running", self.result["refused"][0])
        (self.dir / "key").chmod(0o644)
        self.assertEqual(self.run_rows("4", out="key-out"), 3)
        self.assertIn("credential", self.result["refused"][0])

    @contextlib.contextmanager
    def running_receiver(self):
        other = subprocess.Popen([self.dir / "build/aa-qa-worker"])
        bench.RECEIVERS = ("aa-qa-worker",)
        try:
            bench.wait_for(lambda: any(pid == other.pid for _, pid in bench.running(bench.RECEIVERS)), 5, "worker")
            yield
        finally:
            bench.RECEIVERS = ()
            other.kill()
            other.wait()

    def test_an_installed_program_keeps_the_bench_out(self):
        fd = os.open(self.dir / "etc", os.O_RDONLY)
        self.addCleanup(os.close, fd)
        fcntl.flock(fd, fcntl.LOCK_SH)
        self.assertEqual(self.run_rows("4"), 3)
        self.assertIn("installed Android Auto program", self.result["refused"][0])

    def test_the_installed_helper_is_stopped_and_comes_back(self):
        (self.dir / "helper").touch()
        self.assertEqual(self.run_rows("4"), 0)
        calls = self.log.read_text()
        self.assertLess(calls.index("sudo -n systemctl stop"), calls.index("sudo -n systemctl start"))
        self.assertTrue((self.dir / "helper").exists())
        self.assert_clean()

    def test_a_helper_it_may_not_stop_blocks_the_run(self):
        (self.dir / "helper").touch()
        (self.dir / "no-sudo").touch()
        self.assertEqual(self.run_rows("4"), 3)
        self.assertIn("sudo systemctl stop aa-system-helper.service", self.result["refused"][0])
        self.assertTrue((self.dir / "helper").exists())

    def test_what_could_not_be_put_back_is_reported_and_can_be_retried(self):
        (self.dir / "helper").touch()
        (self.dir / "helper-broken").touch()
        self.assertEqual(self.run_rows("4"), 4)
        self.assertIn("sudo -n systemctl start aa-system-helper.service", self.result["not_restored"])
        (self.dir / "helper-broken").unlink()
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(managed_qa.main(["restore", "--out", str(self.dir / "out")]), 0)
        self.assertTrue((self.dir / "helper").exists())
        self.assertFalse((self.dir / "out/restore.json").exists())

    def test_a_signal_stops_the_run_and_puts_everything_back(self):
        timer = threading.Timer(2.0, os.kill, (os.getpid(), signal.SIGTERM))
        timer.start()
        self.addCleanup(timer.cancel)
        self.assertEqual(self.run_rows("5,9", "--kills", "50"), 3)
        self.assertEqual(self.status("9"), "BLOCKED")
        self.assertIn("SIGTERM", json.dumps(self.result))
        self.assert_clean()

    def test_a_killed_runner_leaves_no_programs_and_a_journal(self):
        (self.dir / "helper").touch()
        self.kill_runner()
        self.assertFalse((self.dir / "helper").exists())
        bench.wait_for(lambda: not [entry for entry in Path("/proc").glob("[0-9]*/environ")
                                    if entry.parent.name != str(os.getpid()) and self.owned(entry)], 10,
                       "the end of every program")
        self.restore()
        self.assertTrue((self.dir / "helper").exists())
        self.assertEqual(list((self.dir / "run").glob("aa-managed-qa.*")), [])
        self.assertIn("pw-cli destroy aa_managed_qa_", self.log.read_text())
        self.assertFalse((self.dir / "sink").exists())


class ScriptedBench(bench.Bench):
    """The real grantor and display. The scripted phone replaces the receiver and its phone."""

    sessions = itertools.count(1)

    def start_receiver(self):
        self.expected_exit = False
        fixture = ROOT / "tests/fixtures/media/h264_720p30_baseline_90f.h264"
        self.receiver = bench.Child("aa-scripted-phone", [BIN / "aa-scripted-phone", fixture, *self.sockets,
                                                          "org.custom.AndroidAutoTestGrantor"],
                                    self.raw / "receiver.log", self.env)
        self.receiver.find(lambda line: '"event":"ready"' in line, 0, 10, "ready event")

    def workers(self):
        return [(self.receiver.process.pid, "its one session")]

    def sessions_begun(self):
        return next(self.sessions)

    def forwarded(self):
        return len(self.receiver.events("touch"))


@unittest.skipIf(Path("/etc/android-auto-receiver").exists(), "an installation is present")
class RealPrograms(Fixture):
    def setUp(self):
        super().setUp()
        for name in PROGRAMS:
            (self.dir / "build" / name).unlink()
            (self.dir / "build" / name).symlink_to(BIN / name)
        self.patch(bench, INSTALLED=Path("/etc/android-auto-receiver"))
        self.patch(rows, QUIET=1.0, SETTLE=0.3, START=15.0, WAIT=10.0, RELEASE_MS=5000)

    def test_row_5_with_the_real_grantor_and_display(self):
        self.run_rows("5", make_bench=ScriptedBench)
        status = {check["check"]: check["status"] for check in self.result["rows"][0]["checks"]}
        # The scripted phone has no sound, and this display decodes in software.
        self.assertEqual({name for name in status if status[name] != "PASS"}, {"sound", "gpu"},
                         json.dumps(self.result["rows"], indent=1))

    def test_the_real_display_comes_back_after_the_receiver_closed_its_video(self):
        # #496 relies on it: nobody tells the screen process to start again.
        def body(row, one):
            grantor = rows.begin(one)
            rows.admit(one)
            rows.start_session(one)
            rows.show(one)
            mark = len(one.screen.lines)
            grantor.must("start wired 0")
            one.screen_closed(mark)
            shown = rows.frames(one)
            rows.confirm_retired(one)
            rows.start_session(one)
            rows.picture(one, since=shown)
            row.passed("return")
        self.patch(rows, row5=body)
        self.run_rows("5", make_bench=ScriptedBench)
        self.assertEqual(self.status("5", "return"), "PASS", json.dumps(self.result["rows"], indent=1))

    def test_row_4_with_the_real_receiver_and_no_phone(self):
        # A copy with only a stand-in worker beside it never opens this host's USB devices.
        made = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", "-", "-out", "-",
                               "-days", "2", "-subj", "/CN=test"], capture_output=True, text=True, check=True).stdout
        key, end, certificate = made.partition("-----END PRIVATE KEY-----\n")
        (self.dir / "key").write_text(certificate + key + end)  # certificate first
        for name in ("aa-qa-receiver", "aa-qa-worker"):
            (self.dir / "build" / name).unlink()
        shutil.copy(BIN / "aa-qa-receiver", self.dir / "build/aa-qa-receiver")
        (self.dir / "build/aa-qa-worker").symlink_to("/bin/false")
        self.assertEqual(self.run_rows("4"), 3)
        self.assertIn("approved phone", self.result["rows"][0]["checks"][0]["detail"])
        self.assertIn("ok registered", (self.dir / "out/raw/grantor.log").read_text())
        self.assert_clean()


if __name__ == "__main__":
    unittest.main()
