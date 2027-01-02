# SPDX-License-Identifier: GPL-3.0-or-later
"""Independent v3 peer. No sound server or bus."""
import contextlib
import os
import signal
import socket
import struct
import subprocess
import sys
import time

header = struct.Struct("<BBBBIHHI7QII")
position = struct.Struct("<BBBBI9Q")
schedule = struct.Struct("<BBBBI5QIIQ")


def block(kind, seq, role=1, frames=0, first=0, reason=0, stream=None, delivery=None, content=None):
    channels = 2 if role == 1 else 1
    rate = 48000 if role == 1 else 16000
    if stream is None:
        stream = role
    if delivery is None:
        delivery = 0 if kind == 3 else (seq if first else stream)
    if content is None:
        content = 0 if kind == 3 else 5000000000000 + first * 10**9 // rate
    return header.pack(
        3, kind, role, (1, 3, 0)[kind - 1], rate, channels, 16, frames,
        seq, stream, delivery, first,
        0 if kind == 3 else 4,
        content,
        0 if kind == 3 else 123456789, reason, frames * 10**9 // rate,
    ) + bytes(frames * channels * 2)


@contextlib.contextmanager
def peer(depth=60):
    aa, fd = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    with aa, fd, subprocess.Popen(
        [sys.argv[1], str(fd.fileno()), "11", "12", "13", "8192", str(depth)],
        pass_fds=[fd.fileno()], stdout=subprocess.PIPE,
    ) as proc:
        fd.close()
        aa.settimeout(3)
        try:
            assert aa.recv(128) == struct.pack("<BBHI5Q", 3, 16, 0, 8192, 1, 11, 12, 13, 0)
            yield aa, proc
        finally:
            if proc.poll() is None:
                proc.kill()


def reports(aa):
    seq = 2
    while data := aa.recv(321):
        assert data[0] == 3 and struct.unpack_from("<Q", data, 8)[0] == seq
        seq += 1
        if data[1] == 18:
            _, _, role, n, route, _, generation, epoch, at, until, reason, more, delay = schedule.unpack_from(data)
            assert len(data) == 64 + n * 32 and 0 < until - at <= 100000000
            assert route == generation == 1 and more <= 1 and delay == 0
            if n:
                assert epoch == 4 and reason == 0
                yield role, "schedule", (struct.unpack_from("<4Q", data, 64), more, at)
            else:
                assert epoch == 0 and reason in (1, 2)
        else:
            assert data[1] == 17
            _, _, role, flags, _, _, stream, received, played, cancelled, _, _, _, lost = position.unpack(data)
            assert not cancelled and not lost and played <= received
            yield role, "final" if flags & 2 else "position", (received, played)


with peer() as (aa, proc):
    aa.send(block(1, 1))
    began = time.monotonic_ns()
    aa.send(block(2, 2, frames=1))
    events = reports(aa)
    saw_schedule = False
    for role, kind, data in events:
        if kind == "schedule":
            (start, end, when, finish), more, _ = data
            assert start == 5000000000000 and end - start == finish - when == 20833 and more == 0
            assert began + 60000000 <= when < began + 500000000
            saw_schedule = True
        elif data == (1, 1):
            assert saw_schedule
            break
    aa.send(block(3, 3, first=1, reason=1))
    aa.shutdown(socket.SHUT_WR)
    assert (1, "final", (1, 1)) in list(events)
    assert proc.wait(2) == 0

with peer(300) as (aa, proc):
    aa.send(block(1, 1))
    aa.send(block(2, 2, frames=2048))
    aa.send(block(1, 3, role=2))
    aa.send(block(2, 4, role=2, frames=512))
    aa.send(block(3, 5, role=2, first=512, reason=1))
    events = reports(aa)
    for role, kind, data in events:
        if kind == "final":
            assert role == 2 and data == (512, 512)
            break
    aa.shutdown(socket.SHUT_WR)
    assert (1, "final", (2048, 2048)) in list(events)
    assert proc.wait(2) == 0

