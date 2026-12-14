# SPDX-License-Identifier: GPL-3.0-or-later
"""Manual output device on the private replay endpoint."""
import struct

MS = 1_000_000
HEADER = struct.Struct("<BBBBIII10Q")
POSITION = struct.Struct("<13Q")


def block(sock, role, timestamp, frames):
    packet = sock.recv(9000)
    if HEADER.unpack_from(packet)[1] == 1:
        packet = sock.recv(9000)
    fields = HEADER.unpack_from(packet)
    assert fields[:3] == (2, 2, role)
    assert fields[6] == frames and fields[10] == timestamp
    assert len(packet) == HEADER.size + frames * fields[5] * 2
    return fields, packet[HEADER.size:]


def mix(inputs, output_frames):
    """One simultaneous mix interval. Resample mono/stereo into the left bus."""
    output = [0] * output_frames
    for header, samples in inputs:
        assert header[-2:] == inputs[0][0][-2:]
        for i in range(output_frames):
            index = i * header[6] // output_frames
            output[i] += struct.unpack_from("<h", samples, index * header[5] * 2)[0]
    return [max(-32768, min(32767, sample)) for sample in output]


def exercise_clock(sock, step, stats, report):
    def video(us, gap=0):
        step(4, us, 0, gap)
        return stats()

    def tick(ms):
        step(6, 0, 0, ms * MS)

    def audio(role, us, count):
        step(role, us, count)
        return block(sock, role, us, count)

    def complete(header):
        end = header[9] + header[6]
        report(header[7], end, end)

    # A nonzero source timestamp on its own is insufficient.
    warm, _ = audio(1, 100, 48)
    assert warm[11:] == (0, 0, 0, 0, 0, MS)
    complete(warm)
    assert video(100)["video.epoch"] == "0"
    step(1, 0, 0)
    assert HEADER.unpack(sock.recv(9000))[1] == 4
    step(5, 1000, 1000000)
    tick(50)
    guidance = audio(2, 1000, 160)
    header = guidance[0]
    epoch = header[11]
    assert epoch and header[12:] == (1000, 1, 1000000, 1, 10 * MS)

    def switch(route, generation):
        sock.sendall(POSITION.pack(3, route, generation, epoch, *([0] * 9)))

    def position(kind, route, generation, sampled, start, frames=480, offset=0,
                 duration=10 * MS, delay=5 * MS, mapping=header):
        first, span = mapping[-2:]
        sock.sendall(POSITION.pack(kind, route, generation, epoch, sampled, sampled + 100 * MS,
                                   first, first + span, offset, offset + frames,
                                   start, start + duration, delay))

    # Guidance alone, two independent output clocks. Neither schedule
    # nor observation supplies a presentation watermark.
    switch(1, 1)
    position(1, 1, 1, 50 * MS, 110 * MS, len(mix([guidance], 480)))
    position(1, 2, 1, 50 * MS, 155 * MS, 441)
    step(7, 2000001, 0)
    assert stats()["lighting.due_ns"] == str(117 * MS)
    step(7, 0, 0)
    result = video(6000)
    assert result["video.content_ns"] == str(5 * MS + 1)
    assert result["lighting.due_ns"] == str(120 * MS)
    assert result["video.hold_ns"] == str(70 * MS)
    assert result["route.2.scheduled"] == "441"
    assert result["outstanding"] == "1"
    tick(80)
    position(2, 1, 1, 128 * MS, 112 * MS)
    result = stats()
    assert result["video.paints"] == "1" and result["video.last_paint_ns"] == str(120 * MS)
    assert result["route.1.observed"] == "480" and result["route.2.observed"] == "unknown"
    assert result["lighting.due_ns"] == str(120 * MS)
    assert result["outstanding"] == "1"
    complete(header)
    tick(20)
    assert stats()["video.hold_ns"] == "unknown"
    assert stats()["route.1.observed"] == "480"
    position(2, 2, 1, 40 * MS, 10 * MS)
    assert stats()["route.2.observed"] == "unknown"
    assert video(11000)["video.hold_ns"] == "unknown"

    # The new segment starts at the old endpoint. All three roles mix
    # into one route interval with a drifting 48 kHz output clock.
    step(5, 11000, 1001000)
    inputs = [audio(role, 11000, 480 if role == 1 else 160) for role in (1, 2, 3)]
    for h, _ in inputs:
        assert h[11:] == (epoch, 11000, 10 * MS + 1, 1001000, 10 * MS + 1, 10010000)
    mixed = mix(inputs, 481)
    assert len(mixed) == 481 and any(mixed)
    switch(2, 2)
    position(1, 1, 1, 150 * MS, 200 * MS, offset=480)
    assert stats()["video.hold_ns"] == stats()["route.1.observed"] == "unknown"
    position(1, 2, 2, 150 * MS, 200 * MS, len(mixed), duration=10020000, mapping=inputs[0][0])
    result = video(16000)
    assert result["video.epoch"] == str(epoch) and result["video.ppm"] == "1001000"
    assert result["video.content_ns"] == str(15005001)
    assert result["video.hold_ns"] == str(60010000)
    assert result["lighting.due_ns"] == str(210010000)
    for h, _ in inputs:
        complete(h)

    # Suspend, restart and an old generation arriving after the restart.
    switch(0, 3)
    assert stats()["video.hold_ns"] == "unknown"
    switch(1, 4)
    position(1, 2, 2, 150 * MS, 200 * MS)
    assert stats()["video.hold_ns"] == "unknown"
    mapping = inputs[0][0]
    position(1, 1, 4, 150 * MS, 840 * MS, mapping=mapping)
    assert video(16000)["video.hold_ns"] == str(700 * MS)
    assert stats()["video.failures"] == "0"
    switch(1, 5)
    position(1, 1, 5, 150 * MS, 900 * MS, mapping=mapping)
    assert stats()["video.hold_ns"] == str(700 * MS)
    assert stats()["lighting.due_ns"] == str(910 * MS)
    assert stats()["video.failures"] == "1"
    tick(100)
    assert stats()["video.hold_ns"] == "unknown"
    assert stats()["video.paints"] == "1"
    switch(1, 6)
    position(1, 1, 6, 250 * MS, 300 * MS, mapping=mapping)
    assert video(16000)["video.hold_ns"] == str(60 * MS)
    assert stats()["video.failures"] == "1"

    # Keep refreshing one schedule beyond the cap. The fake display
    # paints at the cap exactly once. Lighting keeps the true speaker time.
    switch(2, 7)
    position(1, 2, 7, 250 * MS, 1000 * MS, mapping=mapping)
    for n in range(1, 10):
        tick(75)
        position(1, 2, 7, (250 + 75 * n) * MS, 1000 * MS, mapping=mapping)
        assert stats()["video.hold_ns"] == str((700 - 75 * n) * MS)
    tick(30)
    result = stats()
    assert result["video.last_paint_ns"] == str(950 * MS)
    assert result["video.paints"] == result["video.failures"] == "2"
    assert result["lighting.due_ns"] == str(1010 * MS)
    switch(1, 8)
    position(1, 1, 8, 955 * MS, 970 * MS, mapping=mapping)
    assert video(16000)["video.hold_ns"] == str(25 * MS)
    tick(25)
    assert stats()["video.last_paint_ns"] == str(980 * MS)

    # A reset in one role invalidates all roles and video. A stale
    # schedule from the old content epoch cannot re-anchor the clock.
    reset, _ = audio_after_reset(sock, step)
    assert reset[11] == 0 and reset[-1] == MS
    complete(reset)
    position(1, 1, 9, 980 * MS, 1000 * MS, mapping=mapping)
    result = video(500)
    assert result["video.hold_ns"] == "unknown" and result["video.epoch"] == "0"
    step(5, 500, 1000000)
    step(2, 500, 16)
    assert HEADER.unpack(sock.recv(9000))[1] == 3
    new, _ = block(sock, 2, 500, 16)
    assert new[11] == epoch + 1 and new[-2:] == (1, MS)
    assert video(500)["video.epoch"] == str(epoch + 1)
    complete(new)


