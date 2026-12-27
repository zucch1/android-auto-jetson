# SPDX-License-Identifier: GPL-3.0-or-later
"""A disposable installation, with no access to a service manager or phone."""
import contextlib
import ctypes
import hashlib
import io
import json
import os
from pathlib import Path
import pwd
import re
import signal
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.mode import mode as m
from tools.mode import retire

PROBE = sys.argv.pop(1)
NAME = "org.example.Infotainment"


class Installation(unittest.TestCase):
    """A provisioned installation after its reboot, with stand-ins for the three proofs."""

    def setUp(self):
        self.addCleanup(os.umask, os.umask(0o022))
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.enterContext(patch.multiple(m, ROOT=root, OWNER=os.getuid(), PINS={}))
        self.config = root / m.CONFIG
        self.config.mkdir(parents=True)
        self.state = self.config / "mode.conf"
        for role, path in m.IMAGES.items():
            image = root / path
            image.parent.mkdir(parents=True, exist_ok=True)
            image.write_bytes(role.encode())
            m.PINS[role] = hashlib.sha256(image.read_bytes()).hexdigest()
        for path, _ in m.overrides():
            path.parent.parent.mkdir(parents=True)
        self.boot = root / "proc/sys/kernel/random/boot_id"
        self.boot.parent.mkdir(parents=True)
        self.boot.write_text("a" * 36 + "\n")
        self.assertEqual(self.admit(), 0)
        m.provision(m.TEST)
        self.boot.write_text("b" * 36 + "\n")
        self.stand_ins()

    def stand_ins(self):
        for owner, fields in m.PROOFS.items():
            self.hook(owner, f'echo "$1 {owner} {fields}"')

    def hook(self, owner, command):
        path = self.config / ("retire-" + owner)
        path.write_text("#!/bin/sh\n" + command + "\n")
        path.chmod(0o700)

    def admit(self, test=False):
        return subprocess.run([PROBE, self.config.parent] + ([m.TEST] if test else [])).returncode

    def manage(self):
        m.switch(m.TEST, "managed", NAME)


