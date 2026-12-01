# SPDX-License-Identifier: GPL-3.0-or-later
"""Real private-bus helper and mock BlueZ holding several bonds (#244): which phone is observed.

Extras 00 and 01 are approved phones (managed by the helper and reconciled), 02 is a revoked bond,
03 is a device infotainment paired that the helper never managed. The primary mock device
(02:00:00:00:00:01) is the new, unbonded phone of an enrolment, absent until it is needed.
"""
import contextlib
from pathlib import Path
import sys
import tempfile
from gi.repository import Gio, GLib
from bluez_runtime import Surface, command, control, wait
from comparison_cases import affirmative
from private_bus import line, process

ADAPTER = "02:00:00:00:00:AA"


def extra(index: int) -> str:
    return f"02:00:00:00:{1 + index // 256:02X}:{index % 256:02X}"


build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="several-bonds-", dir=build) as directory:
    state = Path(directory)
    managed = state / "managed-bonds"
    managed.write_text("v1\n" + "".join(f"{extra(i)} {ADAPTER}\n" for i in range(3)))
    managed.chmod(0o600)
    with contextlib.ExitStack() as stack:
        surface = Surface(stack, build, state, probe=True)

        def rpc(text: str) -> tuple[int, ...]:
            return tuple(map(int, command(surface.receiver, text).split()))

        def peek(text: str = "peek") -> tuple[int, int, str]:
            error, handle, address = command(surface.receiver, text).split()
            return int(error), int(handle), address

        def observed() -> str:
            error, _, address = peek()
            if error == 0:
                return address
            assert error == 1001, f"observation failed with {error} instead of being refused"
            return "refused"

        def unadmitted(address: str, adapter: str = ADAPTER) -> bool:
            # Success, no handle, no identity: the helper's answer for a phone it does not admit.
            return command(surface.receiver, f"named {address} {adapter}").split() == ["0", "0", "-"]

        def mock(text: str) -> None:
            assert command(surface.mock, text) == "ok", text

        mock("remove")              # the new phone is not around yet
        mock("extra-bonds 4")
        assert rpc(f"reconcile {extra(0)} {ADAPTER} {extra(1)} {ADAPTER} {extra(2)} {ADAPTER}") == (0, 0)
        assert rpc(f"revoke {extra(2)} {ADAPTER}")[0] == 0
        assert f"{extra(2)} " in (state / "revoked-bonds").read_text()

        # Nothing connected: the revoked and the unrelated bond are both unadmitted devices that an
        # enrolment cannot tell apart from a new phone, and two approved phones are out of range.
        assert peek()[0] == 1001, "a phone was observed with nothing connected and two candidates"
        # Nothing connected and unrelated devices listed: the named phone is observed and reconnects.
        error, handle, address = peek(f"named {extra(0)} {ADAPTER}")
        assert (error, address) == (0, extra(0)), "the named phone was not observed while nothing was connected"
        assert rpc(f"reconnect {handle}")[0] == 0, "the named phone did not reconnect while nothing was connected"
        assert rpc("close")[0] == 0

        # Two approved bonds, one present (connected): it is observed and reconnects. The stale
        # approved bond, the revoked bond and the unrelated paired device neither block nor win.
        mock("extra-link 0")
        assert observed() == extra(0), "the one connected approved phone was not observed"
        error, handle, _ = peek()
        assert error == 0 and rpc(f"reconnect {handle}")[0] == 0, "the connected approved phone did not reconnect"
        assert rpc("close")[0] == 0
        mock("extra-link 2")        # the revoked bond connects
        mock("extra-link 3")        # the unrelated paired device connects
        assert observed() == extra(0), "a revoked or unrelated connected device blocked or won"
        assert unadmitted(extra(2)), "a revoked bond was observed by name"
        assert unadmitted(extra(3)), "an unmanaged bond was observed by name"

        # Two approved phones connected: refused (no order says which one the owner means) ...
        mock("extra-link 1")
        assert observed() == "refused", "one of two connected approved phones was guessed"
        # ... unless the receiver names one: the named phone wins over every other device.
        error, handle, address = peek(f"named {extra(1)} {ADAPTER}")
        assert (error, address) == (0, extra(1)), "the named phone was not observed"
        assert rpc(f"reconnect {handle}")[0] == 0, "the named phone did not reconnect"
        assert rpc("close")[0] == 0
        assert unadmitted(extra(1), "02:00:00:00:00:BB"), "an adapter-only mismatch was observed"
        mock("extra-unlink 1")

        # The link state the inventory reports: each observation follows it. Here only the inventory
        # changes (no PropertiesChanged), so the earlier observation still names the same device and
        # reconnects (the window then waits for HFP).
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        mock("extra-unlink 0")
        assert observed() == "refused", "a disconnected approved phone was observed beside two others"
        assert rpc(f"reconnect {handle}")[0] == 0, "an exact observation was refused after an inventory-only change"
        assert rpc("close")[0] == 0
        mock("extra-link 0")
        assert observed() == extra(0), "the phone was not observed again after its link came back"

        # A link drop as BlueZ reports it (PropertiesChanged) invalidates the observation.
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        mock("extra-connected-false 0")
        assert rpc(f"reconnect {handle}")[0] == 1001, "an observation survived the phone's link drop"
        mock("extra-link 0")

        # The observed device disappears, or BlueZ replaces its object, between observe and use.
        error, handle, _ = peek()
        mock("extra-drop 0")
        assert rpc(f"reconnect {handle}")[0] == 1001, "a vanished device was reconnected"
        mock("extra-bonds 4")
        error, handle, _ = peek()
        mock("extra-recreate 0")
        assert rpc(f"reconnect {handle}")[0] == 1001, "a replaced device object was reconnected"
        # Another device appearing after the observation changes nothing for the observed phone.
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        mock("extra-link 1")
        assert rpc(f"reconnect {handle}")[0] == 0, "an exact observation was refused after another phone connected"
        assert rpc("close")[0] == 0
        mock("extra-unlink 1")

        # Enrolment with approved bonds present: they are excluded from the count, so the new phone
        # is the one candidate once no unrelated or revoked device is listed and no approved phone
        # is connected.
        mock("extra-unlink 0")
        mock("extra-drop 2")
        mock("extra-drop 3")
        assert observed() == "refused", "one of two disconnected approved phones was guessed"
        mock("restore")
        error, handle, address = peek()
        assert (error, address) == (0, "02:00:00:00:00:01"), "the new phone was not the enrolment candidate"
        assert rpc(f"bind {handle} 1")[0] == 0
        # A later observation of the device replaces unbound ones only, never this bound one.
        assert [peek()[0] for _ in range(2)] == [0, 0]
        error, grant = rpc("issue 1")
        assert error == 0 and rpc(f"open {grant}")[0] == 0, "the enrolment window did not open"
        assert rpc("close")[0] == 0
        # The precondition stays where devices cannot be told apart: an unrelated bonded device
        # beside the new phone is refused, as before.
        mock("extra-bonds 4")
        mock("extra-unlink 2")
        mock("extra-unlink 3")
        assert observed() == "refused", "enrolment guessed between a new phone and an unrelated device"
        # The standalone limit: while an approved phone is connected it is the observation, and
        # authorization refuses to enrol it again (the receiver refuses earlier, see below).
        mock("extra-drop 2")
        mock("extra-drop 3")
        mock("extra-link 0")
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        assert rpc(f"bind {handle} 2")[0] == 0
        error, grant = rpc("issue 2")
        assert error == 0 and rpc(f"open {grant}")[0] == 1001, "an approved phone was enrolled again"

        # Only that answer says "not admitted" (the receiver may then enrol the phone again): a full
        # observation table and a receiver the helper cannot authenticate are refusals.
        second = stack.enter_context(process([str(build / "aa_bluez_peer_probe"), surface.address], surface.env))
        assert line(second) == "ready"
        for index in (0, 3):  # the same executable, while the first receiver is bound
            answer = command(second, f"named {extra(index)} {ADAPTER}").split()
            assert answer == ["1001", "0", "-"], f"an unauthenticated receiver got an answer: {answer}"
        assert unadmitted(extra(3))
        for source in range(3, 40):
            error, handle, _ = peek()
            if error:
                break
            assert rpc(f"bind {handle} {source}")[0] == 0
        assert error == 1001, "the observation slots never filled"
        for index in (0, 3):
            assert peek(f"named {extra(index)} {ADAPTER}")[0] == 1001, "a full helper answered about admission"

        assert command(surface.mock, "ingress") == "", "the helper made a Device1/Adapter1 call"

