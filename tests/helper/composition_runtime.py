# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: /usr/bin/python3 -B tests/helper/composition_runtime.py build/host-dev
from __future__ import annotations

import contextlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from typing import TypedDict

from gi.repository import Gio, GLib

from bluez_runtime import Surface, command, control, rejected, wait
from private_bus import line, process
from comparison_cases import present


class NmState(TypedDict):
    active: bool
    valid: bool
    starts: int
    deactivations: int
    table: bool
    quarantined: bool


def describe_failed_start(child: subprocess.Popen[bytes], first_line: str) -> str:
    """What the NM double printed instead of "ready", plus its exit status."""
    with contextlib.suppress(subprocess.TimeoutExpired):
        child.wait(timeout=1)
    status = child.poll()
    return f"NM double did not report ready: stdout line {first_line!r}, exit status {status}"


class ComposedSurface(Surface):
    def platform_options(self, stack: contextlib.ExitStack, build: Path, directory: Path) -> list[str]:
        (directory / "state").mkdir(mode=0o700)
        (directory / "ap.conf").write_text("v1 wlan-test US jurisdiction-confirmed 5277\n")
        (directory / "ap.conf").chmod(0o600)
        # AF_UNIX paths are limited to 107 bytes (sun_path). A fixture directory under a deep CI
        # checkout (e.g. /home/runner/work/<repo>/<repo>/build/host-dev/<run>/<case>/cmd) exceeds
        # that, so the NM double's bind() fails and it never reports ready. Bind in a short private
        # directory (mkdtemp is 0700, owned by this user) instead of inside the fixture directory.
        socket_directory = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="aa-cmd-")))
        socket = str(socket_directory / "cmd")
        assert len(socket.encode()) < 100, f"command socket path too long for sun_path: {socket}"
        self.nm = stack.enter_context(process([str(build / "aa_nm_ap_test"), "--wire-double", self.address, socket],
                                              self.env, report_stderr="NetworkManager mock"))
        # The double reports ready once it owns the NetworkManager name (event-driven); the bound
        # only guards against a hung child on a loaded, parallel host.
        try:
            ready = line(self.nm, 30)
        except AssertionError as error:
            raise AssertionError(describe_failed_start(self.nm, f"<{error}>")) from error
        assert ready == "ready", describe_failed_start(self.nm, ready)
        return ["--combined", socket]

    def confirm(self, request: int, wrong: bool = False) -> None:
        super().confirm(request)
        command(self.mock, "comparison-start wrong" if wrong else "comparison-start")
        challenge = present(self, request)
        control(self.consumer, "RespondPairingComparison",
                GLib.Variant("(ttb)", (request, int(challenge["challenge_id"]), True)))
        command(self.mock, "paired")
        wait(lambda: command(self.receiver, "pending-pairings") == "0")

    def nm_state(self) -> NmState:
        return json.loads(command(self.nm, "state"))

    def approve_and_acquire(self) -> int:
        request = self.request()
        self.confirm(request)
        command(self.mock, "paired")
        assert command(self.receiver, "acquire") == "0"
        wait(lambda: self.nm_state()["active"])
        assert self.nm_state()["valid"] and self.nm_state()["starts"] == 1
        return self.phone()

    def forget_error(self, phone: int, expected: str) -> None:
        started = time.monotonic()
        try:
            self.forget(phone)
        except GLib.Error as error:
            assert expected in str(error), str(error)
        else:
            raise AssertionError("unexpected completed external revocation")
        assert time.monotonic() - started < 1.15

    def forget_after_ap_shutdown(self, phone: int, *, require_initial_timeout: bool = False) -> None:
        """Finish a committed forget when the AP worker outlives the first reply."""
        timed_out = False
        try:
            self.forget(phone)
        except GLib.Error as error:
            if (not error.matches(Gio.dbus_error_quark(), Gio.DBusError.FAILED)
                    or error.message != "GDBus.Error:org.freedesktop.DBus.Error.Failed: revocation pending"
                    or command(self.receiver, f"progress {phone}").split()[0] != "0"):
                raise
            timed_out = True

        if require_initial_timeout:
            assert timed_out, "ForgetPhone succeeded before the injected AP shutdown delay"
        if not timed_out:
            return

        # The helper keeps rotating credentials and shutting down after its
        # 250 ms reply deadline; the receiver's refresh loop finishes the
        # pending AP revocation by itself without a second ForgetPhone (#371).
        wait(lambda: command(self.receiver, "pending-revocations") == "0")


