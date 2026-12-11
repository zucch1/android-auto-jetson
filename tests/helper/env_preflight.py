# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail fast when the host cannot run the helper-environment suites (#242).

Each check runs as its own CTest fixture (helper_env_preflight_<check>), which
only the suites measured to need it require (cmake/HostTestScheduling.cmake). Without it, an unusable setup shows up as dozens of
unrelated-looking failures: the helper exits with "invalid provisioned identity
policy", a fixture daemon dies before its first poll, or bind() fails on an
over-long Unix socket path. Each check below mirrors one rule the code under
test enforces, and names it. The script reads only paths, modes and owners;
it never reads file contents.
"""
import os
import stat
import sys
import tempfile
from typing import Callable, Mapping

# The socket code copies a path with its NUL into sockaddr_un::sun_path (108
# bytes on Linux) and refuses longer ones (src/ipc/video/VideoChannel.cpp kPathMax,
# src/ipc/dbus_adapter/BusConnection.cpp), so a path may use at most 107 bytes.
SUN_PATH_MAX = 107
# Longest suffix the suites append to each base before bind(), measured with
# strace over the helper, wireless and dummy_display_exec suites on 2026-12-11:
#   <build>/nm-startup-XXXXXX/bus                                            21 bytes
#   <TMPDIR>/aa-exec-decode-fault-XXXXXXXX/android-auto-receiver/video.sock  62 bytes
BUILD_SOCKET_SUFFIX = 21
TMP_SOCKET_SUFFIX = 62


def ancestor_problems(build: str, uid: int, lstat: Callable[[str], os.stat_result] = os.lstat) -> list[str]:
    """Every directory from / down to the build dir, as the helper walks it.

    The fixtures keep the helper's policy and state files in mkdtemp
    directories under the build dir, so each component of the build path is
    an ancestor the helper opens with O_NOFOLLOW and checks:
      - Identity.cpp protected_file and nm/Files.cpp directory(): owner must be
        root or the fixture user; root-owned ancestors must not be group- or
        world-writable, sticky or not.
      - bluez_adapter/ManagedPeers.cpp directory(): owner must be root or the
        fixture user; ancestors must not be group- or world-writable unless
        root-owned and sticky.
    Together: no symlink, owner root or you, and no group or world write bit.
    """
    if not build.startswith("/") or any(part in ("", ".", "..") for part in build[1:].split("/")):
        return [f"build directory {build!r} is not a normalised absolute path; the helper refuses "
                f"empty, '.' and '..' components (Identity.cpp protected_file). Fix: configure with a "
                f"plain absolute build path"]
    problems = []
    prefix = ""
    for part in build[1:].split("/"):
        prefix += "/" + part
        info = lstat(prefix)
        if stat.S_ISLNK(info.st_mode):
            problems.append(
                f"{prefix} is a symlink; the helper opens every ancestor with O_NOFOLLOW and refuses it "
                f"('invalid provisioned identity policy'). Fix: configure the build from its real path, "
                f"{os.path.realpath(prefix)}")
            return problems  # Components below a symlink are not what the helper would walk.
        if info.st_uid not in (0, uid):
            problems.append(
                f"{prefix} is owned by uid {info.st_uid}; the helper accepts only root or uid {uid} as the "
                f"owner of an ancestor. Fix: move the checkout or build directory under a directory you own")
            continue
        if info.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
            mode = f"{stat.S_IMODE(info.st_mode):o}"
            # chmod advice only for a personal directory: owned by a non-root caller and not
            # sticky. A sticky, root-owned or system directory is shared by design.
            personal = info.st_uid == uid and uid != 0 and not info.st_mode & stat.S_ISVTX
            if personal:
                problems.append(
                    f"{prefix} is mode {mode}: group- or world-writable. The helper refuses state under it "
                    f"('state directory is missing, not private'). This is usually a umask 002 checkout. "
                    f"Fix: chmod go-w {prefix}")
            else:
                problems.append(
                    f"{prefix} is a shared or system directory (owner {info.st_uid}, mode {mode}); the helper "
                    f"refuses policy and state files under a group- or world-writable ancestor, even a sticky "
                    f"one like /tmp "
                    f"('invalid provisioned identity policy'). Do not chmod it. Fix: move the checkout or "
                    f"build directory under a private directory you own")
    return problems


def length_problems(name: str, base: str, suffix: int, fix: str) -> list[str]:
    """A socket path budget, measured on the spelling the suites pass to bind().

    Fixtures append to CMAKE_BINARY_DIR and to tempfile.gettempdir() as spelled,
    without resolving symlinks, so the lexical path is what counts.
    """
    size = len(os.fsencode(base))
    if size + suffix <= SUN_PATH_MAX:
        return []
    return [f"{name} {base} is {size} bytes; the suites bind Unix sockets up to {suffix} bytes below it and a "
            f"socket path may use at most {SUN_PATH_MAX} bytes, so it must be at most {SUN_PATH_MAX - suffix} "
            f"bytes. Fix: {fix}"]


def build_problems(build: str, uid: int, lstat: Callable[[str], os.stat_result] = os.lstat) -> list[str]:
    return ancestor_problems(build, uid, lstat) + length_problems(
        "build directory", build, BUILD_SOCKET_SUFFIX,
        "build from a shorter checkout path (for example git worktree add /home/<user>/<short> ...)")


def tmpdir_problems(temporary: str) -> list[str]:
    return length_problems(
        "TMPDIR", temporary, TMP_SOCKET_SUFFIX,
        "export TMPDIR as a short private directory (mkdir -m 700 /tmp/<x>), spelled without a long symlink alias")


def runtime_problems(environ: Mapping[str, str], uid: int, stat_fn: Callable[[str], os.stat_result] = os.stat) -> list[str]:
    """XDG_RUNTIME_DIR, which dbus-run-session and the PipeWire/Pulse clients in
    these suites create sockets in. The XDG Base Directory spec requires it to
    be a directory owned by the user with mode exactly 0700."""
    runtime = environ.get("XDG_RUNTIME_DIR")
    if not runtime:
        return []
    fix = f"Fix: unset it or point it at /run/user/{uid}"
    try:
        info = stat_fn(runtime)
    except OSError:
        return [f"XDG_RUNTIME_DIR {runtime} does not exist. {fix}"]
    if not stat.S_ISDIR(info.st_mode):
        return [f"XDG_RUNTIME_DIR {runtime} is not a directory. {fix}"]
    if info.st_uid != uid or stat.S_IMODE(info.st_mode) != 0o700:
        return [f"XDG_RUNTIME_DIR {runtime} must be owned by uid {uid} with mode 0700 (it is owner "
                f"{info.st_uid}, mode {stat.S_IMODE(info.st_mode):o}). {fix}"]
    return []


CHECKS = {
    # Suites whose helper or fixtures keep policy/state files under the build dir.
    "build": lambda argv: build_problems(argv[0], os.getuid()) if len(argv) == 1 else None,
    # Suites that bind sockets under TMPDIR.
    "tmpdir": lambda argv: tmpdir_problems(tempfile.gettempdir()) if not argv else None,
    # Suites whose session services use XDG_RUNTIME_DIR.
    "xdg-runtime": lambda argv: runtime_problems(os.environ, os.getuid()) if not argv else None,
}


def main() -> int:
    check = CHECKS.get(sys.argv[1]) if len(sys.argv) > 1 else None
    problems = check(sys.argv[2:]) if check else None
    if problems is None:
        print("usage: env_preflight.py build <build-dir> | tmpdir | xdg-runtime", file=sys.stderr)
        return 2
    if not problems:
        print(f"helper suite environment ({sys.argv[1]}): ok")
        return 0
    print(f"helper suite environment ({sys.argv[1]}) is not usable; the suites that need it will not run:",
          file=sys.stderr)
    for problem in problems:
        print(f"  - {problem}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
