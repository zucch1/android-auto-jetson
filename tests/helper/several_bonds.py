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
from bluez_runtime import Surface, command

ADAPTER = "02:00:00:00:00:AA"


def extra(index: int) -> str:
    return f"02:00:00:00:01:{index:02X}"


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
            return address if error == 0 else "refused"

        def mock(text: str) -> None:
            assert command(surface.mock, text) == "ok", text

        mock("remove")              # the new phone is not around yet
        mock("extra-bonds 4")
        assert rpc(f"reconcile {extra(0)} {ADAPTER} {extra(1)} {ADAPTER} {extra(2)} {ADAPTER}") == (0, 0)
        assert rpc(f"revoke {extra(2)} {ADAPTER}")[0] == 0
        assert f"{extra(2)} " in (state / "revoked-bonds").read_text()

        # Nothing connected: the revoked and the unrelated bond are both unadmitted devices that an
        # enrolment cannot tell apart from a new phone, and two approved phones are out of range.
        assert observed() == "refused", "a phone was observed with nothing connected and two candidates"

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
        assert peek(f"named {extra(2)} {ADAPTER}")[0] != 0, "a revoked bond was observed by name"
        assert peek(f"named {extra(3)} {ADAPTER}")[0] != 0, "an unmanaged bond was observed by name"

        # Two approved phones connected: refused (no order says which one the owner means) ...
        mock("extra-link 1")
        assert observed() == "refused", "one of two connected approved phones was guessed"
        # ... unless the receiver names one: the named phone wins over every other device.
        error, handle, address = peek(f"named {extra(1)} {ADAPTER}")
        assert (error, address) == (0, extra(1)), "the named phone was not observed"
        assert rpc(f"reconnect {handle}")[0] == 0, "the named phone did not reconnect"
        assert rpc("close")[0] == 0
        assert peek(f"named {extra(1)} 02:00:00:00:00:BB")[0] != 0, "an adapter-only mismatch was observed"
        mock("extra-unlink 1")

        # Connected flapping: each observation follows the link state, and an observation made
        # while connected still reconnects after the link drops (the window then waits for HFP).
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        mock("extra-unlink 0")
        assert observed() == "refused", "a disconnected approved phone was observed beside two others"
        assert rpc(f"reconnect {handle}")[0] == 0, "an exact observation was refused after a link flap"
        assert rpc("close")[0] == 0
        mock("extra-link 0")
        assert observed() == extra(0), "the phone was not observed again after its link came back"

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
        error, grant = rpc("issue 1")
        assert error == 0 and rpc(f"open {grant}")[0] == 0, "the enrolment window did not open"
        assert rpc("close")[0] == 0
        # The precondition stays where devices cannot be told apart: an unrelated bonded device
        # beside the new phone is refused, as before.
        mock("extra-bonds 4")
        mock("extra-unlink 2")
        mock("extra-unlink 3")
        assert observed() == "refused", "enrolment guessed between a new phone and an unrelated device"
        # The precise limit: while an approved phone is connected it is the observation, so an
        # enrolment then fails at authorization (the managed phone is not enrolled again).
        mock("extra-drop 2")
        mock("extra-drop 3")
        mock("extra-link 0")
        error, handle, address = peek()
        assert (error, address) == (0, extra(0))
        assert rpc(f"bind {handle} 2")[0] == 0
        error, grant = rpc("issue 2")
        assert error == 0 and rpc(f"open {grant}")[0] != 0, "an approved phone was enrolled again"

        ingress = command(surface.mock, "ingress")
        for member in (".Connect ", ".ConnectProfile ", ".Disconnect ", ".DisconnectProfile ",
                       ".CancelPairing ", ".RemoveDevice "):
            assert member not in ingress + " ", f"the helper called {member.strip()}: {ingress}"
        print("PASS several bonds: one connected approved phone or the named one is observed; "
              "ambiguity is refused; enrolment excludes approved bonds")