def ap_complete_bond_pending(surface: ComposedSurface) -> None:
    phone = surface.approve_and_acquire()
    before = surface.nm_state()["deactivations"]
    command(surface.mock, "fail-remove")
    # The bond leg needs no BlueZ removal (shared adapter, #136), so a refusing BlueZ cannot hold
    # the forget: both legs complete, and the bond stays paired, refused.
    surface.forget_after_ap_shutdown(phone)
    deactivated = surface.nm_state()["deactivations"]
    assert deactivated == before + 1
    assert not surface.nm_state()["active"] and not surface.nm_state()["table"]
    assert command(surface.receiver, "pending-revocations") == "0"
    assert command(surface.receiver, f"progress {phone}") == "none"
    assert surface.state()["removed"] == [] and surface.state()["remove_attempts"] == 0
    assert command(surface.mock, "NewConnection") == "rejected"
    assert command(surface.mock, "AuthorizeService hfp") == "rejected"
    assert surface.nm_state()["deactivations"] == deactivated
    print("PASS composed_forget_keeps_bond_refused_without_any_removal", flush=True)


def bond_complete_ap_pending(surface: ComposedSurface) -> None:
    phone = surface.approve_and_acquire()
    command(surface.nm, "fail-stop")
    surface.forget_error(phone, "revocation pending")
    assert surface.state()["removed"] == []  # kept (shared adapter, #136)
    assert surface.nm_state()["quarantined"] and surface.nm_state()["table"]
    for _ in range(2):
        surface.forget_error(phone, "revocation pending")
        assert command(surface.receiver, f"progress {phone}") == "0 1"
        assert surface.state()["removed"] == []
        assert surface.nm_state()["starts"] == 1
    command(surface.nm, "allow-stop")
    wait(lambda: not surface.nm_state()["table"])
    wait(lambda: command(surface.receiver, "pending-revocations") == "0")
    assert surface.state()["removed"] == []
    print("PASS composed_bond_ack_ap_retries_never_remove_the_bond", flush=True)


def durability_and_precommit(surface: ComposedSurface) -> None:
    phone = surface.approve_and_acquire()
    before = surface.nm_state()["deactivations"]
    command(surface.receiver, "fault-temp")
    surface.forget_error(phone, "trust store io failure")
    assert surface.phone() == phone and surface.nm_state()["deactivations"] == before
    assert surface.state()["removed"] == [] and surface.nm_state()["active"]
    command(surface.receiver, "fault-dir")
    command(surface.nm, "fail-stop")
    command(surface.mock, "fail-remove")
    surface.forget_error(phone, "Trust store replaced; crash durability unconfirmed.")
    command(surface.receiver, "fault-clear")
    assert surface.phone() == 0 and surface.nm_state()["deactivations"] > before
    for _ in range(3):
        surface.forget_error(phone, "Trust store replaced; crash durability unconfirmed.")
        # AP leg pending; the bond leg is resolved by reconciliation (the helper owns the removal).
        wait(lambda: command(surface.receiver, f"progress {phone}") == "0 1")
        assert surface.nm_state()["starts"] == 1
        assert command(surface.receiver, "pending-revocations") == "1"
    command(surface.nm, "allow-stop")
    command(surface.mock, "allow-remove")
    wait(lambda: not surface.nm_state()["table"])
    wait(lambda: command(surface.receiver, "pending-revocations") == "0")
    assert surface.state()["removed"] == []  # the forgotten bond is kept (shared adapter, #136)
    print("PASS composed_precommit_no_effects_and_703_wins_every_failed_retry", flush=True)


def wired_ap_only(surface: ComposedSurface) -> None:
    assert command(surface.receiver, "seed-wired") == "0"
    surface.forget_after_ap_shutdown(surface.phone())
    assert not surface.nm_state()["active"]
    assert command(surface.receiver, "pending-revocations") == "0"
    assert surface.state()["removed"] == []
    print("PASS composed_wired_deletion_requires_ap_and_no_bond", flush=True)


def cleanup_and_unregister(surface: ComposedSurface) -> None:
    surface.approve_and_acquire()
    assert command(surface.receiver, "unregister-profile") == "0"
    wait(lambda: not surface.state()["profile"])
    command(surface.mock, "release-name")
    command(surface.mock, "acquire-name")
    for _ in range(5):
        assert surface.state()["profile"] == []
        assert surface.nm_state()["active"]
        time.sleep(0.1)
    surface.receiver.kill()
    surface.receiver.wait(timeout=3)
    wait(lambda: not surface.nm_state()["table"] and not surface.state()["properties"]["Pairable"], 5)
    assert surface.state()["removed"] == []
    print("PASS composed_persistent_unregister_and_receiver_loss_cleanup_both", flush=True)


