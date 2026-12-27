# SPDX-License-Identifier: GPL-3.0-or-later
"""Persistent row-2 test boundary. Run with /usr/bin/python3 -I."""
from contextlib import contextmanager, ExitStack
import fcntl
import hashlib
import os
from pathlib import Path
import re
import secrets
import stat
import subprocess
import sys
import tempfile

ROOT = Path("/")
OWNER = 0
CONFIG = Path("etc/android-auto-receiver")
IMAGES = {"helper": "usr/libexec/aa-system-helper", "wireless": "usr/bin/aa-wireless-receiver",
          "wired": "usr/bin/aa-wired-receiver"}
# The package assembler pins the final installed ELF bytes. Never learn these
# from the running installation, which might already contain an old program.
PINS = {}
TEST = "--test-managed-mode"
UNITS = {
    "system/aa-system-helper": "helper",
    "user/aa-receiver": "wireless --store-dir %S/android-auto-receiver --pairing-only",
}
PROOFS = {
    "helper": "ap-inactive credentials-closed firewall-removed bootstrap-closed profile-absent",
    "receiver": "streams-closed audio-accounted focus-retired video-input-retired",
    "infotainment": "adapter-quiet agent-absent uplink-retired output-drained gpu-retired",
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def trusted(path, directory=False):
    st = path.lstat()
    kind = stat.S_ISDIR(st.st_mode) if directory else stat.S_ISREG(st.st_mode) and st.st_nlink == 1
    require(kind and st.st_uid == OWNER and not st.st_mode & 0o022, f"unsafe {path}")
    return st


def session_access(path, st, permissions):
    # Root can read through 0700 and access(2) as root proves nothing about
    # the user manager. Require access for every class and reject named ACLs
    # that could deny the session UID despite the displayed mode bits.
    require(st.st_mode & permissions == permissions and
            "system.posix_acl_access" not in os.listxattr(path, follow_symlinks=False),
            f"session manager cannot safely read {path}")


def directory(path, *, session=False):
    here = ROOT
    for part in path.relative_to(ROOT).parts:
        here /= part
        st = trusted(here, True)
        if session:
            session_access(here, st, 0o555)


def read(path, *, session=False):
    directory(path.parent, session=session)
    st = trusted(path)
    if session:
        session_access(path, st, 0o444)
    require(stat.S_IMODE(st.st_mode) == 0o644 and st.st_size <= 512, f"invalid {path}")
    return path.read_bytes().decode("ascii")


def publish(path, value, permissions=0o644):
    directory(path.parent)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        tmp = Path(stream.name)
        try:
            stream.write(value.encode("ascii"))
            stream.flush()
            os.fchmod(stream.fileno(), permissions)
            os.fsync(stream.fileno())
            os.replace(tmp, path)
            fd = os.open(path.parent, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        finally:
            tmp.unlink(missing_ok=True)


def managed(name):
    part = r"[a-zA-Z_-][a-zA-Z_0-9-]*"
    require(len(name) <= 255 and re.fullmatch(fr"{part}(\.{part})+", name), "invalid consumer name")
    return f"managed\nconsumer={name}\n"


def current():
    path = ROOT / CONFIG / "mode.conf"
    try:
        value = read(path)
    except FileNotFoundError:
        # Only an installation that has never opted in can omit the file.
        if os.path.lexists(ROOT / CONFIG / "mode.py"):
            raise ValueError("missing provisioned mode")
        return "standalone\n"
    if value in ("standalone\n", "switching\n"):
        return value
    require(value == managed(value.removeprefix("managed\nconsumer=").removesuffix("\n")), "invalid mode")
    return value


@contextmanager
def lease(exclusive):
    path = ROOT / CONFIG
    directory(path)
    fd = os.open(path, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        fcntl.flock(fd, (fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH) | fcntl.LOCK_NB)
        yield fd
    finally:
        os.close(fd)


def digest(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


@contextmanager
def checked_images():
    with ExitStack() as stack:
        images = {}
        for role, relative in IMAGES.items():
            path = ROOT / relative
            directory(path.parent)
            trusted(path)
            stream = stack.enter_context(path.open("rb"))
            require(digest(stream) == PINS.get(role), f"incompatible {role}")
            images[role] = stream.fileno()
        yield images


def overrides():
    for unit, args in UNITS.items():
        path = ROOT / "etc/systemd" / (unit + ".service.d/90-aa-mode.conf")
        yield path, ("[Service]\nExecStart=\nExecStart=/usr/bin/python3 -I "
                     f"/etc/android-auto-receiver/mode.py launch {TEST} {args}\n")


def check_override(path, expected):
    user_unit = path.is_relative_to(ROOT / "etc/systemd/user")
    require(read(path, session=user_unit) == expected, "missing persistent unit boundary")


def provision(flag):
    require(os.geteuid() == OWNER and flag == TEST, "test installation only")
    with lease(True), checked_images():
        require(current() == "standalone\n", "return to standalone before provisioning")
        config = ROOT / CONFIG
        # Android Auto's two proofs, beside this file in the package. Infotainment installs its own.
        proofs = Path(__file__).with_name("retire.py").read_text()
        # Write the boot fence first, including on a repeated provision.
        publish(config / "provisioned-boot", (ROOT / "proc/sys/kernel/random/boot_id").read_text())
        publish(config / "mode.conf", "standalone\n")
        publish(config / "mode.py", Path(__file__).read_text())
        for owner in ("helper", "receiver"):
            publish(config / ("retire-" + owner), "#!/usr/bin/python3 -I\n" + proofs, 0o755)
        for path, content in overrides():
            directory(path.parent.parent)
            path.parent.mkdir(mode=0o755, exist_ok=True)
            # Validate an existing directory before chmod, especially symlinks.
            trusted(path.parent, True)
            path.parent.chmod(0o755)
            publish(path, content)  # fchmod 0644 before rename
            check_override(path, content)


def boundary():
    directory(ROOT / CONFIG)
    installed = ROOT / CONFIG / "mode.py"
    trusted(installed)
    require(installed.read_bytes() == Path(__file__).read_bytes(), "use the provisioned launcher")
    for path, expected in overrides():
        check_override(path, expected)
    # Managers must have loaded the persistent overrides, including after a
    # downgrade. Provision once, then boot before the first transition.
    previous = read(ROOT / CONFIG / "provisioned-boot")
    require(re.fullmatch(r"[0-9a-f-]{36}\n", previous) and
            previous != (ROOT / "proc/sys/kernel/random/boot_id").read_text(), "reboot after provisioning")


def launch(flag, role, *args):
    with lease(False) as fd:
        state = current()
        os.set_inheritable(fd, True)  # old standalone executables need the lease too
        path = "/" + IMAGES[role]
        if state == "standalone\n":
            os.execv(path, [path, *args])
        require(flag == TEST and state.startswith("managed\n"), "startup fenced")
        boundary()
        with checked_images() as images:
            # Execute the checked inode even across a concurrent dpkg rename.
            os.execve(images[role], [path, TEST], os.environ)


def verify(role, image):
    role = role.removeprefix("AA-mode-v1:")
    with lease(False):
        boundary()
        require(current().startswith("managed\n"), "expected managed")
        with checked_images(), os.fdopen(int(image), "rb") as running:
            require(digest(running) == PINS[role], "wrong running image")
        print(f"{role}: managed test passed (no hardware)")


def proof(owner, nonce, target):
    path = ROOT / CONFIG / ("retire-" + owner)
    trusted(path)
    result = subprocess.run([path, nonce, target], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            timeout=30, check=True, env={"PATH": "/usr/bin:/bin"})
    require(result.stdout == f"{nonce} {owner} {PROOFS[owner]}\n".encode(), f"unproven {owner}")


def switch(flag, target, *args):
    require(os.geteuid() == OWNER and flag == TEST, "test transition only")
    if target == "managed" and len(args) == 1:
        desired = managed(args[0])
    else:
        require(target == "standalone" and not args, "invalid target")
        desired = "standalone\n"
    with lease(True):
        boundary()
        if current() == desired:
            return
        path = ROOT / CONFIG / "mode.conf"
        publish(path, "switching\n")
        # A retry (also after boot) always obtains a complete fresh set.
        nonce = secrets.token_hex(32)
        for owner in PROOFS:
            proof(owner, nonce, target)
        boundary()
        if target == "managed":
            with checked_images():
                publish(path, desired)
        else:
            publish(path, desired)


def main(command, *args):
    {"provision": provision, "launch": launch, "verify": verify, "switch": switch}[command](*args)


if __name__ == "__main__":
    try:
        main(*sys.argv[1:])
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
        sys.exit(f"AA mode refused: {error}")
