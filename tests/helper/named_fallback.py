# SPDX-License-Identifier: GPL-3.0-or-later
"""BusClient::reconnect against a fake helper on a private bus (#244): only the exact reply a 1.5
helper gives to the unknown PollNamedPeerV1 falls back to PollPeerV1; every other failure is final.
Also: the named phone goes out in the one spelling BlueZ and the helper use.
And BusClient::prepare (RequestAddPhone): an admission query that fails never counts as 'not admitted'."""
import contextlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from gi.repository import Gio, GLib
from bluez_mock import connect
from bluez_runtime import command
from private_bus import line, process

HELPER = "org.custom.AndroidAutoSystemHelper"
PHONE, ADAPTER = "02:00:00:00:0B:0C", "02:00:00:00:00:AA"
Reply = GLib.Variant | str | None


class FakeHelper:
    """Answers every call with a scripted body, a D-Bus error when the script
    is a string, or not at all when it is None."""

    def __init__(self, address: str) -> None:
        self.calls: list[tuple[str, tuple[object, ...]]] = []
        self.named: Reply = ""
        self.unadmitted = 1  # another approval; reconnect does not look at it
        self.polled: Reply = GLib.Variant("(utss)", (0, 7, PHONE, ADAPTER))
        self.bus = connect(address)
        self.bus.add_filter(self.answer)
        self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                           GLib.Variant("(su)", (HELPER, 0)), None, Gio.DBusCallFlags.NONE, 1000, None)

    def answer(self, bus: Gio.DBusConnection, message: Gio.DBusMessage, incoming: bool) -> Gio.DBusMessage | None:
        if not incoming or message.get_interface() != HELPER + "1":
            return message
        member, body = message.get_member(), message.get_body()
        self.calls.append((member, body.unpack() if body is not None else ()))
        reply: Reply = GLib.Variant("(ut)", (0, 0))
        if member == "PollNamedPeerV1": reply = self.named
        elif member == "PollPeerV1": reply = self.polled
        elif member == "ReconnectPeerV1": reply = GLib.Variant("(ut)", (0, 1))
        elif member == "ReconcileBondsV1": reply = GLib.Variant("(ut)", (0, self.unadmitted))
        if reply is None:
            return None
        if isinstance(reply, str):
            answer = message.new_method_error_literal(reply, "fixture")
        else:
            answer = message.new_method_reply()
            answer.set_body(reply)
        bus.send_message(answer, Gio.DBusSendMessageFlags.NONE)
        return None


def ut(error: int, value: int) -> GLib.Variant:
    return GLib.Variant("(ut)", (error, value))


def utss(error: int, value: int, address: str = "", adapter: str = "") -> GLib.Variant:
    return GLib.Variant("(utss)", (error, value, address, adapter))


# Name, PollNamedPeerV1's reply, reconnect's error code (0: success through the fallback).
CASES: list[tuple[str, Reply, int, bool]] = [
    ("a 1.5 helper's unknown member", ut(1002, 0), 0, True),
    ("a normal 1.6 answer", utss(0, 7, PHONE, ADAPTER), 0, False),
    ("a 1.6 refusal", utss(1001, 0), 1001, False),
    ("a phone the helper does not admit", utss(0, 0), 1001, False),
    ("an unavailable 1.6 helper", utss(1000, 0), 1000, False),
    ("a 1.6 protocol mismatch", utss(1002, 0), 1002, False),
    ("an unknown error code", utss(9999, 0), 1002, False),
    ("an oversized address", utss(0, 1, "A" * 65, ADAPTER), 1002, False),
    ("an oversized adapter", utss(0, 1, PHONE, "A" * 65), 1002, False),
    ("a zero handle", utss(0, 0, PHONE, ADAPTER), 1001, False),
    ("a refusal with the wrong signature", ut(1001, 0), 1002, False),
    ("a success with the wrong signature", ut(0, 7), 1002, False),
    ("a mismatch with a value", ut(1002, 1), 1002, False),
    ("a truncated reply", GLib.Variant("(u)", (1002,)), 1002, False),
    ("a truncated 1.6 reply", GLib.Variant("(uts)", (1002, 0, "")), 1002, False),
    ("a longer reply", GLib.Variant("(utu)", (1002, 0, 0)), 1002, False),
    ("a D-Bus failure", "org.freedesktop.DBus.Error.Failed", 1002, False),
    ("a D-Bus unknown method", "org.freedesktop.DBus.Error.UnknownMethod", 1002, False),
]


