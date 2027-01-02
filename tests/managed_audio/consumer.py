# SPDX-License-Identifier: GPL-3.0-or-later
"""Independent fake controller and PCM reader on a private session bus."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time

from gi.repository import Gio, GLib

import speaker

PATH = "/org/custom/AndroidAutoReceiver"
INTERFACE = "org.custom.AndroidAutoReceiver1"
HEADER = struct.Struct("<BBBBIIIQQQQ")
START, PCM, RESET, END = range(1, 5)


def connection():
    flags = Gio.DBusConnectionFlags
    return Gio.DBusConnection.new_for_address_sync(
        os.environ["DBUS_SESSION_BUS_ADDRESS"],
        flags.AUTHENTICATION_CLIENT | flags.MESSAGE_BUS_CONNECTION, None, None)


def check(record, kind, role, epoch, delivery, first, count, timestamp):
    width = 4 if role == 1 else 2
    assert HEADER.unpack_from(record) == (
        1, kind, role, int(bool(timestamp)), 48000 if role == 1 else 16000,
        width // 2, count, epoch, delivery, first, timestamp)
    assert len(record) == HEADER.size + width * count
    return record[HEADER.size:]


def marker(role, timestamp, size):
    offset = (timestamp + role) % 256
    return (bytes(range(256)) * (2 + size // 256))[offset:offset + size]


def exercise(destination, link):
    bus, other = connection(), connection()

    window = 4 if link == "wireless" else 1
    capacity = window * 2048 * 8
    terms = dict(max_frames="2048", capacity_bytes=str(capacity), stall_ms="5", retire_ms="25")

    def call(method, signature="", *values, peer=bus, error=None):
        if method == "GrantResource" and signature == "tstt":
            signature += "a{ss}"
            values += (terms,)
        try:
            result, fds = peer.call_with_unix_fd_list_sync(
                destination, PATH, INTERFACE, method, GLib.Variant(f"({signature})", values),
                None, Gio.DBusCallFlags.NONE, 3000, None)
        except GLib.Error as exc:
            if error and Gio.DBusError.get_remote_error(exc) == INTERFACE + ".Error." + error:
                return
            raise
        assert not error, f"{method} accepted {error}"
        if method == "OpenAudio":
            handle, version, maximum = result.unpack()
            assert version == values[-2] and maximum == min(values[-1], 8192) // 4 * 4
            sock = socket.socket(fileno=fds.get(handle))
            assert sock.type == socket.SOCK_SEQPACKET
            sock.settimeout(2)
            return sock
        return result.unpack()[0] if result.n_children() else None

    caps = call("GetExtendedCapabilities")
    assert caps["resources.mode"] == "managed" and caps["resources.audio"] == "true"
    assert caps["audio.experimental.pcm"] == "1"
    assert caps["audio.experimental.retirement"] == "1"
    inc = int(caps["resources.incarnation"])
    call("GetResources", error="PeerUnauthorized")
    call("RegisterConsumer", "s", other.get_unique_name(), error="PeerUnauthorized")
    registration = call("RegisterConsumer", "s", bus.get_unique_name())
    call("RegisterConsumer", "s", other.get_unique_name(), peer=other, error="PeerUnauthorized")
    barrier = int(call("GetResources")["barrier"])
    assert barrier
    call("GrantResource", "tstt", inc, "audio", 0, 0, error="StaleState")
    call("ResumeGrants", "tt", inc ^ 1, barrier, error="StaleIncarnation")
    call("ResumeGrants", "tt", inc, barrier)
    state = call("GetResources")
    call("ResumeGrants", "tt", inc, barrier)
    assert call("GetResources") == state
    session, want = int(state["session"]), int(state["audio.want_id"])
    assert state["audio.state"] == "wanted" and want and session
    call("RefuseResource", "tsts", inc, "audio", want, "busy")
    assert call("GetResources")["audio.state"] == "refused"
    call("GrantResource", "tstt", inc, "audio", want, 0, error="StaleState")
    for overrides in (dict(capacity_bytes=str(capacity - 1)), dict(stall_ms="0"),
                      dict(retire_ms="0"), dict(max_frames="2049"), dict(drop="true")):
        call("GrantResource", "tstta{ss}", inc, "audio", 0, 0, terms | overrides,
             error="MalformedRequest")
    # Fail AAP READY before the fd handoff. No output confirmation is due.
    failed = call("GrantResource", "tstt", inc, "audio", 0, 0)
    call("TestFailNextSend")
    call("OpenAudio", "tttuu", inc, failed, session, 1, 64, error="Transport")
    result = call("GetGrant", "tst", inc, "audio", failed)
    assert result["state"] == "released" and result["reason"] == "hardware_lost", result
    assert result["aa_clean"] == "true" and result["submitted"] == "0"
    state = call("GetResources")
    assert state["audio.state"] == "wanted" and int(state["session"]) == session
    grant = call("GrantResource", "tstt", inc, "audio", int(state["audio.want_id"]), 0)
    args = inc, grant, session
    call("OpenAudio", "tttuu", *args, 1, 64, peer=other, error="PeerUnauthorized")
    call("OpenAudio", "tttuu", inc, grant, session + 1, 1, 64, error="StaleState")
    for version, block in ((3, 64), (1, 63)):
        call("OpenAudio", "tttuu", *args, version, block, error="MalformedRequest")
    sock = call("OpenAudio", "tttuu", *args, 1, 67)
    active = call("GetResources")
    call("ResumeGrants", "tt", inc, barrier)
    assert call("GetResources") == active
    call("OpenAudio", "tttuu", *args, 1, 64, error="StaleState")

    def step(role, timestamp, frames, gap=0, **kwargs):
        call("TestStep", "utut", role, timestamp, frames, gap, **kwargs)

    def report(epoch, accepted, presented, dropped=0):
        sock.sendall(struct.pack("<6Q", epoch, accepted, presented, dropped,
                                 presented if dropped else 0, presented + dropped if dropped else 0))

    def read(*expected):
        data = check(sock.recv(9000), *expected)
        kind, _, epoch, _, first, count, _ = expected
        if kind == PCM:
            report(epoch, first + count, first + count)
        return data

    def stats(number=None):
        return call("GetGrant", "tst", inc, "audio", grant if number is None else number)

    def retire(proof="drained"):
        call("ConfirmAudioRetired", "ttts", inc, grant, session, proof)
        result = stats()
        assert result["state"] == "released" and result["aa_clean"] == "true"
        for key in result:
            if key == "submitted" or key.endswith(".submitted"):
                prefix = key[:-len("submitted")]
                assert int(result[key]) == sum(int(result[prefix + field])
                                               for field in ("presented", "discarded", "unknown"))
        return result

    def reopen(block=8192, version=1):
        nonlocal grant, sock
        want = int(call("GetResources")["audio.want_id"])
        grant = call("GrantResource", "tstt", inc, "audio", want, 0)
        sock = call("OpenAudio", "tttuu", inc, grant, session, version, block)

    def revoke():
        call("RevokeResource", "tst", inc, "audio", grant)
        assert int(call("GetResources")["session"]) == session
        call("GrantResource", "tstt", inc, "audio", 0, 0, error="StaleState")

    if len(sys.argv) == 4:
        revoke()
        retire()
        sock.close()
        name = sys.argv[3]
        if name == "steady":
            gaps = [0] + [i * 2048 * 10**9 // 48000 - (i - 1) * 2048 * 10**9 // 48000
                          for i in range(1, 1024)]
        else:
            path = Path(__file__).parents[1] / f"fixtures/audio/{name}.txt"
            gaps = [0] + list(map(int, path.read_text().split()))
            assert len(gaps) == {"r1": 42667, "r4": 42579, "r6": 42581}[name]
        terms["stall_ms"] = "1000"
        reopen(version=2)
        step(5, 1, 1000000)
        result = speaker.replay(sock, step, stats, report, gaps, marker)
        assert call("TestPump") and int(stats()["acks"]) == len(gaps)
        revoke()
        assert int(retire()["presented"]) == len(gaps) * 2048
        sock.close()
        print(name, result)
        assert (result["credit_waits"] == 0) == (name == "steady")
        return

    # Guidance alone, split without scaling samples or changing delivery ID.
    step(2, 500, 37)
    read(START, 2, 1, 1, 0, 0, 500)
    data = read(PCM, 2, 1, 1, 0, 32, 500) + read(PCM, 2, 1, 1, 32, 5, 500)
    assert data == marker(2, 500, 74)
    step(2, 200, 1)
    read(RESET, 2, 1, 2, 37, 0, 200)
    read(START, 2, 2, 2, 0, 0, 200)
    assert read(PCM, 2, 2, 2, 0, 1, 200) == marker(2, 200, 2)
    step(1, 0, 4)
    read(START, 1, 3, 3, 0, 0, 0)
    assert read(PCM, 1, 3, 3, 0, 4, 0) == marker(1, 0, 16)
    step(3, 123, 2)
    read(START, 3, 4, 4, 0, 0, 123)
    assert read(PCM, 3, 4, 4, 0, 2, 123) == marker(3, 123, 4)
    step(3, 0, 0)
    read(END, 3, 4, 4, 2, 0, 123)

    signals = []
    bus.signal_subscribe(destination, INTERFACE, "AudioFocusRequested", PATH, None, 0,
                         lambda *args: signals.append(args[5].unpack()))

    def request(kind):
        call("TestFocus", "u", kind)
        deadline = time.monotonic() + 2
        while not signals and time.monotonic() < deadline:
            GLib.MainContext.default().iteration(False)
        scope = signals.pop(0)
        assert scope[:4] == (inc, registration, session, grant)
        assert scope[5:] == (kind, "unknown")
        return scope[:5]

    stale = request(1)
    current = request(3)
    call("ReplyAudioFocus", "tttttu", *stale, 1, error="StaleState")
    for index in range(5):
        wrong = list(current)
        wrong[index] += 1
        call("ReplyAudioFocus", "tttttu", *wrong, 1,
             error="StaleIncarnation" if not index else "StaleState")
    call("ReplyAudioFocus", "tttttu", *current, 2)
    call("ReplyAudioFocus", "tttttu", *current, 2, error="StaleState")
    stale = request(4)
    call("GrantResource", "tstt", inc, "audio", 0, grant, error="StaleState")
    revoke()
    call("ConfirmAudioRetired", "ttts", inc, grant, session + 1, "drained", error="StaleState")
    call("ConfirmAudioRetired", "ttts", inc, grant, session, "drained", peer=other,
         error="PeerUnauthorized")
    retire()
    read(END, 1, 3, 3, 4, 0, 0)
    read(END, 2, 2, 2, 1, 0, 200)
    assert sock.recv(1) == b""
    sock.close()
    call("ReplyAudioFocus", "tttttu", *stale, 1, error="StaleState")
    call("OpenAudio", "tttuu", *args, 1, 64, error="StaleState")

    status = call("GetGrant", "tst", inc, "audio", grant)
    assert status["state"] == "released" and status["sent"] == status["submitted"] == "44"
    assert status["cancelled"] == status["unsent_records"] == "0"

    reopen(9999)
    current = request(1)
    call("ReplyAudioFocus", "tttttu", *stale, 1, error="StaleState")
    call("ReplyAudioFocus", "tttttu", *current, 1)
    # Recorded A26 arrival intervals, synthetic content time and markers.
    trace = Path(__file__).parents[1] / "fixtures/audio/r1.txt"
    gaps = [0] + list(map(int, trace.read_text().split()))
    assert len(gaps) == 42667
    count = len(gaps) if link == "wireless" else 128
    for i, gap in enumerate(gaps[:count]):
        timestamp = 1 + i * 2048 * 1000000 // 48000
        step(1, timestamp, 2048, gap)
        if i == 0:
            read(START, 1, 5, 5, 0, 0, timestamp)
        assert read(PCM, 1, 5, 5 + i, i * 2048, 2048, timestamp) == marker(1, timestamp, 8192)

    assert call("TestPump")
    assert int(stats()["acks"]) == count
    revoke()
    read(END, 1, 5, 4 + count, count * 2048, 0, timestamp)
    assert sock.recv(1) == b""
    assert int(retire()["presented"]) == count * 2048
    sock.close()
    raised = call("ReleaseAll", "t", inc)
    assert raised > barrier and raised == call("ReleaseAll", "t", inc)
    call("ResumeGrants", "tt", inc, barrier, error="StaleState")
    call("ResumeGrants", "tt", inc, raised)
    call("ResumeGrants", "tt", inc, barrier, error="StaleState")
    want = int(call("GetResources")["audio.want_id"])
    grant = call("GrantResource", "tstt", inc, "audio", want, 0)
    sock = call("OpenAudio", "tttuu", inc, grant, session, 1, 64)
    # Unknown time is invalid on the wire but preserves the comparison
    # point. Only the backwards jump across it starts another epoch.
    delivery = 5 + count
    for epoch, final in ((6, 200), (8, 600)):
        step(2, 500, 1)
        read(START, 2, epoch, delivery, 0, 0, 500)
        read(PCM, 2, epoch, delivery, 0, 1, 500)
        step(2, 0, 1)
        read(PCM, 2, epoch, delivery + 1, 1, 1, 0)
        step(2, final, 1)
        if final < 500:
            read(RESET, 2, epoch, delivery + 2, 2, 0, final)
            epoch += 1
            read(START, 2, epoch, delivery + 2, 0, 0, final)
            first = 0
        else:
            first = 2
        read(PCM, 2, epoch, delivery + 2, first, 1, final)
        step(2, 0, 0)
        read(END, 2, epoch, delivery + 2, first + 1, 0, final)
        delivery += 3
    revoke()
    assert sock.recv(1) == b""
    assert retire()["presented"] == "6"
    sock.close()

    # Fill each per-role window, kernel and AA queue. One partial output
    # report or a fully accepted delivery cannot release a delivery credit.
    reopen(64)
    for role in (1, 2, 3):
        for n in range(window):
            step(role, 900 + n, 2048)
        step(role, 1000, 1, error="Busy")
    time.sleep(.01)
    before = stats()
    assert int(before["outstanding"]) == 3 * window and before["pressure"] == "stall"
    assert 0 < int(before["queued_bytes"]) <= int(before["peak_bytes"]) <= capacity
    assert before["acks"] == "0" and before["cancelled"] == "0"
    assert int(before["reserved_bytes"]) == capacity
    start = time.monotonic()
    stale = request(2)
    assert time.monotonic() - start < 1
    for role in (1, 2, 3):
        epoch = 8 + role
        width = 4 if role == 1 else 2
        for n in range(window):
            if not n:
                read(START, role, epoch, delivery, 0, 0, 900)
            data = bytearray()
            for offset in range(0, 2048, 64 // width):
                call("TestPump")
                data.extend(check(sock.recv(9000), PCM, role, epoch, delivery,
                                  n * 2048 + offset, 64 // width, 900 + n))
            assert data == marker(role, 900 + n, 2048 * width)
            through = (n + 1) * 2048
            report(epoch, through, through - 1)
            call("TestPump")
            assert int(stats()["acks"]) == (role - 1) * window + n
            report(epoch, through, through)
            call("TestPump")
            assert int(stats()["acks"]) == (role - 1) * window + n + 1
            delivery += 1
    assert stats()["queued_bytes"] == "0"
    revoke()
    assert int(retire()["presented"]) == 3 * window * 2048
    sock.close()

    # Revoke with a split delivery blocked in the socket. No suffix flush.
    reopen(64)
    step(1, 1000, 2048)
    sent = int(stats()["sent"])
    assert 0 < sent < 2048
    read(START, 1, 12, delivery, 0, 0, 1000)
    for offset in range(0, sent, 16):
        check(sock.recv(9000), PCM, 1, 12, delivery, offset, 16, 1000)
    report(12, sent, 5)
    revoke()
    read(END, 1, 12, delivery, sent, 0, 1000)
    assert sock.recv(1) == b""
    report(12, sent, 5, sent - 5)
    result = retire("cancelled")
    assert result["epoch.12.output_cancel"] == f"5-{sent}"
    assert result["epoch.12.aa_cancel"] == f"{sent}-2048"
    assert result["discarded"] == "2043" and result["unknown"] == "0"
    sock.close()

    reopen(64)
    call("TestBeginDecode", "utut", 2, 2000, 777, 0)
    assert stats()["queued_bytes"] == "1554" and stats()["decoding_bytes"] == "1490"
    revoke()
    assert sock.recv(1) == b""
    time.sleep(.04)
    assert stats()["state"] == "unproven"
    call("GrantResource", "tstt", inc, "audio", 0, 0, error="StaleState")
    assert retire("cancelled")["epoch.13.aa_cancel"] == "0-777"
    sock.close()

    reopen()
    step(1, 3000, 2049, error="ProtocolFault")
    step(1, 3001, 1, error="Busy")
    fault = stats()
    assert fault["fault"] == "oversize" and fault["fault.frames"] == "2049"
    assert fault["fault.first"] == fault["sent"] == fault["submitted"] == fault["acks"] == "0"
    revoke()
    assert sock.recv(1) == b""
    retire()
    sock.close()

    # Transfer the endpoint to a separate mixer. Kill it after receipt and
    # before reporting. Even a subsequent cancellation proof cannot reclassify it.
    reopen()
    child = """
