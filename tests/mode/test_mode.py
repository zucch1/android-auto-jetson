# SPDX-License-Identifier: GPL-3.0-or-later
"""A disposable installation, with no access to a service manager or phone."""
import ctypes
import hashlib
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.mode import mode as m

PROBE = sys.argv.pop(1)
NAME = "org.example.Infotainment"


class Mode(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