def run(helper: FakeHelper, receiver: subprocess.Popen[bytes]) -> None:
    for name, reply, expected, fallback in CASES:
        helper.named = reply
        helper.calls.clear()
        # Lower case on purpose: the store matches it, the helper only knows the upper-case spelling.
        result = int(command(receiver, f"reconnect-as {PHONE.lower()} {ADAPTER.lower()}"))
        members = [member for member, _ in helper.calls]
        assert result == expected, f"{name}: {result}, expected {expected}"
        assert ("PollPeerV1" in members) == fallback, f"{name}: {members}"
        assert ("ReconnectPeerV1" in members) == (expected == 0), f"{name}: {members}"
        assert dict(helper.calls)["PollNamedPeerV1"] == (PHONE, ADAPTER), "the named phone was not canonical"
    # After the fallback the answer is still compared with the named phone.
    helper.named, helper.polled = ut(1002, 0), utss(0, 7, "02:00:00:00:00:05", ADAPTER)
    helper.calls.clear()
    assert int(command(receiver, f"reconnect-as {PHONE} {ADAPTER}")) != 0
    assert "ReconnectPeerV1" not in [member for member, _ in helper.calls]


# The same phone is approved and another approval is not admitted: PollNamedPeerV1's reply decides
# whether RequestAddPhone may enrol the phone (0), refuses it, or fails with the query's own error.
PREPARE: list[tuple[str, Reply, int]] = [
    ("an admitted phone", utss(0, 7, PHONE, ADAPTER), 1001),
    ("a phone that is not admitted", utss(0, 0), 0),
    ("a refusal", utss(1001, 0), 1001),
    ("a 1.5 helper's unknown member", ut(1002, 0), 0),
    ("an unavailable helper", utss(1000, 0), 1000),
    ("a 1.6 protocol mismatch", utss(1002, 0), 1002),
    ("a refusal with the wrong signature", ut(1001, 0), 1002),
    ("a handle without a phone", utss(0, 7), 1002),
    ("another phone", utss(0, 7, "02:00:00:00:00:05", ADAPTER), 1002),
    ("a zero handle", utss(0, 0, PHONE, ADAPTER), 1002),
    ("an oversized address", utss(0, 7, "A" * 65, ADAPTER), 1002),
    ("a truncated reply", GLib.Variant("(u)", (1001,)), 1002),
    ("a D-Bus failure", "org.freedesktop.DBus.Error.Failed", 1002),
]


def prepare(helper: FakeHelper, receiver: subprocess.Popen[bytes]) -> None:
    helper.polled = utss(0, 7, PHONE, ADAPTER)
    for name, reply, expected in PREPARE:
        helper.named = reply
        result = int(command(receiver, "prepare"))
        assert result == expected, f"prepare, {name}: {result}, expected {expected}"
    helper.named = None
    result = int(command(receiver, "prepare"))
    assert result not in (0, 1001), f"prepare, no answer: {result}"


build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="named-fallback-", dir=build) as directory, contextlib.ExitStack() as stack:
    env = dict(os.environ)
    buses = [stack.enter_context(process(["dbus-daemon", "--session", "--nofork", "--print-address=1"], env))
             for _ in range(2)]
    address, env["DBUS_SESSION_BUS_ADDRESS"] = [line(bus) for bus in buses]
    loop = GLib.MainLoop()
    threading.Thread(target=loop.run, daemon=True).start()
    stack.callback(loop.quit)
    fake = FakeHelper(address)
    child = stack.enter_context(process([str(build / "aa_system_helper_fixture"), "receiver", address,
                                         str(Path(directory) / "store"), "bluez"], env))
    assert line(child) == "ready"
    assert command(child, f"seed-wireless {PHONE} {ADAPTER}") == "0"
    run(fake, child)
    prepare(fake, child)
print("PASS named fallback: only a 1.5 helper's exact unknown-member reply falls back to PollPeerV1; "
      "an admission query that fails never allows an enrolment")