# Bug 6: a second stream of the same epoch waiting for its depth must set more=1.
with peer(300) as (aa, proc):
    aa.send(block(1, 1, stream=1, delivery=1))
    aa.send(block(2, 2, frames=2048, stream=1, delivery=1))
    aa.send(block(3, 3, first=2048, reason=1, stream=1))
    next_content = 5000000000000 + 2048 * 10**9 // 48000
    aa.send(block(1, 4, stream=2, delivery=2, content=next_content))
    aa.send(block(2, 5, frames=512, stream=2, delivery=2, content=next_content))
    events = reports(aa)
    saw_more = False
    for role, kind, data in events:
        if kind == "schedule":
            _, more, _ = data
            if more == 1:
                saw_more = True
                break
        elif kind == "final":
            break
    assert saw_more
    aa.shutdown(socket.SHUT_WR)
    list(events)
    assert proc.wait(2) == 0

# Cross-role reuse of an unsettled stream id after the first role moved on must fault.
with peer(300) as (aa, proc):
    aa.send(block(1, 1, role=1, stream=1, delivery=1))
    aa.send(block(2, 2, role=1, frames=2048, stream=1, delivery=1))
    aa.send(block(3, 3, role=1, first=2048, reason=1, stream=1))
    next_content = 5000000000000 + 2048 * 10**9 // 48000
    aa.send(block(1, 4, role=1, stream=2, delivery=2, content=next_content))
    aa.send(block(1, 5, role=2, stream=1, delivery=3))
    assert proc.wait(2) == 1

# Consumer 30 ms SCHEDULE refresh during steady playback with no new blocks.
with peer(0) as (aa, proc):
    aa.send(block(1, 1, stream=1, delivery=1))
    aa.send(block(2, 2, frames=2048, stream=1, delivery=1))
    c2 = 5000000000000 + 2048 * 10**9 // 48000
    aa.send(block(2, 3, frames=2048, first=2048, stream=1, delivery=2, content=c2))
    c3 = c2 + 2048 * 10**9 // 48000
    aa.send(block(2, 4, frames=2048, first=4096, stream=1, delivery=3, content=c3))
    c4 = c3 + 2048 * 10**9 // 48000
    aa.send(block(2, 5, frames=2048, first=6144, stream=1, delivery=4, content=c4))
    samples = []
    events = reports(aa)
    for role, kind, data in events:
        if kind == "schedule":
            _, _, at = data
            samples.append(at)
            if len(samples) >= 6:
                break
    assert len(samples) >= 6
    gaps = [b - a for a, b in zip(samples, samples[1:])]
    # At least one steady refresh (not just initial dirty sends), all within 30 ms.
    assert max(gaps) <= 30_000_000, f"SCHEDULE refresh gaps exceeded 30 ms: {gaps}"
    assert any(gap >= 20_000_000 for gap in gaps), f"expected ~25 ms refresh gap, got: {gaps}"
    aa.shutdown(socket.SHUT_WR)
    list(events)
    assert proc.wait(2) == 0

for bad in [block(1, 2), block(2, 1, frames=1), block(1, 1)[:-1], block(2, 1, frames=2048) + b"!"]:
    with peer() as (aa, proc):
        aa.send(bad)
        assert proc.wait(2) == 1

# Fill the reverse socket without reading. AA must still be able to deliver
# a fault, and the consumer must notice it while replies are backlogged.
with peer(0) as (aa, proc):
    aa.send(block(1, 1))
    for index in range(700):
        aa.send(block(2, index + 2, frames=3, first=3 * index))
        if index % 2 == 0:
            time.sleep(0.0005)
    assert proc.poll() is None
    aa.send(block(2, 703, frames=3, first=2100))
    assert proc.wait(2) == 1

# AA's process died with reports unread. Linux reports ECONNRESET once, and the
# records behind it still have to be read and played out.
with peer(0) as (aa, proc):
    aa.send(block(1, 1))
    aa.send(block(2, 2, frames=2048))
    assert aa.recv(321)  # it is playing, and more reports follow unread
    os.kill(proc.pid, signal.SIGSTOP)
    for index in range(10):  # about what its socket holds
        aa.send(block(2, index + 3, frames=480, first=2048 + 480 * index, delivery=index + 2))
    aa.close()
    os.kill(proc.pid, signal.SIGCONT)
    began = time.monotonic()
    assert proc.wait(4) == 0
    assert time.monotonic() - began > .09  # 100 ms of sound were behind the reset
