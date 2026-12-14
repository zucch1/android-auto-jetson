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

    def call(method, signature="", *values, peer=bus, error=None):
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
            assert version == 1 and maximum == min(values[-1], 8192) // 4 * 4
            sock = socket.socket(fileno=fds.get(handle))
            assert sock.type == socket.SOCK_SEQPACKET
            sock.settimeout(2)
            return sock
        return result.unpack()[0] if result.n_children() else None

    caps = call("GetExtendedCapabilities")
    assert caps["resources.mode"] == "managed" and caps["resources.audio"] == "true"
    assert caps["audio.experimental.pcm"] == "1"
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
    grant = call("GrantResource", "tstt", inc, "audio", 0, 0)
    args = inc, grant, session
    call("OpenAudio", "tttuu", *args, 1, 64, peer=other, error="PeerUnauthorized")
    call("OpenAudio", "tttuu", inc, grant, session + 1, 1, 64, error="StaleState")
    for version, block in ((2, 64), (1, 63)):
        call("OpenAudio", "tttuu", *args, version, block, error="MalformedRequest")
    sock = call("OpenAudio", "tttuu", *args, 1, 67)
    active = call("GetResources")
    call("ResumeGrants", "tt", inc, barrier)
    assert call("GetResources") == active
    call("OpenAudio", "tttuu", *args, 1, 64, error="StaleState")

    def step(role, timestamp, frames, gap=0, **kwargs):
        call("TestStep", "utut", role, timestamp, frames, gap, **kwargs)

    def read(*expected):
        return check(sock.recv(9000), *expected)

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
    replacement = call("GrantResource", "tstt", inc, "audio", 0, grant)
    read(END, 1, 3, 3, 4, 0, 0)
    read(END, 2, 2, 2, 1, 0, 200)
    assert sock.recv(1) == b""
    sock.close()
    call("ReplyAudioFocus", "tttttu", *stale, 1, error="StaleState")
    call("OpenAudio", "tttuu", *args, 1, 64, error="StaleState")
    call("RevokeResource", "tst", inc, "audio", grant, error="StaleState")
    status = call("GetGrant", "tst", inc, "audio", grant)
    assert status["state"] == "released" and status["sent"] == status["submitted"] == "44"
    assert status["cancelled"] == status["unsent_records"] == "0"

    grant = replacement
    sock = call("OpenAudio", "tttuu", inc, grant, session, 1, 9999)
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

    # Force EAGAIN twice. First recover all frames, then explicitly cancel.
    for recover in (True, False):
        base = count
        for _ in range(256):
            step(1, timestamp + count - base + 1, 2048)
            count += 1
            if not call("TestPump"):
                break
        else:
            raise AssertionError("socket did not exert backpressure")
        step(1, timestamp, 2048, error="Busy")
        # Free a slot even on the revoke path. END must fit, but the
        # blocked delivery must never become part of its watermark.
        while i + 1 < (count if recover else base + 1):
            i += 1
            source = timestamp + i - base + 1
            assert read(PCM, 1, 5, 5 + i, i * 2048, 2048, source) == marker(1, source, 8192)
            if recover:
                call("TestPump")
        timestamp += count - base
    stale = request(2)
    call("RevokeResource", "tst", inc, "audio", grant)
    call("ReplyAudioFocus", "tttttu", *stale, 1, error="StaleState")
    status = call("GetGrant", "tst", inc, "audio", grant)
    assert int(status["submitted"]) == count * 2048
    assert int(status["cancelled"]) == 2048 and int(status["unsent_records"]) == 1
    assert int(status["sent"]) + 2048 == count * 2048
    while i + 1 < count - 1:
        i += 1
        source = timestamp - (count - 1 - i)
        assert read(PCM, 1, 5, 5 + i, i * 2048, 2048, source) == marker(1, source, 8192)
    read(END, 1, 5, 5 + i, (i + 1) * 2048, 0, timestamp - 1)
    assert sock.recv(1) == b""

    def cancelled(summary, role, epoch, delivery, first, frames):
        assert int(summary["cancelled"]) == frames
        assert int(summary["cancelled.role"]) == role
        assert int(summary["cancelled.epoch"]) == epoch
        assert int(summary["cancelled.delivery"]) == delivery
        assert int(summary["cancelled.first"]) == first
        assert int(summary["submitted"]) == int(summary["sent"]) + frames

    cancelled(status, 1, 5, 5 + count - 1, (count - 1) * 2048, 2048)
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
    grant = call("GrantResource", "tstt", inc, "audio", 0, grant)
    assert sock.recv(1) == b""
    sock.close()
    sock = call("OpenAudio", "tttuu", inc, grant, session, 1, 64)

    # Fill with identical 64-byte blocks, then free exactly as many
    # slots as needed for the pending block and a chosen PCM prefix.
    for prefix in (0, 1):
        epoch_id = 9 + 2 * prefix
        step(1, 700, 16)
        read(START, 1, epoch_id, delivery, 0, 0, 700)
        read(PCM, 1, epoch_id, delivery, 0, 16, 700)
        for n in range(1, 4097):
            step(1, 700, 16)
            if not call("TestPump"):
                break
        else:
            raise AssertionError("socket did not exert backpressure")

        def media_block(index):
            assert read(PCM, 1, epoch_id, delivery + index, index * 16, 16, 700) == marker(1, 700, 64)

        for index in range(1, 2 + prefix):
            media_block(index)
        assert call("TestPump")
        # No room for guidance START, or room for only half a media delivery.
        step(1 if prefix else 2, 800, 32)
        assert not call("TestPump")
        for index in range(2 + prefix, n + 1):
            media_block(index)
        delivery += n + 1
        if prefix:
            assert read(PCM, 1, epoch_id, delivery, (n + 1) * 16, 16, 800) == marker(1, 800, 64)
        call("RevokeResource", "tst", inc, "audio", grant)
        first = (n + 1 + prefix) * 16
        read(END, 1, epoch_id, delivery - 1 + prefix, first, 0, 800 if prefix else 700)
        assert sock.recv(1) == b""
        sock.close()
        status = call("GetGrant", "tst", inc, "audio", grant)
        assert int(status["sent"]) == first
        if prefix:
            cancelled(status, 1, epoch_id, delivery, first, 16)
        else:
            cancelled(status, 2, epoch_id + 1, delivery, 0, 32)
        delivery += 1
        want = int(call("GetResources")["audio.want_id"])
        grant = call("GrantResource", "tstt", inc, "audio", want, 0)
        sock = call("OpenAudio", "tttuu", inc, grant, session, 1, 64)
    stale = request(1)
    bus.close_sync()
    assert sock.recv(1) == b""
    sock.close()
    assert call("RegisterConsumer", "s", other.get_unique_name(), peer=other) > registration
    call("ReplyAudioFocus", "tttttu", *stale, 1, peer=other, error="StaleState")
    assert int(call("GetResources", peer=other)["barrier"]) > raised
    call("UnregisterConsumer", peer=other)


if __name__ == "__main__":
    with subprocess.Popen(sys.argv[1:], stdout=subprocess.PIPE, text=True) as receiver:
        try:
            exercise(receiver.stdout.readline().strip(), sys.argv[2])
        finally:
            receiver.terminate()
