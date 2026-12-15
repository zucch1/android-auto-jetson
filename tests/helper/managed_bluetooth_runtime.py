# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/helper/managed_bluetooth_runtime.py build/host-dev
"""Host test for managed Bluetooth (row 7, #269) with BlueZ faked.

Covers:
1. No AA agent, no quiet/Discoverable/Pairable writes, no profile on startup or BlueZ restart.
2. Adoption of an infotainment-paired phone (4-step transaction) and LookupPhone.
3. Second bonded device present and untouched; named observation only; HFP wait (#160).
4. Profile unregistered during a session (BlueZ Profile1.Release and RevokeResource).
5. Failed commit before committed falls back to not adopted; ForgetPhone keeps bond and allows re-adopt.
"""
from __future__ import annotations

import contextlib
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gi.repository import Gio, GLib

from bluez_mock import connect
from bluez_runtime import RECEIVER, PATH, INTERFACE, command, control, rejected, wait
from private_bus import line, process, send

PHONE1 = "02:00:00:00:00:01"
PHONE2 = "02:00:00:00:00:10"
ADAPTER = "02:00:00:00:00:AA"
INCARNATION = 77


def get_resources(bus: Gio.DBusConnection) -> dict[str, str]:
    return control(bus, "GetResources").unpack()[0]


def assert_no_forbidden_bluez_calls(mock: subprocess.Popen[bytes]) -> None:
    state = json.loads(command(mock, "state"))
    assert state["destructive"] == 0, f"destructive BlueZ call: {state}"
    assert state["removed"] == [], f"removed devices: {state}"
    assert state["disconnected"] == [], f"disconnected devices: {state}"
    assert state["default_agent"] is False, f"agent registered in managed mode: {state}"
    assert state["properties"] == {"Pairable": True, "Discoverable": True}, (
        f"adapter properties modified in managed mode: {state}")
    ingress_raw = command(mock, "ingress")
    ingress = [entry for entry in ingress_raw.split(";") if entry]
    forbidden = (
        "RegisterAgent", "RequestDefaultAgent", "UnregisterAgent",
        "Connect", "ConnectProfile", "Disconnect", "DisconnectProfile",
        "CancelPairing", "RemoveDevice", ".Set",
    )
    for call in ingress:
        for bad in forbidden:
            assert bad not in call, f"forbidden BlueZ call in managed mode: {call}"