def audio_after_reset(sock, step):
    step(3, 500, 16)
    assert HEADER.unpack(sock.recv(9000))[1] == 3
    return block(sock, 3, 500, 16)


def replay(sock, step, stats, report, gaps, marker, adaptive):
    """Run one dispatch trace against a simulated 48 kHz device.

    Waiting for a credit delays delivery, never the next recorded arrival.
    Model a continuous device counter with one position per rendered PCM
    frame. The adaptive consumer slews output length by at most 1%.
    """
    from collections import deque

    pending = deque()
    now = arrival = through = end_time = underruns = waits = 0
    delay = 5 * MS
    peak = peak_wait = 0
    target = 120 * MS
    recent = deque(maxlen=64)

    def retire():
        while pending and pending[0][0] <= now:
            _, epoch, accepted, observation = pending.popleft()
            report(epoch, submitted, accepted)
            # At a stall, publish the original sample time, never now.
            sock.sendall(observation)

    for i, gap in enumerate(gaps):
        arrival += gap
        ready = max(arrival, now)
        if len(pending) == 4 and pending[0][0] > ready:
            ready = pending[0][0]
            waits += 1
        peak_wait = max(peak_wait, ready - arrival)
        if ready > now:
            step(6, 0, 0, ready - now)
            now = ready
        retire()
        us = 1 + i * 2048 * 1000000 // 48000
        step(1, us, 2048)
        h, data = block(sock, 1, us, 2048)
        assert data == marker(1, us, 8192)
        assert h[9] == i * 2048 and h[12:] == (1, 1, 1000000, 1 + (us - 1) * 1000, 42666666)
        submitted = h[9] + h[6]
        if not i:
            sock.sendall(POSITION.pack(3, 1, 1, h[11], *([0] * 9)))
            end_time = now + target
        recent.append(gap)
        if adaptive:
            target = min(180 * MS, max(120 * MS, max(recent)))
        if end_time < now:
            underruns += 1
            end_time = now
        depth = end_time - now
        frames = 2048
        if adaptive:
            # Include time spent waiting for a credit. Looking only at
            # device depth would stretch forever at a full four-slot window.
            queued = depth + now - arrival
            frames += max(-20, min(20, (target - queued) // MS))
        # Use differences of cumulative positions to avoid rounding drift.
        stop = end_time + (through + frames) * 10**9 // 48000 - through * 10**9 // 48000
        span = (h[-2], h[-2] + h[-1], through, through + frames, end_time, stop, delay)
        sock.sendall(POSITION.pack(1, 1, 1, h[11], now, now + 100 * MS, *span))
        due = stop + delay
        observation = POSITION.pack(2, 1, 1, h[11], due, due + 100 * MS, *span)
        pending.append((due, h[7], submitted, observation))
        through += frames
        peak = max(peak, depth + delay)
        if i % 256 == 0 or gap > 180 * MS:
            step(4, us, 0)
            result = stats()
            assert int(result["video.hold_ns"]) == depth + delay
            assert int(result["lighting.due_ns"]) == end_time + delay
            assert int(result["route.1.scheduled"]) == through
        end_time = stop

    step(6, 0, 0, pending[-1][0] - now)
    now = pending[-1][0]
    retire()
    result = stats()
    assert result["video.failures"] == "0" and int(result["presented"]) == submitted
    assert int(result["route.1.observed"]) == through
    return underruns, waits, peak, peak_wait, through