# More than 256 eligible devices: none is left out of the choice or of reconciliation. Extra 0 is
# approved and managed; the last one, listed past 256 others, is approved and bonded but its commit
# never landed (journalled).
LAST = 256
with tempfile.TemporaryDirectory(prefix="many-bonds-", dir=build) as directory:
    state = Path(directory)
    for name, index in (("managed-bonds", 0), ("pending-removals", LAST)):
        (state / name).write_text(f"v1\n{extra(index)} {ADAPTER}\n")
        (state / name).chmod(0o600)
    with contextlib.ExitStack() as stack:
        surface = Surface(stack, build, state, probe=True)

        def ask(text: str) -> list[str]:
            return command(surface.receiver, text).split()

        assert command(surface.mock, "remove") == "ok"
        assert command(surface.mock, f"extra-bonds {LAST + 1}") == "ok"
        assert ask(f"reconcile {extra(0)} {ADAPTER} {extra(LAST)} {ADAPTER}") == ["0", "0"], \
            "an approved bond past 256 others was counted as unadmitted"
        assert extra(LAST) in (state / "managed-bonds").read_text()
        assert command(surface.mock, "extra-link 0") == "ok"
        assert ask("peek")[::2] == ["0", extra(0)]
        assert command(surface.mock, f"extra-link {LAST}") == "ok"
        assert ask("peek")[0] == "1001", "a second connected approved phone past 256 others was not counted"
        error, handle, address = ask(f"named {extra(LAST)} {ADAPTER}")
        assert (error, address) == ("0", extra(LAST)) and ask(f"reconnect {handle}")[0] == "0"
        assert command(surface.mock, "ingress") == ""


