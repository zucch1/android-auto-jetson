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
PHONE2 = "02:00:00:00:01:00"
PHONE3 = "02:00:00:00:01:01"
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

            helper_proc = stack.enter_context(process(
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

            # 6. Ambiguous RegisterProfile + failed rollback UnregisterProfile (r4923244103):
            #    must remain unproven (never clean) until UnregisterProfile succeeds.
            assert command(mock, "late-register-aa") == "ok"
            assert command(mock, "fail-unregister") == "ok"
            assert command(receiver, "begin-bt") != "0"
            assert len(json.loads(command(mock, "state"))["profile"]) == 1
            assert command(receiver, "bt-baseline") == "baseline 2"
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "unproven")
            rejected(consumer, "GrantResource",
                     GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {})))
            # Once UnregisterProfile succeeds, profile clears and baseline becomes clean -> idle.
            assert command(mock, "allow-unregister") == "ok"
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            assert json.loads(command(mock, "state"))["profile"] == []
            assert command(receiver, "bt-baseline") == "baseline 1"

            # 7. Receiver crash between stored and committed (r4923244097):
            #    approved-phones.json persists adoption_pending=1; on restart recovery retracts it.
            grant4 = control(
                consumer, "GrantResource",
                GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {}))).unpack()[0]
            assert grant4 > 0
            assert command(receiver, "exit-before-commit") == "0"
            rejected(consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER)))
            assert receiver.wait(timeout=4) == 9
            store_path = directory / "store"
            assert '"adoption_pending":1' in store_path.read_text()

            # Restart receiver against the same store and same helper: pending row is retracted.
            receiver2 = stack.enter_context(process(
                [str(fixture_bin), "receiver", helper_bus_addr, str(store_path), "managed-bluez"],
                env, report_stderr="receiver2"))
            assert line(receiver2) == "ready"
            control(consumer, "RegisterConsumer", GLib.Variant("(s)", ("org.custom.BluezConsumer",)))
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0] == 0
            assert '"adoption_pending":1' not in store_path.read_text()
            barrier2 = int(get_resources(consumer)["barrier"])
            control(consumer, "ResumeGrants", GLib.Variant("(tt)", (INCARNATION, barrier2)))
            grant5 = control(
                consumer, "GrantResource",
                GLib.Variant("(tstta{ss})", (INCARNATION, "bluetooth", 0, 0, {}))).unpack()[0]
            assert grant5 > 0
            phone2_id = control(
                consumer, "AdoptBondedPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0]
            assert phone2_id > 0
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE2, ADAPTER))).unpack()[0] == phone2_id
            assert_no_forbidden_bluez_calls(mock)
            send(receiver2, "quit")
            assert receiver2.wait(timeout=4) == 0

            # 8. Helper crash-atomic intent recovery (r4923244092):
            #    8A: 'P' intent with was_revoked=1 + stray managed entry rolls back and restores revoked-bonds.
            helper_proc.terminate()
            helper_proc.wait(timeout=4)
            assert command(mock, "extra-bonds 2") == "ok"
            managed_file = directory / "managed-bonds"
            revoked_file = directory / "revoked-bonds"
            prov_file = directory / "provisional-adoptions"
            managed_text = managed_file.read_text()
            if f"{PHONE3} {ADAPTER}\n" not in managed_text:
                managed_file.write_text(managed_text + f"{PHONE3} {ADAPTER}\n")
                managed_file.chmod(0o600)
            revoked_lines = [l for l in revoked_file.read_text().splitlines() if l and f"{PHONE3} {ADAPTER}" not in l]
            revoked_file.write_text("\n".join(revoked_lines) + "\n")
            revoked_file.chmod(0o600)
            prov_file.write_text(f"v2\n{PHONE3} {ADAPTER} 0123456789abcdef P 1\n")
            prov_file.chmod(0o600)

            helper_proc2 = stack.enter_context(process(
                [str(build / "aa-system-helper"), "--private-bus", helper_bus_addr, str(directory), "--managed"],
                env, report_stderr="helper2"))
            receiver3 = stack.enter_context(process(
                [str(fixture_bin), "receiver", helper_bus_addr, str(store_path), "managed-bluez"],
                env, report_stderr="receiver3"))
            assert line(receiver3) == "ready"
            control(consumer, "RegisterConsumer", GLib.Variant("(s)", ("org.custom.BluezConsumer",)))
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            wait(lambda: f"{PHONE3} {ADAPTER}\n" not in managed_file.read_text())
            assert f"{PHONE3} {ADAPTER}\n" in revoked_file.read_text()
            assert prov_file.read_text() == "v2\n"
            send(receiver3, "quit")
            assert receiver3.wait(timeout=4) == 0
            helper_proc2.terminate()
            helper_proc2.wait(timeout=4)

            #    8B: 'C' intent with was_revoked=1 before managed-bonds/clear_revocation + receiver
            #        adoption_pending=1 rolls forward on restart into managed-bonds and finalizes store.
            prov_file.write_text(f"v2\n{PHONE3} {ADAPTER} 123456789abcdef0 C 1\n")
            prov_file.chmod(0o600)
            store_data = json.loads(store_path.read_text())
            p3_id = store_data["next_phone_id"]
            store_data["next_phone_id"] = p3_id + 1
            store_data["phones"].append({
                "phone_id": p3_id,
                "strength": "bond-backed",
                "identity": {"kind": "wireless", "bond_address": PHONE3, "adapter": ADAPTER},
                "adoption_marker": 0x123456789abcdef0,
                "adoption_pending": 1,
            })
            store_path.write_text(json.dumps(store_data, separators=(",", ":")))
            store_path.chmod(0o600)

            stack.enter_context(process(
                [str(build / "aa-system-helper"), "--private-bus", helper_bus_addr, str(directory), "--managed"],
                env, report_stderr="helper3"))
            receiver4 = stack.enter_context(process(
                [str(fixture_bin), "receiver", helper_bus_addr, str(store_path), "managed-bluez"],
                env, report_stderr="receiver4"))
            assert line(receiver4) == "ready"
            control(consumer, "RegisterConsumer", GLib.Variant("(s)", ("org.custom.BluezConsumer",)))
            wait(lambda: get_resources(consumer)["bluetooth.state"] == "idle")
            assert control(consumer, "LookupPhone", GLib.Variant("(ss)", (PHONE3, ADAPTER))).unpack()[0] == p3_id
            assert f"{PHONE3} {ADAPTER}\n" in managed_file.read_text()
            assert f"{PHONE3} {ADAPTER}\n" not in revoked_file.read_text()
            assert prov_file.read_text() == "v2\n"
            assert '"adoption_pending":1' not in store_path.read_text()

            # Final check: zero forbidden BlueZ calls across the entire run.
            assert_no_forbidden_bluez_calls(mock)
            send(receiver4, "quit")
            assert receiver4.wait(timeout=4) == 0
    print("managed_bluetooth_runtime PASS")


if __name__ == "__main__":
    main()