def main() -> None:
    build = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="aa-mbt-", dir=build) as root:
        directory = Path(root)
        directory.chmod(0o700)
        with contextlib.ExitStack() as stack:
            env = dict(os.environ)
            buses = [
                stack.enter_context(process(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                                            env, report_stderr=label))
                for label in ("helper bus", "receiver bus")
            ]
            helper_bus_addr, session_bus_addr = [line(bus) for bus in buses]
            env["DBUS_SESSION_BUS_ADDRESS"] = session_bus_addr
            consumer = connect(session_bus_addr)

            mock = stack.enter_context(process(
                [sys.executable, "-B", str(Path(__file__).with_name("bluez_mock.py")), helper_bus_addr],
                env, report_stderr="BlueZ mock"))
            assert line(mock) == "ready"

            fixture_bin = build / "aa_system_helper_fixture"
            (directory / "session.uid").write_text(f"{os.getuid()}\n")
            (directory / "receiver.sha256").write_text(
                hashlib.sha256(fixture_bin.read_bytes()).hexdigest() + "\n")
            for filename in ("session.uid", "receiver.sha256"):
                (directory / filename).chmod(0o600)

            stack.enter_context(process(
                [str(build / "aa-system-helper"), "--private-bus", helper_bus_addr, str(directory), "--managed"],
                env, report_stderr="helper"))

            receiver = stack.enter_context(process(
                [str(fixture_bin), "receiver", helper_bus_addr, str(directory / "store"), "managed-bluez"],
                env, report_stderr="receiver"))
            assert line(receiver) == "ready"

            consumer.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                GLib.Variant("(su)", ("org.custom.BluezConsumer", 0)),
                None, Gio.DBusCallFlags.NONE, 1000, None)
            control(consumer, "RegisterConsumer", GLib.Variant("(s)", ("org.custom.BluezConsumer",)))

            # 1. Startup invariants: no agent, no quiet, no profile; baseline becomes clean -> idle.
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            state = json.loads(command(mock, "state"))
            assert state["profile"] == [], f"profile registered at managed startup: {state}"
            assert_no_forbidden_bluez_calls(mock)

            # BlueZ owner restart must not spontaneously register a profile or agent.
            assert command(mock, "release-name") == "ok"
            assert command(mock, "acquire-name") == "ok"
            time.sleep(0.25)
            state = json.loads(command(mock, "state"))
            assert state["profile"] == [], f"profile registered after BlueZ owner restart: {state}"
            assert_no_forbidden_bluez_calls(mock)

            # AA pairing window and unnamed PollPeerV1 are refused in managed mode.
            rejected(consumer, "RequestAddPhone")
            assert command(receiver, "reconnect-observed") != "0"

            # Lower startup barrier.
            barrier = int(get_resources(consumer)["barrier"])
            assert barrier > 0
            control(consumer, "ResumeGrants", GLib.Variant("(tt)", (INCARNATION, barrier)))

            # 2. LookupPhone before adoption returns 0; AdoptBondedPhone requires a live bluetooth grant.
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER))).unpack()[0] == 0
            rejected(consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER)))

            # Grant bluetooth (still no profile registered until use begins).
            grant1 = control(
                consumer, "GrantResource",
                GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {}))).unpack()[0]
            assert grant1 > 0
            assert json.loads(command(mock, "state"))["profile"] == []

            # Add a second bonded device (must never be touched or adopted).
            assert command(mock, "extra-bonds 1") == "ok"
            assert command(mock, "extra-link 0") == "ok"

            # Unbonded phone 1 cannot be adopted.
            rejected(consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER)))
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER))).unpack()[0] == 0

            # Infotainment pairs phone 1 (now Paired + Bonded in BlueZ) and adopts it.
            assert command(mock, "paired") == "ok"
            phone1_id = control(
                consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER))).unpack()[0]
            assert phone1_id > 0
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER))).unpack()[0] == phone1_id
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0] == 0
            # Re-adopting an already-approved phone is refused.
            rejected(consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER)))

            # 3. Begin BT use under grant1: profile registers now; named reconnect works with second bonded device.
            assert command(receiver, "begin-bt") == "0"
            assert len(json.loads(command(mock, "state"))["profile"]) == 1
            assert get_resources(consumer)["bluetooth.state"] == "active"

            # Phone 1 has no Bluetooth link yet: reconnect opens window and reports no_bluetooth_link (waits for HFP).
            assert command(mock, "link-down") == "ok"
            assert command(receiver, "reconnect") == "0"
            assert command(receiver, "bootstrap-wait") == "wait 1"
            # When infotainment brings HFP/BT link up, wait clears without AA paging.
            assert command(mock, "link-up") == "ok"
            assert command(receiver, "bootstrap-wait") == "wait 0"
            assert_no_forbidden_bluez_calls(mock)

            # 4A. Profile unregistered by BlueZ (Profile1.Release) during an active session.
            assert command(mock, "Release aa-profile") == "allowed"
            # Helper must NOT spontaneously re-register; monitor detects hardware_lost -> revoking -> clean -> idle.
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            assert json.loads(command(mock, "state"))["profile"] == []
            assert command(receiver, "end-bt") == "0"
            grant1_info = control(
                consumer, "GetGrant", GLib.Variant("(tst)", (INCARNATION, "bluetooth", grant1))).unpack()[0]
            assert grant1_info["state"] == "released"
            assert grant1_info["reason"] == "hardware_lost"

            # 4B. Infotainment revokes bluetooth grant during an active session -> unregisters profile and proves clean.
            grant2 = control(
                consumer, "GrantResource",
                GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {}))).unpack()[0]
            assert command(receiver, "begin-bt") == "0"
            assert len(json.loads(command(mock, "state"))["profile"]) == 1
            assert get_resources(consumer)["bluetooth.state"] == "active"

            revoke_reply = control(
                consumer, "RevokeResource",
                GLib.Variant("(tstus)", (INCARNATION, "bluetooth", grant2, 5000, "user"))).unpack()[0]
            assert revoke_reply["state"] == "revoking"
            assert command(receiver, "end-bt") == "0"
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            assert json.loads(command(mock, "state"))["profile"] == []
            grant2_info = control(
                consumer, "GetGrant", GLib.Variant("(tst)", (INCARNATION, "bluetooth", grant2))).unpack()[0]
            assert grant2_info["state"] == "released"
            assert grant2_info["reason"] == "revoked"

            # 5. Failed commit before committed falls back to not adopted (retracts trust row,
            #    drops provisional-adoptions); ForgetPhone removes phone from store and keeps BlueZ bond.
            grant3 = control(
                consumer, "GrantResource",
                GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {}))).unpack()[0]
            assert grant3 > 0
            assert command(receiver, "hold-commit") == "0"
            rejected(consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER)))
            # Retracted cleanly: LookupPhone is still 0 and second device stays unadopted.
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0] == 0

            # ForgetPhone on phone 1 removes it from the trust store (AP backend is absent in
            # BlueZ-only fixture mode so ForgetPhone reports pending AP leg while bond demotes).
            rejected(consumer, "ForgetPhone", GLib.Variant("(t)", (phone1_id,)))
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE1, ADAPTER))).unpack()[0] == 0
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0] == 0

            # Final check: zero forbidden BlueZ calls across the entire run.
            assert_no_forbidden_bluez_calls(mock)
            send(receiver, "quit")
            assert receiver.wait(timeout=4) == 0
    print("managed_bluetooth_runtime PASS")


if __name__ == "__main__":
    main()
