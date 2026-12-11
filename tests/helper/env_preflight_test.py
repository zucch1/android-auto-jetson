# SPDX-License-Identifier: GPL-3.0-or-later
"""Negative and positive controls for tests/helper/env_preflight.py (#242)."""
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import env_preflight as preflight  # noqa: E402

UID = 1000


def fake_lstat(tree):
    """tree maps a path to (file type bits | permission bits, owner)."""
    def lstat(path):
        mode, owner = tree[path]
        return os.stat_result((mode, 0, 0, 1, owner, owner, 0, 0, 0, 0))
    return lstat


DIR = stat.S_IFDIR
HEALTHY = {"/home": (DIR | 0o755, 0), "/home/u": (DIR | 0o750, UID),
           "/home/u/src": (DIR | 0o755, UID), "/home/u/src/build": (DIR | 0o755, UID)}


class Ancestors(unittest.TestCase):
    def problems(self, tree, build="/home/u/src/build"):
        return preflight.build_problems(build, UID, fake_lstat(tree))

    def test_private_tree_passes(self):
        self.assertEqual(self.problems(HEALTHY), [])

    def test_group_writable_user_directory_gets_chmod_advice(self):
        tree = dict(HEALTHY, **{"/home/u/src/build": (DIR | 0o775, UID)})
        [problem] = self.problems(tree)
        self.assertIn("chmod go-w /home/u/src/build", problem)

    def test_sticky_shared_tmp_is_refused_without_chmod_advice(self):
        # Identity.cpp refuses a world-writable root-owned ancestor even when sticky.
        tree = {"/tmp": (DIR | stat.S_ISVTX | 0o777, 0), "/tmp/w": (DIR | 0o755, UID),
                "/tmp/w/build": (DIR | 0o755, UID)}
        [problem] = self.problems(tree, "/tmp/w/build")
        self.assertIn("Do not chmod it", problem)
        self.assertIn("move the checkout", problem)
        self.assertNotIn("chmod go-w", problem)

    def test_no_chmod_advice_for_sticky_or_system_directories_even_as_root(self):
        tree = {"/tmp": (DIR | stat.S_ISVTX | 0o777, 0), "/tmp/w": (DIR | 0o755, 0),
                "/tmp/w/build": (DIR | 0o755, 0)}
        [problem] = preflight.build_problems("/tmp/w/build", 0, fake_lstat(tree))
        self.assertIn("Do not chmod it", problem)
        self.assertNotIn("chmod go-w", problem)

    def test_no_chmod_advice_for_a_sticky_directory_the_caller_owns(self):
        tree = dict(HEALTHY, **{"/home/u/src": (DIR | stat.S_ISVTX | 0o777, UID)})
        [problem] = self.problems(tree)
        self.assertIn("Do not chmod it", problem)
        self.assertNotIn("chmod go-w", problem)

    def test_shared_mount_owned_by_another_user_is_refused(self):
        tree = dict(HEALTHY, **{"/home/u/src": (DIR | 0o755, UID + 1)})
        [problem] = self.problems(tree)
        self.assertIn(f"owned by uid {UID + 1}", problem)
        self.assertNotIn("chmod", problem)

    def test_symlink_component_is_refused(self):
        tree = dict(HEALTHY, **{"/home/u/src": (stat.S_IFLNK | 0o777, UID)})
        [problem] = self.problems(tree)
        self.assertIn("O_NOFOLLOW", problem)

    def test_unnormalised_path_is_refused(self):
        [problem] = self.problems(HEALTHY, "/home/u/src/../src/build")
        self.assertIn("normalised", problem)


class Lengths(unittest.TestCase):
    def test_tmpdir_budget_boundary(self):
        limit = preflight.SUN_PATH_MAX - preflight.TMP_SOCKET_SUFFIX
        self.assertEqual(preflight.tmpdir_problems("/" + "t" * (limit - 1)), [])
        [problem] = preflight.tmpdir_problems("/" + "t" * limit)
        self.assertIn("TMPDIR", problem)

    def test_build_budget_boundary(self):
        limit = preflight.SUN_PATH_MAX - preflight.BUILD_SOCKET_SUFFIX
        tree = {"/" + "b" * size: (DIR | 0o755, UID) for size in (limit - 1, limit)}
        self.assertEqual(preflight.build_problems("/" + "b" * (limit - 1), UID, fake_lstat(tree)), [])
        [problem] = preflight.build_problems("/" + "b" * limit, UID, fake_lstat(tree))
        self.assertIn("build directory", problem)

    def test_tmpdir_is_measured_as_spelled_not_resolved(self):
        # The suites append to tempfile.gettempdir(), which keeps a symlink alias's spelling.
        # The base is /tmp/tmpXXXXXXXX, not HOME or TMPDIR, so every length below is known.
        if not os.path.isdir("/tmp"):
            self.skipTest("needs /tmp for a short, fixed-length base")
        script = Path(__file__).resolve().parent / "env_preflight.py"
        budget = preflight.SUN_PATH_MAX - preflight.TMP_SOCKET_SUFFIX
        with tempfile.TemporaryDirectory(dir="/tmp") as root:
            base = len(os.fsencode(root)) + 1  # root plus the separator
            short, long_target = Path(root) / "s", Path(root) / ("x" * (budget + 10 - base))
            long_alias, short_alias = Path(root) / ("a" * (budget + 10 - base)), Path(root) / "l"
            short.mkdir(mode=0o700); long_target.mkdir(mode=0o700)
            long_alias.symlink_to(short); short_alias.symlink_to(long_target)
            self.assertLessEqual(len(os.fsencode(short_alias)), budget)
            self.assertGreater(len(os.fsencode(long_alias)), budget)
            self.assertGreater(len(os.fsencode(long_target)), budget)

            def tmpdir_flagged(tmpdir):
                env = dict(os.environ, TMPDIR=str(tmpdir))
                result = subprocess.run([sys.executable, "-B", str(script), "tmpdir"], env=env,
                                        capture_output=True, text=True, check=False)
                return "TMPDIR" in result.stderr
            self.assertTrue(tmpdir_flagged(long_alias))
            self.assertFalse(tmpdir_flagged(short_alias))


class Runtime(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.TemporaryDirectory()
        self.addCleanup(self.root.cleanup)

    def problems(self, path):
        return preflight.runtime_problems({"XDG_RUNTIME_DIR": str(path)}, os.getuid())

    def test_unset_is_fine(self):
        self.assertEqual(preflight.runtime_problems({}, os.getuid()), [])

    def test_private_directory_passes(self):
        path = Path(self.root.name) / "run"
        path.mkdir(mode=0o700)
        os.chmod(path, 0o700)
        self.assertEqual(self.problems(path), [])

    def test_regular_file_is_refused(self):
        path = Path(self.root.name) / "file"
        path.touch()
        os.chmod(path, 0o700)
        [problem] = self.problems(path)
        self.assertIn("not a directory", problem)

    def test_modes_other_than_0700_are_refused(self):
        path = Path(self.root.name) / "run"
        path.mkdir()
        for mode in (0o600, 0o000, 0o750, 0o1700):
            os.chmod(path, mode)
            [problem] = self.problems(path)
            self.assertIn("mode 0700", problem, oct(mode))
        os.chmod(path, 0o700)

    def test_missing_is_refused(self):
        [problem] = self.problems(Path(self.root.name) / "absent")
        self.assertIn("does not exist", problem)


if __name__ == "__main__":
    unittest.main()