import socket, sys, time
s = socket.socket(fileno=int(sys.argv[1]))
s.settimeout(2)
assert len(s.recv(9000)) == 48
assert len(s.recv(9000)) == 48 + 400
print("received", flush=True)
time.sleep(5)
"""
    with subprocess.Popen([sys.executable, "-c", child, str(sock.fileno())],
                          pass_fds=[sock.fileno()], stdout=subprocess.PIPE) as mixer:
        sock.close()
        try:
            step(1, 4000, 100)
            assert mixer.stdout.readline() == b"received\n"
        finally:
            mixer.kill()
    assert not call("TestPump")
    assert stats()["pressure"] == "eof"
    step(1, 4001, 1, error="Busy")
    revoke()
    assert stats()["state"] == "unproven"
    call("ConfirmAudioRetired", "ttts", inc, grant, session, "drained", error="StaleState")
    lost = retire("cancelled")
    assert lost["unknown"] == "100" and lost["epoch.15.unreported"] == "0-100"
    old = grant
    reopen()
    call("ConfirmAudioRetired", "ttts", inc, old, session, "cancelled", error="StaleState")
    restarted = """
import socket, struct, sys
s = socket.socket(fileno=int(sys.argv[1]))
s.settimeout(2)
assert struct.unpack("<BBBBIIIQQQQ", s.recv(9000))[7] == 16
assert s.recv(9000)[48:] == bytes((i + 5001) % 256 for i in range(40))
s.sendall(struct.pack("<6Q", 16, 10, 10, 0, 0, 0))
"""
    with subprocess.Popen([sys.executable, "-c", restarted, str(sock.fileno())],
                          pass_fds=[sock.fileno()]) as mixer:
        step(1, 5000, 10)
        assert mixer.wait(timeout=4) == 0
    assert call("TestPump") and stats()["acks"] == "1" and stats(old) == lost
    revoke()
    assert retire()["presented"] == "10"
    sock.close()
    # A live discard or overclaim is a protocol fault and cannot buy credit.
    for epoch, invalid in ((17, (10, 9, 1)), (18, (11, 11, 0))):
        reopen()
        step(1, 6000, 10)
        sock.recv(9000)
        sock.recv(9000)
        report(epoch, *invalid)
        assert not call("TestPump")
        result = stats()
        assert result["fault"] == "invalid_report" and result["acks"] == "0"
        assert result["presented"] == result["dropped"] == "0"
        revoke()
        assert retire("cancelled")["unknown"] == "10"
        sock.close()

    # Stop before epoch metadata would exceed the grant's fixed bound.
    reopen()
    for n in range(64):
        try:
            step(1, 1000 - n, 1)
        except GLib.Error as exc:
            assert Gio.DBusError.get_remote_error(exc) == INTERFACE + ".Error.Busy"
            break
        if n:
            assert HEADER.unpack(sock.recv(9000))[1] == RESET
        assert HEADER.unpack(sock.recv(9000))[1] == START
        assert HEADER.unpack_from(sock.recv(9000))[1] == PCM
        report(19 + n, 1, 1)
    else:
        raise AssertionError("epoch reservation exhausted")
    assert n == 64 - 2 * window
    revoke()
    assert int(retire()["presented"]) == n
    sock.close()

    # No intervening status query may help the receiver drain the burst.
    # Packet 129 supplies the only evidence for the terminal suffix.
    for proof in ("cancelled", "drained"):
        reopen()
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 256 * 1024)
        step(1, 7000, 256)
        epoch = HEADER.unpack(sock.recv(9000))[7]
        assert HEADER.unpack_from(sock.recv(9000))[6] == 256
        revoke()
        assert HEADER.unpack(sock.recv(9000))[1] == END
        assert sock.recv(1) == b""
        for presented in range(1, 129):
            report(epoch, 256, presented)
        dropped = 128 if proof == "cancelled" else 0
        report(epoch, 256, 256 - dropped, dropped)
        if not dropped:
            sock.shutdown(socket.SHUT_WR)
        result = retire(proof)
        assert result["unknown"] == "0" and int(result["dropped"]) == dropped
        assert int(result["presented"]) == 256 - dropped
        if dropped:
            assert result[f"epoch.{epoch}.output_cancel"] == "128-256"
        sock.close()

    # Hangup may already be visible while both records are still queued.
    for half_close in (False, True):
        reopen()
        step(1, 8000, 256)
        epoch = HEADER.unpack(sock.recv(9000))[7]
        assert HEADER.unpack_from(sock.recv(9000))[6] == 256
        revoke()
        assert HEADER.unpack(sock.recv(9000))[1] == END
        assert sock.recv(1) == b""
        assert sock.send(b"") == 0
        report(epoch, 256, 128, 128)
        if half_close:
            sock.shutdown(socket.SHUT_WR)
        result = retire("cancelled")
        assert result.get("fault") == "invalid_report", result
        assert result["pressure"] == ("eof" if half_close else "none")
        assert result["presented"] == result["discarded"] == "128"
        assert result["unknown"] == "0" and result[f"epoch.{epoch}.output_cancel"] == "128-256"
        sock.close()

    # A malformed live report stops credit without inventing an EOF or loss.
    reopen()
    step(1, 9000, 10)
    epoch = HEADER.unpack(sock.recv(9000))[7]
    assert HEADER.unpack_from(sock.recv(9000))[6] == 10
    assert sock.send(b"") == 0
    report(epoch, 10, 10)
    assert not call("TestPump")
    result = stats()
    assert result["fault"] == "invalid_report" and result["pressure"] != "eof"
    assert result["acks"] == "0" and result["presented"] == "10"
    step(1, 9001, 1, error="Busy")
    revoke()
    assert retire()["unknown"] == "0"
    sock.close()

    assert caps["audio.experimental.timeline"] == "2"
    terms["stall_ms"] = "1000"
    reopen(version=2)
    speaker.exercise_clock(sock, step, stats, report)
    revoke()
    assert retire()["video.failures"] == "2"
    sock.close()
    reopen(version=2)
    speaker.exercise_deadlines(sock, step, stats)
    revoke()
    assert retire()["video.failures"] == "2"
    sock.close()

    # Revoke is the first drain after the due-now schedule arrives.
    # Its trailing presentation watermark must still reach the ledger.
    reopen(version=2)
    step(5, 1000, 1000000)
    step(2, 1000, 16)
    h, _ = speaker.block(sock, 2, 1000, 16)
    sock.sendall(speaker.POSITION.pack(3, 1, 1, h[11], *([0] * 9)))
    step(4, 1000, 0)
    assert stats()["video.hold_ns"] == "unknown"
    sock.sendall(speaker.POSITION.pack(1, 1, 1, h[11], 0, speaker.MS, 1, 1 + speaker.MS,
                                      0, 48, 0, speaker.MS, 0))
    report(h[7], 16, 16)
    revoke()
    result = retire()
    assert result["video.paints"] == "0", result
    assert result["presented"] == "16" and "fault" not in result
    sock.close()

    # The initial drain still checks pre-revoke watermarks as live.
    reopen(version=2)
    step(2, 1000, 16)
    h, _ = speaker.block(sock, 2, 1000, 16)
    report(h[7], 16, 0, 16)
    revoke()
    result = retire("cancelled")
    assert result["fault"] == "invalid_report" and result["unknown"] == "16"
    sock.close()

    # A 48 kHz sample spans 20 + 5/6 us. Both preannounced and
    # subsequent calibration must respect its entire half-open range.
    for preannounce in (True, False):
        reopen(version=2)
        step(5, 1000, 1000000)
        if preannounce:
            step(5, 1020, 1000100)
        step(1, 1000, 1)
        h, _ = speaker.block(sock, 1, 1000, 1)
        assert h[-1] == 20833
        assert bool(h[11]) == (not preannounce), h
        report(h[7], 1, 1)
        if not preannounce:
            step(5, 1020, 1000100, error="MalformedRequest")
            step(5, 1021, 1000100)
        revoke()
        assert retire()["presented"] == "1"
        sock.close()

    # Credit age reports pressure. A fresh schedule works whether it
    # arrives before or after the credit stalls, until its own expiry.
    for late in (False, True):
        terms["stall_ms"] = "50"
        reopen(version=2)
        step(5, 1000, 1000000)
        step(2, 1000, 16)
        h, _ = speaker.block(sock, 2, 1000, 16)
        sock.sendall(speaker.POSITION.pack(3, 1, 1, h[11], *([0] * 9)))
        start = 10 * speaker.MS
        schedule = speaker.POSITION.pack(1, 1, 1, h[11], 0, 100 * speaker.MS,
                                         1, 1 + speaker.MS, 0, 48, start, start + speaker.MS, 0)
        if not late:
            sock.sendall(schedule)
        step(4, 1000, 0)
        if not late:
            assert stats()["video.hold_ns"] == str(start)
        time.sleep(.075)
        if late:
            sock.sendall(schedule)
        step(6, 0, 0, 20 * speaker.MS)
        result = stats()
        assert result["pressure"] == "stall"
        assert result["video.paints"] == "1" and result["video.failures"] == "0", result
        assert result["video.last_paint_ns"] == result["lighting.due_ns"] == str(start)
        report(h[7], 16, 16)
        assert call("TestPump")
        assert stats()["route.1.scheduled"] == "48"
        step(6, 0, 0, 80 * speaker.MS)
        assert stats()["route.1.scheduled"] == "unknown"
        revoke()
        assert retire()["presented"] == "16"
        sock.close()
    terms["stall_ms"] = "1000"

    # A lagging role still uses the segment covering its phone timestamp.
    # Losing the mixer invalidates even a fresh, previously usable schedule.
    reopen(version=2)
    assert stats()["video.hold_ns"] == "unknown"
    step(5, 1000, 1000000)
    step(5, 3000, 1000100)
    step(4, 4000, 0)
    assert stats()["video.ppm"] == "1000100"
    step(3, 1000, 16)
    h, _ = speaker.block(sock, 3, 1000, 16)
    assert h[14] == 1000000 and h[-2:] == (1, speaker.MS)
    report(h[7], 16, 16)
    step(4, 500, 0)
    assert int(stats()["clock.epoch"]) == h[11] + 1
    assert stats()["video.epoch"] == "0"
    step(5, 500, 1000000)
    step(2, 500, 16)
    h, _ = speaker.block(sock, 2, 500, 16)
    report(h[7], 16, 16)
    sock.sendall(speaker.POSITION.pack(3, 1, 1, h[11], *([0] * 9)))
    sock.sendall(speaker.POSITION.pack(1, 1, 1, h[11], 0, speaker.MS, 1, 1 + speaker.MS,
                                      0, 48, speaker.MS, 2 * speaker.MS, 0))
    step(4, 500, 0)
    assert stats()["video.hold_ns"] == str(speaker.MS)
    sock.shutdown(socket.SHUT_WR)
    result = stats()
    assert result["pressure"] == "eof" and result["video.hold_ns"] == "unknown"
    assert result["lighting.due_ns"] == result["route.1.scheduled"] == "unknown"
    revoke()
    assert retire()["presented"] == "32"
    sock.close()

    # Fractional frame duration must telescope over split packets.
    reopen(64, version=2)
    step(5, 100, 999900)
    step(1, 100, 37)
    cursor = 1
    for frames in (16, 16, 5):
        h, _ = speaker.block(sock, 1, 100, frames)
        assert h[-2] == cursor
        cursor += h[-1]
    assert cursor == 1 + 37 * 999900 * 1000 // 48000
    step(5, 110, 1000000, error="MalformedRequest")
    # A position with no route barrier cannot mint a credit.
    sock.sendall(speaker.POSITION.pack(1, 1, 1, h[11], 0, 1, 1, 2, 0, 1, 0, 1, 0))
    report(h[7], 37, 37)
    assert not call("TestPump")
    assert stats()["fault"] == "invalid_timeline" and stats()["acks"] == "0"
    revoke()
    assert retire()["presented"] == "37"
    sock.close()
    reopen()
    stale = request(1)
    if link == "wired":
        # A successful controller confirmation alone cannot prove AA cleanup.
        call("TestFailNextSend")
        revoke()
        call("ConfirmAudioRetired", "ttts", inc, grant, session, "cancelled")
        assert stats()["state"] == "unproven" and stats()["aa_clean"] == "false"
        call("GrantResource", "tstt", inc, "audio", 0, 0, error="StaleState")
    bus.close_sync()
    assert sock.recv(1) == b""
    sock.close()
    assert call("RegisterConsumer", "s", other.get_unique_name(), peer=other) > registration
    call("ReplyAudioFocus", "tttttu", *stale, 1, peer=other, error="StaleState")
    state = call("GetResources", peer=other)
    assert int(state["barrier"]) > raised and state["audio.state"] == "unproven"
    call("ConfirmAudioRetired", "ttts", inc, grant, session, "cancelled",
         peer=other, error="StaleState")
    call("ResumeGrants", "tt", inc, int(state["barrier"]), peer=other)
    want = int(call("GetResources", peer=other)["audio.want_id"])
    call("GrantResource", "tstt", inc, "audio", want, 0, peer=other, error="StaleState")
    call("UnregisterConsumer", peer=other)


if __name__ == "__main__":
    with subprocess.Popen(sys.argv[1:3], stdout=subprocess.PIPE, text=True) as receiver:
        try:
            exercise(receiver.stdout.readline().strip(), sys.argv[2])
        finally:
            receiver.terminate()
