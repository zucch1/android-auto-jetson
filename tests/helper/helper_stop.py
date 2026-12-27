# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/helper/helper_stop.py build/host-dev standalone|managed
"""Stopping the helper never closes the AA listener under a phone that is connecting (#544).

BlueZ is faked. "phone-connecting" puts a phone's connection on the listening socket, where closing
the listener deadlocks kernel 6.8; the mock counts every close at such a moment.
"""
from __future__ import annotations

import contextlib
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import time

from gi.repository import Gio, GLib

from bluez_mock import connect
from bluez_runtime import command, wait
from composition_runtime import ComposedSurface
from private_bus import line, process

STOP_LIMIT = 6  # Platform.hpp kStopLimit
UNIT_TIMEOUT = 10  # TimeoutStopSec


class Stop:
    """A helper with its profile registered, and the fake BlueZ it talks to."""

    def __init__(self, stack: contextlib.ExitStack, build: Path, directory: Path, managed: bool) -> None:
        env = dict(os.environ, AA_HELPER_REFUSE_HOLD_MS="300")
        address = line(stack.enter_context(process(
            ["dbus-daemon", "--session", "--nofork", "--print-address=1"], env, report_stderr="bus")))
        self.managed = managed
        self.mock = stack.enter_context(process(
            [sys.executable, "-B", str(Path(__file__).with_name("bluez_mock.py")), address], env, report_stderr="BlueZ mock"))
        assert line(self.mock) == "ready"
        binary = build / "aa_bluez_peer_probe"
        for name, text in (("session.uid", str(os.getuid())),
                           ("receiver.sha256", hashlib.sha256(binary.read_bytes()).hexdigest())):
            (directory / name).write_text(text + "\n")
            (directory / name).chmod(0o600)
        self.log = directory / "helper.stderr"
        stderr = stack.enter_context(self.log.open("wb"))
        self.helper = stack.enter_context(process(
            [str(build / "aa-system-helper"), "--private-bus", address, str(directory), *(["--managed"] if managed else [])],
            env, stderr=stderr.fileno()))
        bus = connect(address)
        wait(lambda: bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                                   GLib.Variant("(s)", ("org.custom.AndroidAutoSystemHelper",)), None,
                                   Gio.DBusCallFlags.NONE, 1000, None).unpack()[0])
        if managed:
            self.receiver = stack.enter_context(process([str(binary), address], env, report_stderr="receiver"))
            assert line(self.receiver) == "ready"
            assert command(self.receiver, "execute 7") == "0 1"
        wait(lambda: len(self.state()["profile"]) == 1)
        self.tell("paired")

    def state(self) -> dict:
        return json.loads(command(self.mock, "state"))

    def tell(self, text: str) -> None:
        assert command(self.mock, text) == "ok", text

    def accepted(self) -> None:
        """bluetoothd took the connection off the listener and brings it to the helper."""
        self.tell("phone-accepted")
        if not self.managed:  # in managed mode infotainment's agent answers this
            assert command(self.mock, "AuthorizeService") == "allowed"
        assert command(self.mock, "NewConnection") == "allowed"

    def stop(self) -> float:
        self.helper.terminate()
        return time.monotonic()

    def waiting(self, seconds: float) -> None:
        """The helper keeps the profile, and stays, for this long."""
        time.sleep(seconds)
        assert self.helper.poll() is None, "the helper left while a phone could be connecting"
        assert self.state()["unregister_attempts"] == 0

    def ended(self, within: float) -> None:
        assert self.helper.wait(timeout=within) == 0
        wait(lambda: self.state()["profile"] == [])
        state = self.state()
        assert state["closed_while_connecting"] == 0, "the listener closed under a connecting phone"
        assert state["unregister_attempts"] == 1
        assert command(self.mock, "ingress") == "", "the helper touched a device or the adapter"


def no_phone(stop: Stop) -> None:
    stop.stop()
    stop.ended(1)


