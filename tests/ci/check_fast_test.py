# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the fast checks and opt-in pre-push hook."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

CI = Path(__file__).resolve().parents[2] / "tools/ci"


class FastChecksTest(unittest.TestCase):
    def test_from_subdirectory(self):
        subprocess.run([CI / "check-fast.sh"], cwd=CI, check=True)

    def test_hook_lifecycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ci = root / "tools/ci"
            shutil.copytree(CI / "hooks", ci / "hooks")
            installer = shutil.copy2(CI / "install-hooks.sh", ci)
            checker = ci / "check-fast.sh"
            checker.write_text("#!/bin/sh\necho called > marker\nexit 1\n")
            checker.chmod(0o755)

            # Discard inherited Git variables so config writes stay in the fixture.
            env = {"PATH": os.environ["PATH"], "HOME": tmp, "GIT_CONFIG_NOSYSTEM": "1"}

            def run(*args, check=True):
                return subprocess.run(
                    args, cwd=root, check=check, text=True, capture_output=True, env=env
                )

            run("git", "init")
            get_path = ("git", "config", "--local", "--get", "core.hooksPath")
            run(installer)
            self.assertEqual(run(*get_path).stdout.strip(), "tools/ci/hooks")
            self.assertNotEqual(run("git", "hook", "run", "pre-push", check=False).returncode, 0)
            self.assertTrue((root / "marker").is_file())
            run(installer, "--uninstall")
            self.assertEqual(run(*get_path, check=False).returncode, 1)

            run("git", "config", "--local", "core.hooksPath", "custom")
            for args in [(), ("--uninstall",)]:
                self.assertNotEqual(run(installer, *args, check=False).returncode, 0)
                self.assertEqual(run(*get_path).stdout.strip(), "custom")


if __name__ == "__main__":
    unittest.main()
