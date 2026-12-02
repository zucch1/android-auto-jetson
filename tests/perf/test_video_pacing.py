#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_video_pacing.py
"""aa_video_pacing: presentation judged against the receiver's slots (#85 PR 7, §12)."""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
import aa_video_pacing as pacing  # noqa: E402

MS = 1_000_000
REFRESH = 16_666_667
T0 = 10_000 * MS


def release(stamp: int, slot: int, epoch: int = 1, arrived: int | None = None) -> dict:
    return {"event": "video_release", "timestamp_ns": stamp, "slot_ns": slot,
            "arrived_ns": slot if arrived is None else arrived, "released_ns": slot, "stream_epoch": epoch}


class Presenter:
    """The display's one-slot mailbox and its records (PresentationPacing), on a vsync."""

    def __init__(self, refresh: int | None = REFRESH, phase: int = 0) -> None:
        self.refresh, self.phase = refresh, phase
        self.records: list[dict] = []
        self.pending: dict | None = None
        self.owed_since = 0
        self.last_pass: int | None = None
        self.frame = 0

    def offer(self, stamp: int, at: int) -> None:
        self.frame += 1
        if self.pending is not None:
            self.records.append({"event": "video_superseded", "frame": self.pending["frame"],
                                 "timestamp_ns": self.pending["stamp"], "generation": 1,
                                 "offered_ns": self.pending["at"], "lost_ns": at, "by_frame": self.frame,
                                 "by_timestamp_ns": stamp, "owed_since_ns": self.owed_since,
                                 "last_pass_ns": self.last_pass, "refresh_ns": self.refresh})
        else:
            self.owed_since = at
        self.pending = {"frame": self.frame, "stamp": stamp, "at": at}

    def draw(self, at: int) -> None:
        if self.pending is None:
            return
        self.records.append({"event": "video_presented", "frame": self.pending["frame"],
                             "scheduled_ns": self.pending["stamp"], "completed_ns": at})
        self.pending = None
        self.last_pass = at

    def play(self, offers: list[tuple[int, int]], stall: tuple[int, int] | None = None) -> list[dict]:
        period = self.refresh or REFRESH
        vsync = offers[0][1] - offers[0][1] % period + self.phase
        end = offers[-1][1] + 100 * MS
        index = 0
        while index < len(offers) or vsync <= end:
            if index < len(offers) and (vsync > end or offers[index][1] <= vsync):
                self.offer(*offers[index])
                index += 1
                continue
            if stall is None or not stall[0] <= vsync < stall[1]:
                self.draw(vsync)
            vsync += period
        self.records.append({"event": "video_pacing", "generation": 1, "refresh_ns": self.refresh,
                             "records_dropped": 0})
        return self.records


def steady(start: int, step: int, frames: int, offset: int, hold: int = 120 * MS) -> tuple[list[dict], list[tuple[int, int]]]:
    """Frames whose slots are stamp + hold, offered `offset` after the slot."""
    receiver, offers = [], []
    for i in range(frames):
        stamp = start + i * step
        receiver.append(release(stamp, stamp + hold))
        offers.append((stamp, stamp + hold + offset))
    return receiver, offers


