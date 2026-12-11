# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail fast when the host cannot run the helper and wireless suites (#242).

Every helper/wireless suite requires this check as a CTest fixture. Without it,
a bad setup shows up as dozens of unrelated-looking failures: the helper exits
with "invalid provisioned identity policy" or "state directory is missing, not
private", a fixture daemon dies before its first poll, or bind() fails on an
over-long Unix socket path. This script names the setup problem instead.

It reads only paths, modes and owners. It never reads any file's contents.
"""
import os
import stat
import sys
import tempfile
from pathlib import Path

# sun_path holds 107 bytes plus the terminating NUL.
SUN_PATH_MAX = 107
# Longest socket path suffix the suites bind, measured with strace over every
# helper/wireless suite on 2026-12-11, plus a small margin:
#   <build>/nm-startup-XXXXXX/bus                                 21 bytes
#   <TMPDIR>/aa-exec-decode-fault-XXXXXXXX/android-auto-receiver/video.sock  62 bytes
MARGIN = 4
BUILD_SOCKET_SUFFIX = 21 + MARGIN
TMP_SOCKET_SUFFIX = 62 + MARGIN


def writable_ancestors(path: Path) -> list[tuple[Path, int]]:
    """Directories from path up to / that are group- or world-writable.

    The helper and ManagedPeers refuse a policy or state file whose ancestors
    others can write (src/helper/Identity.cpp, ManagedPeers).
    """
    found = []
    for directory in [path, *path.parents]:
        mode = directory.stat().st_mode
        if mode & (stat.S_IWGRP | stat.S_IWOTH):
            found.append((directory, stat.S_IMODE(mode)))
    return found


def check(build: Path) -> list[str]:
    problems = []
    build = build.resolve()
    for directory, mode in writable_ancestors(build):
        problems.append(
            f"{directory} is mode {mode:o}: group- or world-writable. The helper refuses fixture "
            f"files under it ('invalid provisioned identity policy' / 'state directory is missing, "
            f"not private'). This is usually a umask 002 checkout. Fix: chmod go-w {directory}")
    budget = SUN_PATH_MAX - BUILD_SOCKET_SUFFIX
    if len(os.fsencode(build)) > budget:
        problems.append(
            f"build directory path is {len(os.fsencode(build))} bytes; the suites bind Unix sockets "
            f"under it and need it at most {budget} bytes. Build from a shorter checkout path "
            f"(for example git worktree add /home/<user>/<short> ...)")
    temporary = Path(tempfile.gettempdir()).resolve()
    budget = SUN_PATH_MAX - TMP_SOCKET_SUFFIX
    if len(os.fsencode(temporary)) > budget:
        problems.append(
            f"TMPDIR resolves to a {len(os.fsencode(temporary))}-byte path; the suites bind Unix "
            f"sockets under it and need it at most {budget} bytes. Fix: export TMPDIR to a short "
            f"private directory (mkdir -m 700 /tmp/<x>)")
    mode = temporary.stat().st_mode
    if mode & stat.S_IWOTH and not mode & stat.S_ISVTX:
        problems.append(f"TMPDIR {temporary} is world-writable without the sticky bit. Fix: chmod 700 {temporary}")
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    if runtime:
        try:
            info = Path(runtime).stat()
        except OSError:
            problems.append(f"XDG_RUNTIME_DIR {runtime} does not exist. Fix: unset it or point it at /run/user/{os.getuid()}")
        else:
            if info.st_uid != os.getuid() or stat.S_IMODE(info.st_mode) & 0o077:
                problems.append(
                    f"XDG_RUNTIME_DIR {runtime} is not a private directory of this user (owner {info.st_uid}, "
                    f"mode {stat.S_IMODE(info.st_mode):o}). Fix: unset it or point it at /run/user/{os.getuid()}")
    return problems


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: env_preflight.py <build-dir>", file=sys.stderr)
        return 2
    problems = check(Path(sys.argv[1]))
    if not problems:
        print("helper suite environment: ok")
        return 0
    print("helper suite environment is not usable; the helper and wireless suites will not run:", file=sys.stderr)
    for problem in problems:
        print(f"  - {problem}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