def phone_reconnecting(stop: Stop) -> None:
    """The failure in #544: the stop comes while the phone's connection is being set up."""
    stop.tell("link-up")
    stop.tell("phone-connecting")
    stop.stop()
    stop.waiting(1)
    # No session, pairing or hands-free authorization starts meanwhile.
    if not stop.managed:
        assert command(stop.mock, "AuthorizeService hfp") == "rejected"
        assert command(stop.mock, "RequestConfirmation") == "rejected"
    stop.accepted()
    stop.ended(1)
    # Held silently: the phone got no byte before the close.
    assert command(stop.mock, "wire-read") == "closed"
    assert "wireless_refused count=1" in stop.log.read_text()


def held_connection(stop: Stop) -> None:
    """A held connection makes its own phone safe, for as long as it is open, and no other phone."""
    stop.tell("extra-bonds 1")
    stop.tell("extra-link 0")
    stop.tell("link-up")
    stop.stop()
    stop.waiting(0.3)
    stop.accepted()
    stop.waiting(0.6)  # past the 300 ms after which a running helper closes a refused connection
    assert command(stop.mock, "wire-read") == "open"
    # The phone hangs up and connects again: its earlier connection no longer counts.
    stop.tell("wire-eof")
    stop.tell("phone-connecting")
    stop.tell("extra-unlink 0")
    stop.waiting(0.5)
    stop.accepted()
    stop.ended(1)


def held_before_stop(stop: Stop) -> None:
    stop.tell("link-up")
    stop.accepted()
    stop.stop()
    stop.ended(1)


def link_lost(stop: Stop) -> None:
    stop.tell("link-up")
    stop.stop()
    stop.waiting(0.5)
    stop.tell("connected-false")
    stop.ended(1)


def bluez_lost(stop: Stop) -> None:
    stop.tell("link-up")
    stop.stop()
    stop.waiting(0.5)
    stop.tell("release-name")
    assert stop.helper.wait(timeout=1) == 0


def limit(stop: Stop) -> None:
    """A linked phone that never connects cannot hold the helper past its limit."""
    stop.tell("link-up")
    started = stop.stop()
    stop.waiting(STOP_LIMIT - 1)
    stop.ended(UNIT_TIMEOUT - STOP_LIMIT)
    elapsed = time.monotonic() - started
    assert STOP_LIMIT - 0.1 <= elapsed < STOP_LIMIT + 1.5, elapsed
    assert "stop limit reached" in stop.log.read_text()


def hotspot(build: Path, directory: Path) -> None:
    """The hotspot, its credentials and its firewall do not wait for the phone."""
    with contextlib.ExitStack() as stack:
        surface = ComposedSurface(stack, build, directory)
        surface.approve_and_acquire()
        command(surface.mock, "link-up")
        surface.daemon.terminate()
        wait(lambda: not surface.nm_state()["active"] and not surface.nm_state()["table"], 2)
        assert surface.daemon.poll() is None and surface.state()["profile"], "the helper did not wait for the phone"
        assert command(surface.receiver, "reconnect") != "0", "a session could start during the stop"
        command(surface.mock, "link-down")
        assert surface.daemon.wait(timeout=2) == 0


def main() -> None:
    build = Path(sys.argv[1]).resolve()
    managed = {"standalone": False, "managed": True}[sys.argv[2]]
    cases = [no_phone, phone_reconnecting, held_connection, link_lost, bluez_lost, limit]
    if managed:
        cases.append(held_before_stop)
    with tempfile.TemporaryDirectory(prefix="stop-", dir=build) as root:
        for case in cases:
            directory = Path(root) / case.__name__
            directory.mkdir(mode=0o700)
            with contextlib.ExitStack() as stack:
                try:
                    case(Stop(stack, build, directory, managed))
                except BaseException:
                    print((directory / "helper.stderr").read_text(), file=sys.stderr)
                    raise
            print(f"PASS {sys.argv[2]} {case.__name__}", flush=True)
        if not managed:
            directory = Path(root) / "hotspot"
            directory.mkdir(mode=0o700)
            hotspot(build, directory)
            print("PASS standalone hotspot", flush=True)


if __name__ == "__main__":
    main()