class Lateness(unittest.TestCase):
    def test_on_time_feed(self):
        receiver, offers = steady(T0, 33_333_333, 300, 5 * MS)
        report = pacing.analyze(receiver, Presenter(phase=7 * MS).play(offers))
        self.assertEqual(report["presented"], 300)
        self.assertEqual(report["presented_joined"], 300)
        self.assertEqual(report["late"], 0)
        self.assertEqual(report["lost"], 0)
        self.assertLess(report["spacing_error_ms"]["p99"], 17)

    def test_slow_drain_stays_late(self):
        # Sol's case: a backlog draining 0.2 ms a frame from 100 ms late is
        # reported as about 100-94 ms late for its whole length, never rebased.
        receiver, offers = steady(T0, 33_333_333, 32, 0)
        offers = [(stamp, at + 100 * MS - i * MS // 5) for i, (stamp, at) in enumerate(offers)]
        report = pacing.analyze(receiver, Presenter(phase=3 * MS).play(offers))
        self.assertEqual(report["late"], 32)
        self.assertGreater(report["lateness_ms"]["p50"], 93.0)
        lateness = [e["completed_ns"] - (e["scheduled_ns"] + 120 * MS)
                    for e in Presenter(phase=3 * MS).play(offers) if e["event"] == "video_presented"]
        self.assertGreater(min(lateness), 93 * MS)

    def test_decoder_delay_and_longer_hold_are_told_apart(self):
        # The same paint times: once because decode got 40 ms slower (late),
        # once because the receiver's hold rose by 40 ms (on time).
        receiver, offers = steady(T0, 33_333_333, 90, 45 * MS, hold=120 * MS)
        slow = pacing.analyze(receiver, Presenter(phase=7 * MS).play(offers))
        receiver_hold, offers_hold = steady(T0, 33_333_333, 90, 5 * MS, hold=160 * MS)
        held = pacing.analyze(receiver_hold, Presenter(phase=7 * MS).play(offers_hold))
        self.assertEqual(slow["late"], 90)
        self.assertEqual(held["late"], 0)

    def test_late_burst_after_a_drought(self):
        receiver, offers = steady(T0, REFRESH, 120, 5 * MS)
        released = offers[60][1] + 600 * MS
        offers = offers[:60] + [(stamp, max(at, released + (i * 2 * MS))) for i, (stamp, at) in enumerate(offers[60:])]
        report = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        self.assertGreater(report["causes"]["late"], 10)
        self.assertEqual(report["causes"]["phase_collision"], 0)
        self.assertEqual(report["causes"]["presenter_stall"], 0)
        self.assertGreater(report["lateness_ms"]["max"], 500)

    def test_clock_discontinuity_and_new_stream(self):
        # A new receiver stream whose timestamps restart lower: every frame
        # still joins on its own slot; nothing is late.
        receiver, offers = steady(T0, 33_333_333, 60, 5 * MS)
        later = offers[-1][1] + 200 * MS
        second = [release(T0 - 5_000 * MS + i * 33_333_333, later + i * 33_333_333, epoch=2) for i in range(60)]
        offers += [(r["timestamp_ns"], r["slot_ns"] + 5 * MS) for r in second]
        report = pacing.analyze(receiver + second, Presenter(phase=9 * MS).play(offers))
        self.assertEqual(report["presented_joined"], 120)
        self.assertEqual(report["late"], 0)


class Causes(unittest.TestCase):
    def lost(self, **overrides) -> dict:
        record = {"event": "video_superseded", "frame": 1, "timestamp_ns": 100, "generation": 1,
                  "offered_ns": T0 + 2 * MS, "lost_ns": T0 + 12 * MS, "by_frame": 2, "by_timestamp_ns": 200,
                  "owed_since_ns": T0 + 2 * MS, "last_pass_ns": T0 - 14 * MS, "refresh_ns": REFRESH}
        record.update(overrides)
        return record

    def slots(self, a: int = T0, b: int = T0 + REFRESH, epoch_b: int = 1) -> dict:
        return pacing.slots_by_timestamp([release(100, a), release(200, b, epoch=epoch_b)])[0]

    def test_each_cause(self):
        self.assertEqual(pacing.classify(self.lost(), self.slots()), "phase_collision")
        self.assertEqual(pacing.classify(self.lost(), self.slots(b=T0 + 3 * MS)), "source_burst")
        self.assertEqual(pacing.classify(self.lost(offered_ns=T0 + 20 * MS, owed_since_ns=T0 + 20 * MS,
                                                   lost_ns=T0 + 25 * MS), self.slots()), "late")
        self.assertEqual(pacing.classify(self.lost(lost_ns=T0 + 30 * MS), self.slots()), "presenter_stall")
        self.assertEqual(pacing.classify(self.lost(), self.slots(epoch_b=2)), "stream_change")
        self.assertEqual(pacing.classify(self.lost(event="video_stream_discarded"), self.slots()), "stream_end")
        self.assertEqual(pacing.classify(self.lost(timestamp_ns=999), self.slots()), "unjoined")
        self.assertEqual(pacing.classify(self.lost(by_timestamp_ns=999), self.slots()), "unjoined")

    def test_phase_needs_a_known_refresh_and_pass(self):
        self.assertEqual(pacing.classify(self.lost(refresh_ns=None), self.slots()), "indeterminate")
        self.assertEqual(pacing.classify(self.lost(last_pass_ns=None), self.slots()), "indeterminate")

    def test_duplicate_timestamps_are_not_joined(self):
        slots, ambiguous = pacing.slots_by_timestamp([release(100, T0), release(100, T0 + MS)])
        self.assertEqual(slots, {})
        self.assertEqual(ambiguous, 1)

    def test_presenter_stall_in_a_played_feed(self):
        receiver, offers = steady(T0, REFRESH, 120, 2 * MS)
        start = offers[40][1] + 1
        report = pacing.analyze(receiver, Presenter(phase=REFRESH // 2).play(offers, (start, start + 100 * MS)))
        self.assertGreaterEqual(report["causes"]["presenter_stall"], 4)


# ---- Schedule replay: the A26 Wi-Fi capture (#256's fixture).

def capture() -> list[tuple[int, int, int]]:
    text = (ROOT / "tests/wireless_e2e/a26_wifi_pts.inc").read_text()
    return [tuple(int(v) for v in m) for m in re.findall(r"\{(-?\d+),(-?\d+),(-?\d+)\}", text)]


def replay(phone_pacing: bool, hold: int = 200 * MS) -> tuple[list[dict], list[tuple[int, int]], list[int]]:
    """Receiver release, simplified: phone time + the least (arrival - phone time) of the
    last 4 s (no slew, no restarts), stamps strictly increasing; slot = stamp + hold;
    released at the slot, never before arrival, never over the 400 ms cap, in order;
    decoded 6 ms later, one at a time."""
    receiver, offers, phone_times = [], [], []
    arrival, phone = T0, 1_000_000_000
    window: list[tuple[int, int]] = []
    last_stamp = last_release = last_offer = 0
    for role, phone_step_us, arrival_step_us in capture():
        arrival += arrival_step_us * 1000
        phone += phone_step_us * 1000
        if role != 0:
            continue
        window = [(at, d) for at, d in window if arrival - at < 4_000 * MS] + [(arrival, arrival - phone)]
        stamp = phone + min(d for _, d in window) if phone_pacing else arrival
        stamp = max(stamp, last_stamp + 1)
        last_stamp = stamp
        slot = stamp + hold
        last_release = max(last_release, min(arrival + 400 * MS, max(arrival, slot)))
        last_offer = max(last_release + 6 * MS, last_offer + 2 * MS)
        receiver.append(release(stamp, slot, arrived=arrival))
        offers.append((stamp, last_offer))
        phone_times.append(phone)
    return receiver, offers, phone_times


class Replay(unittest.TestCase):
    def test_phone_pacing_is_smooth_and_arrival_pacing_bunches(self):
        receiver, offers, _ = replay(True)
        phone = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        receiver, offers, _ = replay(False)
        arrival = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        for report in (phone, arrival):
            self.assertEqual(report["presented"] + report["lost"], len(offers))
            self.assertEqual(report["presented_unjoined"], 0)
            self.assertEqual(report["causes"]["presenter_stall"], 0)
            self.assertEqual(report["causes"]["unjoined"], 0)
        # Arrival stamps put the bunches into the schedule itself.
        self.assertGreater(arrival["causes"]["source_burst"], 250)
        self.assertLessEqual(phone["lost"], 10)
        self.assertEqual(phone["causes"]["source_burst"], 0)
        # Smoothness against the receiver's schedule.
        self.assertLessEqual(phone["spacing_error_ms"]["p99"], 17.0)


class Cli(unittest.TestCase):
    def test_files(self):
        receiver, offers = steady(T0, 33_333_333, 30, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        display.append({"event": "telemetry_droppable_dropped", "dropped": 3})
        with tempfile.TemporaryDirectory() as tmp:
            r, d = Path(tmp) / "r.jsonl", Path(tmp) / "d.jsonl"
            r.write_text("".join(json.dumps(e) + "\n" for e in receiver) + "not json\n")
            d.write_text("".join(json.dumps(e) + "\n" for e in display))
            out = subprocess.run([sys.executable, "-B", str(ROOT / "tools/perf/aa_video_pacing.py"),
                                  "--receiver", str(r), "--display", str(d)],
                                 check=True, capture_output=True, text=True).stdout
        report = json.loads(out)
        self.assertEqual(report["presented_joined"], 30)
        self.assertEqual(report["late"], 0)
        self.assertEqual(report["display_records_dropped"], 3)

    def test_nothing_joined_is_not_judged(self):
        _, offers = steady(T0, 33_333_333, 10, 5 * MS)
        report = pacing.analyze([], Presenter().play(offers))
        self.assertEqual(report["presented_unjoined"], 10)
        self.assertIsNone(report["late"])


if __name__ == "__main__":
    unittest.main()