def live_peer_after_wired_revoke(surface: ComposedSurface, *, require_initial_timeout: bool = False) -> int:
    assert command(surface.receiver, "seed-wired") == "0"
    wired = surface.phone()
    assert wired != 0
    request = surface.request()
    surface.confirm(request)
    command(surface.mock, "paired")
    assert command(surface.receiver, "acquire") == "0"
    wait(lambda: surface.nm_state()["active"])
    assert command(surface.mock, "NewConnection") == "allowed"
    assert command(surface.mock, "fd-eof") == "open"
    surface.forget_after_ap_shutdown(wired, require_initial_timeout=require_initial_timeout)
    assert surface.phone() not in (0, wired)
    assert command(surface.receiver, "pending-revocations") == "0"
    assert not surface.nm_state()["active"] and not surface.nm_state()["table"]
    assert surface.state()["removed"] == []
    # Pairing closed when the comparison was accepted; the accepted peer's services stay authorized.
    assert not surface.state()["properties"]["Pairable"] and not surface.state()["properties"]["Discoverable"]
    assert command(surface.mock, "fd-eof") == "open"
    assert command(surface.mock, "AuthorizeService") == "allowed"
    return request


def assert_peer_cleaned(surface: ComposedSurface) -> None:
    state = surface.state()
    observed = (state["properties"]["Pairable"], state["properties"]["Discoverable"],
                command(surface.mock, "fd-eof"), command(surface.mock, "RequestAuthorization"))
    print(f"cleanup observation (Pairable, Discoverable, FD, authorization): {observed}", flush=True)
    assert observed == (False, False, "closed", "rejected"), observed
    assert command(surface.mock, "AuthorizeService") == "rejected"
    assert command(surface.mock, "NewConnection") == "rejected"
    assert state["removed"] == [] and surface.phone() != 0
    assert surface.receiver.poll() is None


def unregister_after_wired_revoke(surface: ComposedSurface) -> None:
    # Given: AP-only revocation left an unrelated approved wireless source live.
    live_peer_after_wired_revoke(surface)
    # When: the consumer unregisters without stopping the receiver.
    control(surface.consumer, "UnregisterConsumer")
    # Then: matching source cleanup closes Bluetooth, without deleting its bond.
    assert_peer_cleaned(surface)
    print("PASS composed_unregister_after_wired_ap_revoke_cleans_live_peer", flush=True)


def cancel_after_wired_revoke(surface: ComposedSurface) -> None:
    # Given
    request = live_peer_after_wired_revoke(surface)
    # When
    surface.cancel(request)
    # Then
    assert_peer_cleaned(surface)
    print("PASS composed_matching_cancel_after_wired_ap_revoke_cleans_live_peer", flush=True)


def consumer_loss_after_wired_revoke(surface: ComposedSurface) -> None:
    # Given: the AP stop outlasts the helper's initial reply deadline (#262).
    command(surface.nm, "delay-stop")
    live_peer_after_wired_revoke(surface, require_initial_timeout=True)
    # When: only the registered consumer name loses its owner.
    released = surface.consumer.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ReleaseName", GLib.Variant("(s)", ("org.custom.BluezConsumer",)), None, Gio.DBusCallFlags.NONE, 1000, None)
    assert released.unpack() == (1,)
    assert command(surface.receiver, "refresh") == "0"
    # Then
    assert_peer_cleaned(surface)
    print("PASS composed_consumer_owner_loss_after_wired_ap_revoke_cleans_live_peer", flush=True)


def pending_bind_survives_other_phone_forget(surface: ComposedSurface) -> None:
    # Given: approved wired A and wireless B's captured, unconfirmed BlueZ bind.
    assert command(surface.receiver, "seed-wired") == "0"
    phone_a = surface.phone()
    request_b = surface.request()
    # When: A's committed retirement completes before B confirms.
    surface.forget_after_ap_shutdown(phone_a)
    assert command(surface.receiver, "pending-revocations") == "0"
    # Then: B's exact binding still opens a usable pairing window.
    surface.confirm(request_b)
    assert surface.phone() not in (0, phone_a)
    assert command(surface.mock, "AuthorizeService") == "allowed"
    print("PASS composed_pending_bind_survives_other_phone_forget", flush=True)