class Mode(Installation):
    def test_standalone_and_round_trip(self):
        self.assertEqual(self.admit(), 0)
        self.assertEqual(self.admit(True), 2)
        with patch.object(os, "execv", side_effect=SystemExit) as run:
            with self.assertRaises(SystemExit):
                m.launch(m.TEST, "wireless", "--pairing-only")
            path = "/usr/bin/aa-wireless-receiver"
            run.assert_called_once_with(path, [path, "--pairing-only"])
        self.manage()
        self.assertEqual(self.state.read_text(), f"managed\nconsumer={NAME}\n")
        self.assertEqual(self.admit(), 2)
        self.assertEqual(self.admit(True), 1)
        with self.assertRaises(ValueError):
            m.launch("", "helper")
        for role, relative in m.IMAGES.items():
            with patch.object(os, "execve", side_effect=SystemExit) as run:
                with self.assertRaises(SystemExit):
                    m.launch(m.TEST, role)
                self.assertEqual(run.call_args.args[1], ["/" + relative, m.TEST])
            with (m.ROOT / relative).open("rb") as image:
                m.verify("AA-mode-v1:" + role, os.dup(image.fileno()))
        m.switch(m.TEST, "standalone")
        self.assertEqual(self.admit(), 0)

    def test_each_old_image_blocks_both_units_before_exec_even_after_rollback(self):
        self.manage()
        for role, relative in m.IMAGES.items():
            path = m.ROOT / relative
            path.write_bytes(b"old")
            with patch.object(os, "execve") as run:
                for unit in ("wireless", "helper"):
                    with self.assertRaisesRegex(ValueError, "incompatible " + role):
                        m.launch(m.TEST, unit)
                run.assert_not_called()
            path.write_bytes(role.encode())
        with (m.ROOT / m.IMAGES["wired"]).open("rb") as wrong:
            with self.assertRaisesRegex(ValueError, "wrong running"):
                m.verify("helper", os.dup(wrong.fileno()))
        (m.ROOT / m.IMAGES["helper"]).unlink()
        m.switch(m.TEST, "standalone")  # no version gate going back
        self.assertEqual(self.admit(), 0)

    def test_delay_serializes_starts_and_competing_switches(self):
        original = m.proof
        seen = []

        def delayed(owner, nonce, target):
            self.assertEqual(self.state.read_text(), "switching\n")
            self.assertEqual(self.admit(), 2)
            with self.assertRaises(BlockingIOError):
                m.switch(m.TEST, "standalone")
            with self.assertRaises(BlockingIOError):
                m.launch(m.TEST, "helper")
            seen.append((owner, target))
            original(owner, nonce, target)

        with patch.object(m, "proof", delayed):
            self.manage()
            m.switch(m.TEST, "standalone")
        self.assertEqual(seen, [(o, t) for t in ("managed", "standalone") for o in m.PROOFS])

    def test_ambiguous_proof_both_directions(self):
        for target in ("managed", "standalone"):
            if target == "standalone":
                self.manage()
            for owner in m.PROOFS:
                self.hook(owner, 'echo "stale or partial"')
                with self.assertRaisesRegex(ValueError, "unproven"):
                    self.manage() if target == "managed" else m.switch(m.TEST, target)
                self.assertEqual(self.state.read_text(), "switching\n")
                self.assertEqual(self.admit(), 2)
                self.assertEqual(self.admit(True), 2)
                self.hook(owner, f'echo "$1 {owner} {m.PROOFS[owner]}"')

    def test_power_loss_requires_all_proofs_again(self):
        pid = os.fork()
        if pid == 0:
            def interrupt(owner, nonce, target):
                if owner == "receiver":
                    os._exit(77)
            m.proof = interrupt
            self.manage()
            os._exit(1)
        self.assertEqual(os.waitpid(pid, 0)[1], 77 << 8)
        self.assertEqual(self.state.read_text(), "switching\n")
        self.assertEqual(self.admit(), 2)
        with self.assertRaises(ValueError):
            m.launch(m.TEST, "wireless")
        with patch.object(m, "proof", wraps=m.proof) as proof:
            self.manage()
            self.assertEqual([c.args[0] for c in proof.call_args_list], list(m.PROOFS))

    def test_missing_owner_and_mixed_install_during_switch(self):
        (self.config / "retire-helper").unlink()
        with self.assertRaises(FileNotFoundError):
            self.manage()
        self.assertEqual(self.state.read_text(), "switching\n")
        self.hook("helper", f'echo "$1 helper {m.PROOFS["helper"]}"')
        (m.ROOT / m.IMAGES["wired"]).write_bytes(b"old")
        with self.assertRaisesRegex(ValueError, "incompatible wired"):
            self.manage()
        self.assertEqual(self.state.read_text(), "switching\n")

    def test_provision_normalizes_new_and_existing_drop_ins_under_private_umask(self):
        self.addCleanup(os.umask, os.umask(0o077))
        for path, _ in m.overrides():
            path.unlink()
            path.parent.rmdir()
        for existing in (False, True):
            if existing:
                for path, _ in m.overrides():
                    path.parent.chmod(0o700)
                    path.chmod(0o600)
            m.provision(m.TEST)
            for path, _ in m.overrides():
                self.assertEqual(path.parent.stat().st_mode & 0o777, 0o755)
                self.assertEqual(path.stat().st_mode & 0o777, 0o644)
        self.stand_ins()
        self.boot.write_text("c" * 36 + "\n")
        self.manage()

    def test_root_must_reject_inaccessible_user_override(self):
        override = next(path for path, _ in m.overrides() if "user" in path.parts)
        for path in (override.parent, override.parent.parent, override.parent.parent.parent):
            for permissions in (0o700, 0o744, 0o711):
                path.chmod(permissions)
                with self.assertRaises(ValueError):
                    self.manage()
                self.assertEqual(m.current(), "standalone\n")
            path.chmod(0o755)
        with patch.object(os, "listxattr", return_value=["system.posix_acl_access"]):
            with self.assertRaises(ValueError):
                self.manage()
        override.chmod(0o600)
        with self.assertRaises(ValueError):
            self.manage()
        override.chmod(0o644)
        override.parent.parent.chmod(0o700)
        with self.assertRaises(ValueError):
            m.provision(m.TEST)

    def test_recovery_while_timed_out_hook_descendant_is_alive(self):
        # Adopt the orphan so this test can reap it even on a container host.
        prctl = ctypes.CDLL(None).prctl
        set_subreaper = 36  # Linux PR_SET_CHILD_SUBREAPER
        self.assertEqual(prctl(set_subreaper, 1, 0, 0, 0), 0)
        self.addCleanup(prctl, set_subreaper, 0, 0, 0, 0)
        self.hook("helper", 'sleep 20 >/dev/null 2>&1 &\necho $! > "$(dirname "$0")/pid"\nwait')
        run = subprocess.run

        def short_timeout(*args, **kwargs):
            kwargs["timeout"] = 0.5
            return run(*args, **kwargs)

        with patch.object(subprocess, "run", short_timeout), self.assertRaises(subprocess.TimeoutExpired):
            self.manage()
        pid = int((self.config / "pid").read_text())
        try:
            self.assertEqual(m.current(), "switching\n")
            self.hook("helper", f'echo "$1 helper {m.PROOFS["helper"]}"')
            self.manage()
            self.assertEqual(os.waitpid(pid, os.WNOHANG), (0, 0))
        finally:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)

    def test_preconditions(self):
        with m.lease(False), self.assertRaises(BlockingIOError):
            self.manage()
        with self.assertRaises(ValueError):
            m.switch("", "managed", NAME)
        with self.assertRaises(ValueError):
            m.switch(m.TEST, "managed", ":1.2")
        self.boot.write_text("a" * 36 + "\n")
        with self.assertRaises(ValueError):
            self.manage()
        self.boot.write_text("b" * 36 + "\n")
        next(m.overrides())[0].unlink()
        with self.assertRaises(FileNotFoundError):
            self.manage()
        self.assertEqual(self.state.read_text(), "standalone\n")

    def test_path_checks_and_invalid_mode_never_fall_back(self):
        self.state.unlink()
        self.assertEqual(self.admit(), 2)
        with self.assertRaises(ValueError):
            m.current()
        for value in ("", "standalone", "managed\n", "standalone\nextra", "a" * 513):
            m.publish(self.state, value)
            self.assertEqual(self.admit(), 2)
            with self.assertRaises(ValueError):
                m.current()
        m.publish(self.state, "standalone\n")
        self.state.chmod(0o666)
        self.assertEqual(self.admit(), 2)
        self.state.chmod(0o644)
        (self.config / "alias").hardlink_to(self.state)
        self.assertEqual(self.admit(), 2)
        self.state.unlink()
        self.state.symlink_to("absent")
        self.assertEqual(self.admit(), 2)
        with self.assertRaises(ValueError):
            m.current()