def add_phone(surface: Surface) -> str:
    try:
        control(surface.consumer, "RequestAddPhone")
    except GLib.Error as error:
        return str(error)
    return ""


# The receiver (RequestAddPhone) beside the same helper: a connected phone that is already approved
# is refused at once, with no request, signal or grant, and its observation is released.
PRIMARY = "02:00:00:00:00:01"
for admitted in (True, False):
    with tempfile.TemporaryDirectory(prefix="add-phone-", dir=build) as directory:
        with contextlib.ExitStack() as stack:
            surface = Surface(stack, build, Path(directory))
            if admitted:
                first = surface.request()
                surface.confirm(first)
                affirmative(surface, first)
                assert command(surface.mock, "paired") == "ok"
                wait(lambda: surface.phone() != 0)
                surface.cancel(first)
                assert command(surface.mock, "link-up") == "ok"
            else:
                assert command(surface.receiver, f"seed-wireless {PRIMARY} {ADAPTER}") == "0"
                assert command(surface.mock, "paired") == "ok"
            requests: list[str] = []

            def drain() -> None:
                # The service's later reply comes after its earlier signals on this connection.
                control(surface.consumer, "GetState")
                while GLib.MainContext.default().iteration(False):
                    pass
            surface.consumer.signal_subscribe(None, "org.custom.AndroidAutoReceiver1", None, None, None,
                Gio.DBusSignalFlags.NONE, lambda *args: requests.append(args[4]))
            drain()
            requests.clear()
            if admitted:
                assert command(surface.receiver, "reconnect") == "0"
                assert command(surface.mock, "extra-bonds 1") == "ok"  # a new phone beside it
                # More refusals than the helper's 16 observations: each one was released.
                for _ in range(17):
                    refusal = add_phone(surface)
                    assert "system helper rejected request" in refusal, refusal or "an approved phone got a request"
                    assert command(surface.receiver, "pending-pairings") == "0"
                assert command(surface.receiver, "reconnect") == "0", "a refused request kept its observation"
                assert not surface.state()["properties"]["Pairable"]
            else:
                # An approval the helper does not admit is enrolled again (docs/system-helper.md).
                assert add_phone(surface) == "", "an unadmitted approval could not be enrolled again"
            drain()
            assert ("PairingRequest" in requests) == (not admitted), requests
            if admitted:
                # Only an unadmitted device is there: each poll is refused by the receiver and its
                # observation replaces the previous one, so retries never fill the helper's 16 slots.
                assert command(surface.mock, "link-down") == "ok"
                refusals = {command(surface.receiver, "reconnect-observed") for _ in range(20)}
                assert len(refusals) == 1 and refusals.isdisjoint({"0", "1001"}), refusals
                assert command(surface.mock, "link-up") == "ok"
                assert command(surface.receiver, "reconnect-observed") == "0", "refused polls blocked the approved phone"
                # An approval the helper does not admit (the extra phone) beside the admitted one:
                # the connected admitted phone is still refused at once.
                assert command(surface.receiver, f"seed-wireless {extra(0)} {ADAPTER}") == "0"
                requests.clear()
                for _ in range(17):
                    refusal = add_phone(surface)
                    assert "system helper rejected request" in refusal, refusal or "an admitted phone got a request"
                drain()
                assert "PairingRequest" not in requests, requests
                assert command(surface.receiver, "pending-pairings") == "0"
                # The unadmitted approval itself can be enrolled again.
                assert command(surface.mock, "link-down") == "ok"
                assert add_phone(surface) == "", "an unadmitted approval could not be enrolled again"
            assert command(surface.mock, "ingress") == ""

print("PASS several bonds: one connected approved phone or the named one is observed; ambiguity is "
      "refused, past 256 devices too; enrolment excludes approved bonds and refuses an approved phone at once")