def pending_ap_survives_other_phone_forget(surface: ComposedSurface) -> None:
    # Given: approved wired A and wireless B's confirmed, unconsumed AP grant.
    assert command(surface.receiver, "seed-wired") == "0"
    phone_a = surface.phone()
    surface.confirm(surface.request())
    command(surface.mock, "paired")
    assert surface.nm_state()["starts"] == 0
    # When: A's committed retirement completes before B acquires AP.
    surface.forget_after_ap_shutdown(phone_a)
    assert command(surface.receiver, "pending-revocations") == "0"
    # Then: default-source lookup and both local/remote grants remain usable.
    assert command(surface.receiver, "acquire") == "0"
    wait(lambda: surface.nm_state()["active"])
    assert surface.nm_state()["valid"] and surface.nm_state()["starts"] == 1
    assert command(surface.mock, "AuthorizeService") == "allowed"
    assert surface.phone() not in (0, phone_a)
    print("PASS composed_pending_ap_survives_other_phone_forget", flush=True)


def pending_bind_survives_lease_owner_forget(surface: ComposedSurface) -> None:
    # Given: wireless A owns the lease and socket; distinct B is bound but unconfirmed.
    phone_a = surface.approve_and_acquire()
    assert command(surface.mock, "NewConnection") == "allowed"
    assert command(surface.mock, "fd-eof") == "open"
    command(surface.mock, "observe-other")
    request_b = surface.request()
    command(surface.mock, "observe-first")
    command(surface.mock, "multiple")
    # When: retiring A closes its lease; A's BlueZ bond is kept (shared adapter, #136).
    surface.forget_after_ap_shutdown(phone_a)
    assert command(surface.receiver, "pending-revocations") == "0"
    assert surface.phone() == 0
    assert surface.state()["removed"] == []
    assert not surface.state()["properties"]["Pairable"] and not surface.nm_state()["active"]
    assert command(surface.mock, "fd-eof") == "closed"
    assert command(surface.mock, "RequestAuthorization wrong") == "rejected"
    # Then: B's original bound observation still authorizes, without re-observing.
    print("A retired; confirming B's original pending observation", flush=True)
    surface.confirm(request_b, wrong=True)
    assert surface.phone() not in (0, phone_a)
    assert command(surface.mock, "AuthorizeService") == "rejected"
    assert command(surface.mock, "AuthorizeService wrong") == "allowed"
    command(surface.mock, "paired")
    assert command(surface.mock, "AuthorizeService wrong") == "allowed"
    assert command(surface.mock, "NewConnection wrong") == "allowed"
    assert command(surface.mock, "fd-eof") == "open"
    print("PASS composed_pending_bind_survives_lease_owner_forget", flush=True)


def slow_ap_revoke_reenrol_without_retry(surface: ComposedSurface) -> None:
    # Given: an approved wireless phone with an active AP and slow NM deactivation (500 ms, #371).
    phone = surface.approve_and_acquire()
    before = surface.nm_state()["deactivations"]
    command(surface.nm, "delay-stop")
    assert command(surface.receiver, "stop-clock") == "0"
    # When: ForgetPhone runs once; trust is removed while AP shutdown outlives the 250 ms budget.
    surface.forget_error(phone, "revocation pending")
    assert surface.phone() == 0
    assert command(surface.receiver, "pending-revocations") == "1"
    assert command(surface.receiver, "start-clock") == "0"
    # Then: the receiver finishes the pending AP revocation by itself with no extra rotation,
    # and re-adding the same phone works without a second ForgetPhone or restart.
    wait(lambda: command(surface.receiver, "pending-revocations") == "0")
    assert not surface.nm_state()["active"] and not surface.nm_state()["table"]
    assert surface.nm_state()["deactivations"] == before + 1
    command(surface.mock, "unpaired")
    request = surface.request()
    surface.confirm(request)
    assert surface.phone() not in (0, phone)
    assert surface.nm_state()["deactivations"] == before + 1
    print("PASS composed_slow_ap_revoke_finishes_automatically_and_allows_reenrolment", flush=True)


def main() -> None:
    build = Path(sys.argv[1]).resolve()
    for scenario in (ap_complete_bond_pending, bond_complete_ap_pending, durability_and_precommit, wired_ap_only,
                     cleanup_and_unregister, unregister_after_wired_revoke, cancel_after_wired_revoke,
                     consumer_loss_after_wired_revoke, slow_ap_revoke_reenrol_without_retry,
                     pending_bind_survives_other_phone_forget,
                     pending_ap_survives_other_phone_forget, pending_bind_survives_lease_owner_forget):
        with tempfile.TemporaryDirectory(prefix="cmp-", dir=build) as temporary:
            with contextlib.ExitStack() as stack:
                scenario(ComposedSurface(stack, build, Path(temporary)))


if __name__ == "__main__":
    main()