NONCE = "5" * 64
UPLINK = "11111111-2222-3333-4444-555555555555\n"
PHONE = "AA:BB:CC:DD:EE:01"
NM_OWNER, BLUEZ_OWNER = (f"busctl.GetNameOwner.{name}" for name in (retire.NM, retire.BLUEZ))
FAKE = """#!/bin/sh
name=${0##*/}
case $name in
busctl) key=$name.$7${9:+.$9} ;;
nmcli) key=$name$6 ;;
setpriv) shift 3; exec "$@" ;;
pw-dump) key=$name; [ "$XDG_RUNTIME_DIR" = "/run/user/%d" ] || exit 1 ;;
*) key=$name ;;
esac
cat "%s/$key" || exit
if [ -f "%s/then.$key" ]; then . "%s/then.$key"; fi
"""


def bus(kind, value):
    return json.dumps({"type": kind, "data": [value]})


def adapter(*uuids):
    """BlueZ with one adapter and a phone, which always lists the Android Auto service itself."""
    return bus("a{oa{sa{sv}}}", {
        "/org/bluez": {"org.bluez.ProfileManager1": {}},
        "/org/bluez/hci0": {"org.bluez.Adapter1": {"UUIDs": {"type": "as", "data": list(uuids)}}},
        "/org/bluez/hci0/dev_X": {"org.bluez.Device1": {"Address": {"type": "s", "data": PHONE},
                                                        "UUIDs": {"type": "as", "data": [retire.AA_PROFILE]}}}})


def sound(*nodes):
    return json.dumps([{"id": 0, "type": "PipeWire:Interface:Core", "info": {"props": {}}},
                       {"id": 1, "type": "PipeWire:Interface:Module", "info": None},
                       *({"id": 9, "type": "PipeWire:Interface:" + kind, "info": {"props": properties}}
                         for kind, properties in nodes)])


def tables(*names):
    return json.dumps({"nftables": [{"metainfo": {"json_schema_version": 1}},
                                    *({"table": {"family": "inet", "name": name}} for name in names)]})


class Proofs(Installation):
    """retire-helper and retire-receiver against a machine made of files and fake tools."""

    def setUp(self):
        super().setUp()
        self.answers = m.ROOT / "answers"
        tools = m.ROOT / "fake-bin"
        for directory in (self.answers, tools):
            directory.mkdir()
        for name in ("busctl", "nmcli", "iw", "nft", "setpriv", "pw-dump"):
            (tools / name).write_text(FAKE % (os.getuid(), self.answers, self.answers, self.answers))
            (tools / name).chmod(0o755)
        self.enterContext(patch.multiple(retire, ROOT=m.ROOT, PATH=f"{tools}:/usr/bin:/bin"))
        self.quiet()

    def put(self, path, value):
        path = m.ROOT / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value)

    def quiet(self):
        """Everything Android Auto held is gone. The Wi-Fi uplink, hands-free and other sound stay."""
        for name in (retire.NM, retire.BLUEZ):
            self.answer(f"busctl.NameHasOwner.{name}", bus("b", True))
        self.answer(NM_OWNER, bus("s", ":1.5"))
        self.answer(BLUEZ_OWNER, bus("s", ":1.6"))
        self.answer(f"busctl.NameHasOwner.{retire.HELPER}", bus("b", False))
        self.answer("busctl.GetManagedObjects", adapter("0000111e-0000-1000-8000-00805f9b34fb"))
        self.answer("nmcli", UPLINK)
        self.answer("nmcli--active", UPLINK)
        self.answer("iw", "phy#0\n\tInterface wlan0\n\t\tifindex 3\n\t\ttype managed\n")
        self.answer("nft", tables("filter"))
        self.answer("pw-dump", sound(("Node", {"media.class": "Audio/Sink", "node.name": "speakers"}),
                                     ("Client", {"application.process.binary": "pipewire-pulse"}),
                                     ("Node", {"media.class": "Stream/Output/Audio", "application.name": "Music"})))
        for then in self.answers.glob("then.*"):
            then.unlink()
        self.put("etc/android-auto-receiver/ap.conf", "v1 wlan0 US jurisdiction-confirmed 5277\n")
        self.put("etc/android-auto-receiver/session.uid", f"{os.getuid()}\n")
        self.put("proc/net/protocols", "protocol  size sockets\nRFCOMM     824      2\nTCP       2432      9\n")
        self.put("sys/kernel/debug/bluetooth/rfcomm", f"AA:BB:CC:DD:EE:FF {PHONE} 1 7\n")
        self.put("sys/bus/usb/devices/1-1/idVendor", "04e8\n")
        self.put("sys/bus/usb/devices/1-1/idProduct", "6860\n")
        (m.ROOT / "sys/bus/usb/devices/1-1:1.0").mkdir(exist_ok=True)
        for name in ("tcp", "tcp6"):  # listening on 22, and a finished connection on 5277
            self.put(f"proc/net/{name}", "  sl  local_address rem_address   st\n   0: 00000000:0016 00000000:0000 0A 0\n"
                                         "   1: 0100007F:149D 0100007F:C001 06 0\n")
        self.put("proc/net/unix", "Num       RefCount Protocol Flags    Type St Inode Path\n"
                                  "0: 00000003 00000000 00000000 0001 03 46231\n"
                                  "0: 00000002 00000000 00010000 0001 01 100 /run/user/1000/bus\n")
        user = pwd.getpwuid(os.getuid())
        self.records = {kind: (Path(user.pw_dir.lstrip("/")) / retire.STATE / f"last-run-{kind}",
                               Path(f"run/user/{user.pw_uid}/aa-last-run-{kind}")) for kind in ("wireless", "wired")}
        for record, started in self.records.values():
            (m.ROOT / record).unlink(missing_ok=True)
            (m.ROOT / started).unlink(missing_ok=True)
        self.record("wireless")
        (m.ROOT / "var/lib/aa-system-helper").mkdir(parents=True, exist_ok=True)
        (m.ROOT / "var/lib/aa-system-helper/ap.credentials.new").unlink(missing_ok=True)

    def answer(self, key, value):
        self.put(self.answers / key, value)

    def silent(self, key):
        (self.answers / key).unlink()

    def record(self, kind, started="a" * 16, **changes):
        """The last run's record as RunRecord.hpp writes it. By default all sound adds up."""
        fields = {"version": 1, "state": "closed", "boot": "b" * 36, "run": "a" * 16, "lost_runs": 0,
                  "sound_tail": "played", **dict.fromkeys(retire.COUNTS, 0), "sound_decoded": 1000,
                  "sound_stretched": 5, "sound_handed_over": 900, "sound_trimmed": 50, "sound_compressed": 15,
                  "sound_discarded": 40, "pictures_dropped": 3, **changes}
        if fields["state"] == "open":
            fields = dict(list(fields.items())[:5])
        self.put(self.records[kind][0], "".join(f"{key} {value}\n" for key, value in fields.items()))
        if started:
            self.put(self.records[kind][1], started + "\n")

    def run_program(self, name, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = retire.main(name, *args)
        self.assertNotIn(PHONE, out.getvalue() + err.getvalue())
        return status, out.getvalue(), err.getvalue()

    @contextlib.contextmanager
    def switching(self):
        with m.lease(True):
            m.publish(self.state, "switching\n")
            yield

    def faults(self):
        """(program, claim, part of the reason, what is wrong with the machine)"""
        ap, port = retire.AP_UUID + "\n", "0100007F:149D 0100007F:C001"
        profile, rfcomm = retire.AA_PROFILE.upper(), "sys/kernel/debug/bluetooth/rfcomm"
        unix = "Num RefCount Protocol Flags Type St Inode Path\n0: 2 0 10000 5 01 7 /run/user/1000/android-auto-receiver/"
        restarted = "echo '{\"data\": [\":1.9\"]}' > \"%s\"\n"

        def silent(key):
            return lambda: self.silent(key)

        def answer(key, value):
            return lambda: self.answer(key, value)

        def put(path, value):
            return lambda: self.put(path, value)

        def stream(kind, **properties):
            return answer("pw-dump", sound((kind, {key.replace("_", "."): value for key, value in properties.items()})))
        yield from (("helper", *fault) for fault in (
            ("ap-inactive", "still up, starting or stopping", answer("nmcli--active", UPLINK + ap)),
            ("ap-inactive", "still in hotspot mode", answer("iw", "\tInterface wlan0\n\t\ttype AP\n")),
            ("ap-inactive", "interface is missing", answer("iw", "\tInterface wlan1\n\t\ttype managed\n")),
            ("ap-inactive", "interface is missing", answer("iw", "\tInterface wlan0\n")),
            ("ap-inactive", "iw failed", silent("iw")),
            ("ap-inactive", "could not be read", answer("nmcli--active", "Error\n")),
            ("ap-inactive", "is not running", answer(f"busctl.NameHasOwner.{retire.NM}", bus("b", False))),
            ("ap-inactive", "restarted", answer("then.nmcli--active", restarted % (self.answers / NM_OWNER))),
            ("ap-inactive", "not a confirmed", put("etc/android-auto-receiver/ap.conf", "v1 wlan0 US no 5277\n")),
            ("credentials-closed", "helper is still running", answer(f"busctl.NameHasOwner.{retire.HELPER}", bus("b", True))),
            ("credentials-closed", "unknown answer", answer(f"busctl.NameHasOwner.{retire.HELPER}", bus("s", "no"))),
            ("credentials-closed", "keeps the hotspot connection", answer("nmcli", ap + UPLINK)),
            ("credentials-closed", "interrupted", put("var/lib/aa-system-helper/ap.credentials.new", "")),
            ("firewall-removed", "still there", answer("nft", tables("filter", retire.AP_TABLE))),
            ("firewall-removed", "nft failed", silent("nft")),
            ("firewall-removed", "could not be read", answer("nft", '{"nftables": []}')),
            ("firewall-removed", "could not be read", answer("nft", "")),
            ("bootstrap-closed", "still open", put(rfcomm, f"AA:BB:CC:DD:EE:FF {PHONE} 1 8\n")),
            ("bootstrap-closed", "could not be read", put(rfcomm, "something else\n")),
            ("bootstrap-closed", "could not be read", lambda: (m.ROOT / rfcomm).unlink()),
            ("bootstrap-closed", "unknown layout", put("proc/net/protocols", "\n")),
            ("profile-absent", "still offers", answer("busctl.GetManagedObjects", adapter(profile))),
            ("profile-absent", "no Bluetooth adapter", answer("busctl.GetManagedObjects", bus("a", {}))),
            ("profile-absent", "is not running", answer(f"busctl.NameHasOwner.{retire.BLUEZ}", bus("b", False))),
            ("profile-absent", "restarted", answer("then.busctl.GetManagedObjects", restarted % (self.answers / BLUEZ_OWNER))),
        ))
        yield from (("receiver", *fault) for fault in (
            ("streams-closed", "still connected", stream("Node", media_class="Stream/Output/Audio",
                                                         application_process_binary="aa-wired-receiver")),
            ("streams-closed", "still connected", stream("Client", application_name="aa-wireless-receiver")),
            ("streams-closed", "does not say whose", stream("Node", media_class="Stream/Output/Audio")),
            ("streams-closed", "PipeWire's state", answer("pw-dump", "[]")),
            ("streams-closed", "pw-dump failed", silent("pw-dump")),
            ("focus-retired", "unplug it", lambda: (self.put("sys/bus/usb/devices/1-1/idVendor", "18d1\n"),
                                                    self.put("sys/bus/usb/devices/1-1/idProduct", "2d01\n"))),
            ("focus-retired", "projection port", put("proc/net/tcp", f"  sl  local\n   0: {port} 01 0\n")),
            ("focus-retired", "projection port", put("proc/net/tcp6", f"  sl  local\n   0: {'0' * 32}:149D {'0' * 32}:0000 0A 0\n")),
            ("focus-retired", "projection port", put("proc/net/tcp", f"  sl  local\n   0: {port} 04 0\n")),
            ("focus-retired", "unknown layout", put("proc/net/tcp", "other\n")),
            ("video-input-retired", "still open", put("proc/net/unix", unix + "video.sock\n")),
            ("video-input-retired", "still open", put("proc/net/unix", unix + "input.sock\n")),
            ("video-input-retired", "unknown layout", put("proc/net/unix", "other\n")),
            ("audio-accounted", "contradict", lambda: self.record("wireless", sound_discarded=39)),
            ("audio-accounted", "contradict", lambda: self.record("wired", sound_decoded=0)),
            ("audio-accounted", "no receiver run", lambda: [(m.ROOT / one).unlink() for one in self.records["wireless"]]),
            ("audio-accounted", "could not write its record", lambda: (m.ROOT / self.records["wireless"][0]).unlink()),
            ("audio-accounted", "of an older run", lambda: self.record("wireless", started="c" * 16)),
            ("audio-accounted", "of an older run", lambda: self.record("wired", started="")
                or self.put(self.records["wired"][1], "")),
            ("audio-accounted", "unknown layout", lambda: self.record("wireless", input_dropped=-1)),
            ("audio-accounted", "unknown layout", lambda: self.record("wireless", version=2)),
            ("audio-accounted", "could not be read", put(self.records["wireless"][0], "")),
            ("audio-accounted", "could not be read", put(self.records["wireless"][0], f"state closed\n{PHONE}\n")),
            ("audio-accounted", "not a small file", put(self.records["wireless"][0], "x" * 5000)),
            ("audio-accounted", "could not be read", self.linked_record),
        ))

    def test_the_helper_line_is_the_one_a_switch_accepts(self):
        for target in ("managed", "standalone"):
            with self.switching():
                self.assertEqual(self.run_program("retire-helper", NONCE, target),
                                 (0, f"{NONCE} helper {m.PROOFS['helper']}\n", ""))
        self.assertEqual(" ".join(retire.CLAIMS["receiver"]), m.PROOFS["receiver"])

    def test_each_claim_fails_alone_and_recovers(self):
        for role, claim, reason, spoil in self.faults():
            with self.subTest(claim=claim, reason=reason), self.switching():
                spoil()
                for target in ("managed", "standalone"):
                    if "restarted" in reason:
                        self.answer(NM_OWNER, bus("s", ":1.5"))
                        self.answer(BLUEZ_OWNER, bus("s", ":1.6"))
                    status, out, err = self.run_program("retire-" + role, NONCE, target)
                    self.assertEqual((status, out, err.count("\n")), (1, "", 1))
                    self.assertTrue(err.startswith(f"retire-{role}: {claim}: "), err)
                    self.assertIn(reason, err)
                self.quiet()
                self.assertEqual(self.run_program("retire-" + role, NONCE, "managed")[0], 0)

    def linked_record(self):
        record = m.ROOT / self.records["wireless"][0]
        record.rename(record.with_name("elsewhere"))
        record.symlink_to("elsewhere")

    def test_the_records_are_opened_with_the_rights_of_their_user(self):
        user, rights, opened = pwd.getpwuid(os.getuid()), [0, 0, [0]], []
        real = os.open
        def watched(path, *args, **more):
            if "last-run-" in str(path):
                opened.append((*rights[:2], *rights[2]))
            return real(path, *args, **more)
        with patch.multiple(os, open=watched, geteuid=lambda: rights[0], getegid=lambda: rights[1],
                                 getgroups=lambda: rights[2], setgroups=lambda some: rights.__setitem__(2, some),
                                 seteuid=lambda one: rights.__setitem__(0, one),
                                 setegid=lambda one: rights.__setitem__(1, one)):
            retire.last_runs()
        self.assertEqual(set(opened), {(user.pw_uid, user.pw_gid)})
        self.assertEqual(rights, [0, 0, [0]])

    def receiver_proof(self):
        with self.switching():
            status, out, err = self.run_program("retire-receiver", NONCE, "standalone")
        self.assertEqual((status, out), (0, f"{NONCE} receiver {m.PROOFS['receiver']}\n"), err)
        return err

    def test_the_receiver_line_is_the_one_a_switch_accepts(self):
        for kinds in (("wireless",), ("wireless", "wired")):
            for kind in kinds:
                self.record(kind)
            for _ in range(2):  # a rerun reads the same
                self.assertEqual(self.receiver_proof(), "")
        self.record("wireless", started="")  # after a reboot
        self.assertEqual(self.receiver_proof(), "")

    def test_what_a_killed_run_lost_is_said_and_not_refused(self):
        for kind, changes, sound, drops in (
                ("wired", {"state": "open"}, "the sound of the wired receiver's last run", True),
                ("wireless", {"lost_runs": 2}, "the sound of 2 earlier wireless run(s)", True),
                ("wireless", {"sound_tail": "unknown"}, "an output that failed", False)):
            with self.subTest(changes):
                self.quiet()
                self.record(kind, **changes)
                for _ in range(2):
                    lines = self.receiver_proof().splitlines()
                    self.assertEqual(len(lines), 1 + drops, lines)
                    self.assertIn("audio-accounted: unknown: ", lines[0])
                    self.assertIn(sound, lines[0])
                status, out, _ = self.run_program("retire-receiver", "--check")
                self.assertEqual((status, out.count(": clear"), out.count("; unknown: ")), (0, 4, 1 + drops))

    def test_a_killed_run_is_not_unknown_while_something_is_open(self):
        self.record("wireless", state="open")
        self.put("proc/net/unix", "Num RefCount Protocol Flags Type St Inode Path\n"
                                  "0: 2 0 10000 5 01 7 /run/user/1000/android-auto-receiver/video.sock\n")
        status, out, _ = self.run_program("retire-receiver", "--check")
        self.assertEqual((status, out.count("socket is still open"), out.count("unknown")), (1, 2, 0))

    def test_a_kernel_without_rfcomm_has_no_bootstrap(self):
        (m.ROOT / "sys/kernel/debug/bluetooth/rfcomm").unlink()
        self.put("proc/net/protocols", "protocol  size sockets\nTCP       2432      9\n")
        with self.switching():
            self.assertEqual(self.run_program("retire-helper", NONCE, "managed")[0], 0)

    def test_no_proof_outside_a_switch(self):
        def refused(reason, *args):
            status, out, err = self.run_program("retire-helper", *args)
            self.assertEqual((status, out), (1, ""))
            self.assertIn(reason, err)
        refused("no mode switch", NONCE, "managed")
        with m.lease(True):
            refused("no mode switch", NONCE, "managed")
            self.assertIn("no mode switch", self.run_program("retire.py", NONCE, "managed", "receiver")[2])
        with self.switching():
            for args in ((), (NONCE,), ("short", "managed"), (NONCE, "sideways"), (NONCE, "managed", "more")):
                refused("wrong arguments", *args)
        refused("nobody holds", NONCE, "managed")  # `switching`, but the switch has ended
        with m.lease(False):  # what a running Android Auto program holds
            refused("nobody holds", NONCE, "managed")

    def test_check_reports_every_claim_and_is_never_a_proof(self):
        for name, args in (("retire-helper", ("--check",)), ("retire.py", ("--check", "helper"))):
            status, out, _ = self.run_program(name, *args)
            self.assertEqual((status, out), (0, "".join(f"{claim}: clear\n" for claim in retire.CLAIMS["helper"])))
        self.answer("nft", tables(retire.AP_TABLE))
        status, out, _ = self.run_program("retire-helper", "--check")
        self.assertEqual((status, out.count(": clear"), out.count(": not clear")), (1, 4, 1))

    def test_a_silent_tool_ends_in_time(self):
        (m.ROOT / "fake-bin/iw").write_text("#!/bin/sh\nexec sleep 20\n")
        with patch.object(retire, "BUDGET", 1.0), self.switching():
            status, out, err = self.run_program("retire-helper", NONCE, "managed")
        self.assertEqual((status, out), (1, ""))
        self.assertIn("failed or did not answer", err)

    def test_a_switch_with_the_real_program_stops_and_can_be_rerun(self):
        # The provisioned copy would read this host, so its source runs here against the fake machine.
        root = Path(__file__).resolve().parents[2]
        code = (f"import sys, pathlib; sys.path.insert(0, {str(root)!r}); from tools.mode import retire; "
                f"retire.ROOT = pathlib.Path({str(m.ROOT)!r}); retire.PATH = {retire.PATH!r}; "
                "sys.exit(retire.main('retire-helper', *sys.argv[1:]))")
        self.hook("helper", f"exec '{sys.executable}' -B -c \"{code}\" \"$@\"")
        back = (("managed", self.manage), ("standalone", lambda: m.switch(m.TEST, "standalone")))
        for target, switch in back:
            self.answer("nft", tables(retire.AP_TABLE))
            with self.assertRaises(subprocess.CalledProcessError):
                switch()
            self.assertEqual(m.current(), "switching\n")
            self.assertEqual(self.admit(), 2)
            self.quiet()
            switch()
            self.assertTrue(m.current().startswith(target))

    def test_provisioning_installs_both_programs(self):
        source = Path(m.__file__).with_name("retire.py").read_text()
        for owner in ("helper", "receiver"):
            (self.config / ("retire-" + owner)).unlink()
        m.provision(m.TEST)
        for owner in ("helper", "receiver"):
            installed = self.config / ("retire-" + owner)
            self.assertEqual(stat.S_IMODE(installed.stat().st_mode), 0o755)
            self.assertEqual(installed.read_text(), "#!/usr/bin/python3 -I\n" + source)

    def test_the_helper_sources_still_use_these_names(self):
        helper = Path(__file__).resolve().parents[2] / "src/helper"
        for path, wanted in (("nm/Platform.hpp", f'kApUuid = "{retire.AP_UUID}"'),
                             ("nm/Commands.cpp", f"create table inet {retire.AP_TABLE} "),
                             ("nm/Files.cpp", '"ap.credentials.new"'),
                             ("bluez_adapter/Platform.hpp", f'kAaUuid = "{retire.AA_PROFILE}"')):
            self.assertIn(wanted, (helper / path).read_text())
        record = (helper.parents[1] / "tools/RunRecord.hpp").read_text()
        for name in ("version 1", "lost_runs", "sound_tail", "last-run-", "aa-last-run-", *retire.COUNTS):
            self.assertIn(name, record)
        self.assertRegex((helper / "bluez_adapter/Hfp.cpp").read_text(),
                         re.escape('kAaUuid, "Android Auto", ' + retire.AA_CHANNEL + ","))


if __name__ == "__main__":
    unittest.main()
