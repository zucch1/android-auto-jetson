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


def release(frame: int, stamp: int, slot: int, epoch: int = 1) -> dict:
    return {"event": "video_release", "frame": frame, "timestamp_ns": stamp, "stream_epoch": epoch,
            "slot_ns": slot, "arrived_ns": slot, "released_ns": slot}


class Presenter:
    """The display's one-slot mailbox and its video_outcome records, on a vsync.

    A pass at a vsync draws the pending frame only when it was offered at
    least `latch` before it (a renderer that samples the mailbox early)."""

    def __init__(self, refresh: int | None = REFRESH, phase: int = 0, latch: int = 0) -> None:
        self.refresh, self.phase, self.latch = refresh, phase, latch
        self.records: list[dict] = []
        self.pending: dict | None = None
        self.owed_since = 0
        self.last_pass: int | None = None

    def _record(self, kind: str, at: int, **extra) -> dict:
        p = self.pending
        record = {"event": "video_outcome", "kind": kind, "frame": p["frame"], "timestamp_ns": p["stamp"],
                  "generation": 1, "offered_ns": p["at"], "at_ns": at, **extra,
                  "owed_since_ns": self.owed_since, "last_pass_ns": self.last_pass, "refresh_ns": self.refresh}
        self.records.append(record)
        return record

    def set_refresh(self, refresh: int | None) -> None:
        if refresh != self.refresh:
            self.last_pass = None  # as PresentationPacing: the phase is unknown
        self.refresh = refresh

    def offer(self, frame: int, stamp: int, at: int) -> None:
        if self.pending is not None:
            self._record("superseded", at, by_frame=frame, by_timestamp_ns=stamp)
        else:
            self.owed_since = at
        self.pending = {"frame": frame, "stamp": stamp, "at": at}

    def draw(self, at: int) -> None:
        if self.pending is None or self.pending["at"] > at - self.latch:
            return
        self._record("presented", at)
        self.pending = None
        self.last_pass = at

    def play(self, offers: list[tuple[int, int, int]], stall: tuple[int, int] | None = None) -> list[dict]:
        period = self.refresh or REFRESH
        vsync = offers[0][2] - offers[0][2] % period + self.phase
        end = offers[-1][2] + 100 * MS
        index = 0
        while index < len(offers) or vsync <= end:
            if index < len(offers) and (vsync > end or offers[index][2] <= vsync):
                self.offer(*offers[index])
                index += 1
                continue
            if stall is None or not stall[0] <= vsync < stall[1]:
                self.draw(vsync)
            vsync += period
        self.records.append({"event": "pacing_log_end", "dropped": 0, "io_errors": 0})
        return self.records


def steady(start: int, step: int, frames: int, offset: int, hold: int = 120 * MS,
           first_frame: int = 1, epoch: int = 1) -> tuple[list[dict], list[tuple[int, int, int]]]:
    """Frames whose slots are stamp + hold, offered `offset` after the slot."""
    receiver, offers = [], []
    for i in range(frames):
        stamp = start + i * step
        receiver.append(release(first_frame + i, stamp, stamp + hold, epoch))
        offers.append((first_frame + i, stamp, stamp + hold + offset))
    return receiver, offers


def end(records: list[dict]) -> list[dict]:
    return records + [{"event": "pacing_log_end", "dropped": 0, "io_errors": 0}]


class Lateness(unittest.TestCase):
    def test_on_time_feed(self):
        receiver, offers = steady(T0, 33_333_333, 300, 5 * MS)
        report = pacing.analyze(end(receiver), Presenter(phase=7 * MS).play(offers))
        self.assertEqual((report["presented"], report["presented_joined"], report["late"], report["lost"]),
                         (300, 300, 0, 0))
        self.assertLess(report["spacing_error_ms"]["p99"], 17)
        self.assertTrue(report["complete"])

    def test_slow_drain_stays_late(self):
        # Sol: a backlog draining 0.2 ms a frame from 100 ms late stays about
        # 100-94 ms late for its whole length.
        receiver, offers = steady(T0, 33_333_333, 32, 0)
        offers = [(f, stamp, at + 100 * MS - i * MS // 5) for i, (f, stamp, at) in enumerate(offers)]
        records = Presenter(phase=3 * MS).play(offers)
        report = pacing.analyze(receiver, records)
        self.assertEqual(report["late"], 32)
        lateness = [r["at_ns"] - (r["timestamp_ns"] + 120 * MS) for r in records if r.get("kind") == "presented"]
        self.assertGreater(min(lateness), 93 * MS)

    def test_decoder_delay_and_longer_hold_are_told_apart(self):
        receiver, offers = steady(T0, 33_333_333, 90, 45 * MS, hold=120 * MS)
        slow = pacing.analyze(receiver, Presenter(phase=7 * MS).play(offers))
        receiver, offers = steady(T0, 33_333_333, 90, 5 * MS, hold=160 * MS)
        held = pacing.analyze(receiver, Presenter(phase=7 * MS).play(offers))
        self.assertEqual((slow["late"], held["late"]), (90, 0))

    def test_late_burst_after_a_drought(self):
        receiver, offers = steady(T0, REFRESH, 120, 5 * MS)
        released = offers[60][2] + 600 * MS
        offers = offers[:60] + [(f, s, max(at, released + i * 2 * MS)) for i, (f, s, at) in enumerate(offers[60:])]
        report = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        self.assertGreater(report["causes"]["late"], 10)
        self.assertEqual(report["causes"]["phase_collision"], 0)
        self.assertEqual(report["causes"]["presenter_stall"], 0)
        self.assertGreater(report["lateness_ms"]["max"], 500)

    def test_paint_is_judged_with_the_refresh_in_effect_then(self):
        # 40 ms after the slot: late at 60 Hz (2 x 16.7), on time at 24 Hz (2 x 41.7).
        receiver, offers = steady(T0, 100 * MS, 2, 40 * MS)
        records = [{"event": "video_outcome", "kind": "presented", "frame": f, "timestamp_ns": s, "generation": 1,
                    "offered_ns": at, "at_ns": at, "owed_since_ns": at, "last_pass_ns": None,
                    "refresh_ns": refresh} for (f, s, at), refresh in zip(offers, (REFRESH, 41_666_667))]
        report = pacing.analyze(receiver, end(records))
        self.assertEqual(report["late"], 1)


class Joining(unittest.TestCase):
    def test_new_stream_with_restarted_timestamps(self):
        receiver, offers = steady(T0, 33_333_333, 60, 5 * MS)
        later = offers[-1][2] + 200 * MS
        second = [release(61 + i, T0 - 5_000 * MS + i * 33_333_333, later + i * 33_333_333, epoch=2)
                  for i in range(60)]
        offers += [(r["frame"], r["timestamp_ns"], r["slot_ns"] + 5 * MS) for r in second]
        report = pacing.analyze(receiver + second, Presenter(phase=9 * MS).play(offers))
        self.assertEqual((report["presented_joined"], report["late"]), (120, 0))

    def test_missing_record_is_unjoined_never_another_streams(self):
        # Sol's fixtures: frame 5's record is missing; another stream has a
        # record with its timestamp (or its id) whose slot is 908 ms later or
        # 892 ms earlier. Neither may be used.
        receiver, offers = steady(T0, 33_333_333, 10, 5 * MS)
        missing = receiver.pop(4)
        receiver.append(release(905, missing["timestamp_ns"], missing["slot_ns"] + 908 * MS, epoch=2))
        receiver.append(release(5, missing["timestamp_ns"] + 1, missing["slot_ns"] - 892 * MS, epoch=2))
        report = pacing.analyze(receiver, Presenter(phase=7 * MS).play(offers))
        self.assertEqual(report["presented_unjoined"], 1)
        self.assertEqual(report["presented_joined"], 9)
        self.assertLess(report["lateness_ms"]["max"], 40)

    def test_duplicate_keys_are_not_joined(self):
        releases, ambiguous = pacing.releases_by_key([release(1, 100, T0), release(1, 100, T0 + MS)])
        self.assertEqual((releases, ambiguous), ({}, 1))

    def test_nothing_joined_is_not_judged(self):
        _, offers = steady(T0, 33_333_333, 10, 5 * MS)
        report = pacing.analyze([], Presenter().play(offers))
        self.assertEqual(report["presented_unjoined"], 10)
        self.assertIsNone(report["late"])
        self.assertFalse(report["complete"])


class Causes(unittest.TestCase):
    def lost(self, **overrides) -> dict:
        # A arrives 2 ms after its slot; the next pass is expected at +2.7 ms
        # (last pass at -14 ms); B arrives at +12 ms, 2 ms after its slot.
        record = {"event": "video_outcome", "kind": "superseded", "frame": 1, "timestamp_ns": 100,
                  "generation": 1, "offered_ns": T0 + 2 * MS, "at_ns": T0 + 12 * MS, "by_frame": 2,
                  "by_timestamp_ns": 200, "owed_since_ns": T0 + 2 * MS, "last_pass_ns": T0 - 14 * MS,
                  "refresh_ns": REFRESH}
        record.update(overrides)
        return record

    def releases(self, a: int = T0, b: int = T0 + 10 * MS, epoch_b: int = 1) -> dict:
        return pacing.releases_by_key([release(1, 100, a), release(2, 200, b, epoch_b)])[0]

    def test_each_cause(self):
        c = pacing.classify
        self.assertEqual(c(self.lost(), self.releases()), "phase_collision")
        self.assertEqual(c(self.lost(), self.releases(b=T0 + 3 * MS)), "source_burst")
        self.assertEqual(c(self.lost(offered_ns=T0 + 20 * MS, owed_since_ns=T0 + 20 * MS, at_ns=T0 + 25 * MS),
                           self.releases(b=T0 + 20 * MS)), "late")
        self.assertEqual(c(self.lost(at_ns=T0 + 30 * MS), self.releases()), "presenter_stall")
        self.assertEqual(c(self.lost(), self.releases(epoch_b=2)), "stream_change")
        self.assertEqual(c(self.lost(kind="discarded"), self.releases()), "discarded")
        self.assertEqual(c(self.lost(timestamp_ns=999), self.releases()), "unjoined")
        self.assertEqual(c(self.lost(by_frame=3), self.releases()), "unjoined")

    def test_phase_collision_needs_the_expected_pass_between_and_an_on_time_replacement(self):
        c = pacing.classify
        self.assertEqual(c(self.lost(refresh_ns=None), self.releases()), "indeterminate")
        self.assertEqual(c(self.lost(last_pass_ns=None), self.releases()), "indeterminate")
        # Both offers before the next expected pass (+2.7 ms): no pass was due between them.
        self.assertEqual(c(self.lost(offered_ns=T0 - 8 * MS, owed_since_ns=T0 - 8 * MS, at_ns=T0 + 1 * MS),
                           self.releases(a=T0 - 10 * MS, b=T0)), "indeterminate")
        # The replacement itself was more than a refresh late (A on time, slots spaced).
        self.assertEqual(c(self.lost(), self.releases(a=T0 - 14 * MS, b=T0 - 5 * MS)), "indeterminate")

    def test_phase_collision_in_a_played_feed(self):
        # 60 fps on 60 Hz, a renderer latching 4 ms before vsync; every other
        # frame arrives just after a latch and the next just before the next
        # latch: both on time, a pass was due between them, one is lost.
        receiver, offers = steady(T0, REFRESH, 600, 0, hold=120 * MS)
        offers = [(f, s, at + (-3 if i % 2 == 0 else -5) * MS) for i, (f, s, at) in enumerate(offers)]
        report = pacing.analyze(receiver, Presenter(phase=(T0 + 120 * MS) % REFRESH, latch=4 * MS).play(offers))
        self.assertGreater(report["causes"]["phase_collision"], 100)
        self.assertEqual(report["causes"]["late"] + report["causes"]["presenter_stall"], 0)

    def test_presenter_stall_in_a_played_feed(self):
        receiver, offers = steady(T0, REFRESH, 120, 2 * MS)
        start = offers[40][2] + 1
        report = pacing.analyze(receiver, Presenter(phase=REFRESH // 2).play(offers, (start, start + 100 * MS)))
        self.assertGreaterEqual(report["causes"]["presenter_stall"], 4)


# ---- Schedule replay: the A26 Wi-Fi capture (#256's fixture).

def capture() -> list[tuple[int, int, int]]:
    text = (ROOT / "tests/wireless_e2e/a26_wifi_pts.inc").read_text()
    return [tuple(int(v) for v in m) for m in re.findall(r"\{(-?\d+),(-?\d+),(-?\d+)\}", text)]


def replay(phone_pacing: bool, hold: int = 200 * MS) -> tuple[list[dict], list[tuple[int, int, int]]]:
    """Receiver release, simplified: phone time + the least (arrival - phone time) of the
    last 4 s (no slew, no restarts), stamps strictly increasing; slot = stamp + hold;
    released at the slot, never before arrival, never over the 400 ms cap, in order;
    decoded 6 ms later, one at a time."""
    receiver, offers = [], []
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
        frame = len(receiver) + 1
        receiver.append(release(frame, stamp, slot))
        offers.append((frame, stamp, last_offer))
    return receiver, offers


class RefreshChange(unittest.TestCase):
    def test_a_new_period_with_a_shifted_phase_is_not_judged_from_the_old_anchor(self):
        # 60 Hz, then 50 Hz with its vsyncs shifted by 7 ms. Every superseded
        # frame right after the change must not be judged a phase collision
        # against a pass that never happened at the new cadence.
        presenter = Presenter(refresh=REFRESH)
        receiver, offers = steady(T0, 20 * MS, 40, 0, hold=120 * MS)
        for f, s, at in offers[:20]:
            presenter.offer(f, s, at)
            presenter.draw(at + 1 * MS)
        presenter.set_refresh(20 * MS)
        # Two frames inside the first new period: the second replaces the first.
        presenter.offer(*offers[20])
        presenter.offer(offers[21][0], offers[21][1], offers[20][2] + 12 * MS)
        lost = [r for r in presenter.records if r["kind"] == "superseded"]
        self.assertEqual(len(lost), 1)
        self.assertIsNone(lost[0]["last_pass_ns"])
        self.assertEqual(pacing.classify(lost[0], pacing.releases_by_key(receiver)[0]), "indeterminate")

    def test_a_stale_anchor_is_not_extrapolated(self):
        # Even if a record carried an anchor from long ago, it is not used.
        receivers = pacing.releases_by_key([release(1, 100, T0), release(2, 200, T0 + 10 * MS)])[0]
        record = {"event": "video_outcome", "kind": "superseded", "frame": 1, "timestamp_ns": 100,
                  "offered_ns": T0 + 2 * MS, "at_ns": T0 + 12 * MS, "by_frame": 2, "by_timestamp_ns": 200,
                  "owed_since_ns": T0 + 2 * MS, "last_pass_ns": T0 - 14 * MS - 5 * REFRESH,
                  "refresh_ns": REFRESH}
        self.assertEqual(pacing.classify(record, receivers), "indeterminate")
        record["last_pass_ns"] = T0 - 14 * MS
        self.assertEqual(pacing.classify(record, receivers), "phase_collision")


class UploadInterleaving(unittest.TestCase):
    def test_a_mailbox_replacement_before_an_earlier_draw_is_a_presenter_stall(self):
        # #282 bot review P2-A, as the gpu_upload presenter now writes it (60 Hz):
        # A offered at 0, B at 24 ms, C replaces B at 26 ms, A draws at 28 ms.
        # No pass came between A's offer and B's replacement: B is owed since 0.
        refresh = 16_666_666
        releases = {(2, 2): release(2, 2, T0 + 20 * MS), (3, 3): release(3, 3, T0 + 25 * MS)}
        b = {"event": "video_outcome", "kind": "superseded", "frame": 2, "timestamp_ns": 2,
             "generation": 1, "offered_ns": T0 + 24 * MS, "at_ns": T0 + 26 * MS, "by_frame": 3,
             "by_timestamp_ns": 3, "owed_since_ns": T0, "last_pass_ns": None, "refresh_ns": refresh}
        self.assertEqual(pacing.classify(b, releases), "presenter_stall")
        # Written from output order instead (owed since B's own offer), the
        # stall was missed.
        self.assertNotEqual(pacing.classify(dict(b, owed_since_ns=T0 + 24 * MS), releases), "presenter_stall")


class Integrity(unittest.TestCase):
    def test_io_errors_make_the_evidence_incomplete(self):
        receiver, offers = steady(T0, 33_333_333, 10, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        clean = pacing.analyze(end(receiver), display)
        self.assertTrue(clean["complete"])
        display[-1]["io_errors"] = 2  # a failed batch, later writes fine
        broken = pacing.analyze(end(receiver), display)
        self.assertFalse(broken["complete"])
        self.assertEqual(broken["display_io_errors"], 2)
        receiver_broken = end(receiver)
        receiver_broken[-1]["io_errors"] = 1
        display[-1]["io_errors"] = 0
        self.assertFalse(pacing.analyze(receiver_broken, display)["complete"])
        # A footer without the field (an older or cut-off writer) is not clean either.
        del display[-1]["io_errors"]
        self.assertFalse(pacing.analyze(end(receiver), display)["complete"])

    def test_dropped_records_make_the_evidence_incomplete(self):
        # #282: a dropped record, or a gpu_upload report lost in the handoff
        # (counted into the display footer), means outcomes are missing.
        receiver, offers = steady(T0, 33_333_333, 10, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        self.assertTrue(pacing.analyze(end(receiver), display)["complete"])
        display[-1]["dropped"] = 1
        report = pacing.analyze(end(receiver), display)
        self.assertFalse(report["complete"])
        self.assertEqual(report["display_dropped"], 1)
        display[-1]["dropped"] = 0
        receiver_dropped = end(receiver)
        receiver_dropped[-1]["dropped"] = 2
        self.assertFalse(pacing.analyze(receiver_dropped, display)["complete"])
        del display[-1]["dropped"]
        self.assertFalse(pacing.analyze(end(receiver), display)["complete"])


class Replay(unittest.TestCase):
    def test_phone_pacing_is_smooth_and_arrival_pacing_bunches(self):
        receiver, offers = replay(True)
        phone = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        receiver, offers = replay(False)
        arrival = pacing.analyze(receiver, Presenter(phase=4 * MS).play(offers))
        for report in (phone, arrival):
            self.assertEqual(report["presented"] + report["lost"], len(offers))
            self.assertEqual(report["presented_unjoined"], 0)
            self.assertEqual(report["causes"]["presenter_stall"], 0)
            self.assertEqual(report["causes"]["unjoined"], 0)
        self.assertGreater(arrival["causes"]["source_burst"], 250)
        self.assertLessEqual(phone["lost"], 10)
        self.assertEqual(phone["causes"]["source_burst"], 0)
        self.assertLessEqual(phone["spacing_error_ms"]["p99"], 17.0)


class Cli(unittest.TestCase):
    def test_files(self):
        receiver, offers = steady(T0, 33_333_333, 30, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        display[-1]["dropped"] = 3
        with tempfile.TemporaryDirectory() as tmp:
            r, d = Path(tmp) / "r.jsonl", Path(tmp) / "d.jsonl"
            r.write_text("".join(json.dumps(e) + "\n" for e in end(receiver)))
            d.write_text("".join(json.dumps(e) + "\n" for e in display))
            out = subprocess.run([sys.executable, "-B", str(ROOT / "tools/perf/aa_video_pacing.py"),
                                  "--receiver", str(r), "--display", str(d)],
                                 check=True, capture_output=True, text=True).stdout
        report = json.loads(out)
        self.assertEqual((report["presented_joined"], report["late"]), (30, 0))
        self.assertEqual((report["display_dropped"], report["receiver_dropped"], report["complete"]), (3, 0, False))


class SummarizeAndSoakReport(unittest.TestCase):
    def _write_jsonl(self, path: Path, records: list[dict]) -> None:
        path.write_text("".join(json.dumps(e) + "\n" for e in records), encoding="utf-8")

    def test_summarize_files_present_missing_corrupt_and_io_errors(self):
        receiver, offers = steady(T0, 33_333_333, 20, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            r, d = root / pacing.RECEIVER_LOG_NAME, root / pacing.DISPLAY_LOG_NAME
            # Missing both.
            res = pacing.summarize_files(r, d)
            self.assertEqual(res, {"available": False, "reason": "pacing_logs_missing"})
            # Present and complete.
            self._write_jsonl(r, end(receiver))
            self._write_jsonl(d, display)
            res = pacing.summarize_files(r, d)
            self.assertTrue(res["available"])
            self.assertTrue(res["complete"])
            self.assertEqual((res["presented_joined"], res["presented_unjoined"], res["late"]), (20, 0, 0))
            self.assertIn("joined=20/20", pacing.format_summary(res))
            # Missing display only.
            d.unlink()
            self.assertEqual(pacing.summarize_files(r, d),
                             {"available": False, "reason": "display_pacing_log_missing"})
            # Corrupt / truncated display log (no pacing_log_end).
            d.write_text("{corrupt\nnot json\n", encoding="utf-8")
            corrupt = pacing.summarize_files(r, d)
            self.assertFalse(corrupt["available"])
            self.assertEqual(corrupt["reason"], "pacing_log_corrupt")
            self.assertFalse(corrupt["complete"])
            # P2-c: malformed record BEFORE an intact zero-error footer must still be incomplete.
            d.write_text("{broken json\n" + "".join(json.dumps(e) + "\n" for e in display), encoding="utf-8")
            corrupt_before_footer = pacing.summarize_files(r, d)
            self.assertFalse(corrupt_before_footer["available"])
            self.assertEqual(corrupt_before_footer["reason"], "pacing_log_corrupt")
            self.assertFalse(corrupt_before_footer["complete"])
            # P2-c: trailing line AFTER an intact zero-error footer must also be incomplete.
            d.write_text("".join(json.dumps(e) + "\n" for e in display) + "not json\n", encoding="utf-8")
            trailing_after_footer = pacing.summarize_files(r, d)
            self.assertFalse(trailing_after_footer["available"])
            self.assertEqual(trailing_after_footer["reason"], "pacing_log_corrupt")
            self.assertFalse(trailing_after_footer["complete"])
            # io_errors > 0.
            bad_display = list(display)
            bad_display[-1] = {**bad_display[-1], "io_errors": 2}
            self._write_jsonl(d, bad_display)
            io_err = pacing.summarize_files(r, d)
            self.assertFalse(io_err["available"])
            self.assertEqual(io_err["reason"], "pacing_log_io_errors")
            self.assertEqual(io_err["display_io_errors"], 2)
            self.assertFalse(io_err["complete"])
            self.assertIn("pacing_log_io_errors", pacing.format_summary(io_err))
            # #282: dropped > 0 (records, or gpu_upload reports, lost before
            # they were written) is incomplete in the streaming path too.
            lossy_display = list(display)
            lossy_display[-1] = {**lossy_display[-1], "dropped": 1}
            self._write_jsonl(d, lossy_display)
            lossy = pacing.summarize_files(r, d)
            self.assertFalse(lossy["available"])
            self.assertEqual(lossy["reason"], "pacing_log_incomplete")
            self.assertEqual(lossy["display_dropped"], 1)
            self.assertFalse(lossy["complete"])

    def test_resource_bounds_and_stale_file_rejection(self):
        # P2-b: byte, record, and wall-time limits fail closed to available=False.
        # P3: files predating not_before_ns fail closed as stale.
        receiver, offers = steady(T0, 33_333_333, 20, 5 * MS)
        display = Presenter(phase=7 * MS).play(offers)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            r, d = root / pacing.RECEIVER_LOG_NAME, root / pacing.DISPLAY_LOG_NAME
            self._write_jsonl(r, end(receiver))
            self._write_jsonl(d, display)

            too_big = pacing.summarize_files(r, d, max_bytes=128)
            self.assertEqual(too_big, {"available": False, "reason": "pacing_log_size_limit"})

            too_many = pacing.summarize_files(r, d, max_records=5)
            self.assertEqual(too_many, {"available": False, "reason": "pacing_log_record_limit"})

            timed_out = pacing.summarize_files(r, d, max_wall_seconds=0.0)
            self.assertEqual(timed_out, {"available": False, "reason": "pacing_analyzer_timeout"})

            future_ns = max(r.stat().st_mtime_ns, d.stat().st_mtime_ns) + 10_000_000_000
            stale = pacing.summarize_files(r, d, not_before_ns=future_ns)
            self.assertEqual(stale, {"available": False, "reason": "receiver_pacing_log_stale"})

    def test_soak_report_attaches_video_pacing_and_cli_exit_parity(self):
        # P2-a: valid, malformed (including lone surrogate in reason), and absent pacing
        # produce identical verdicts and CLI exit codes for both PASS and FAIL captures.
        sys.path.insert(0, str(ROOT / "tests/perf"))
        import aa_perf_report as reporter  # noqa: E402
        import aa_perf_schema as schema  # noqa: E402
        from test_v3_av_contract import v3  # noqa: E402
        from unittest import mock  # noqa: E402

        receiver, offers = steady(T0, 33_333_333, 30, 60 * MS)  # every frame late (>2 refreshes)
        display = Presenter(phase=7 * MS).play(offers)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            r, d = root / pacing.RECEIVER_LOG_NAME, root / pacing.DISPLAY_LOG_NAME
            self._write_jsonl(r, end(receiver))
            self._write_jsonl(d, display)
            summary = pacing.summarize_files(r, d)
            self.assertTrue(summary["available"])
            self.assertEqual(summary["late"], 30)

            deep: dict = {"leaf": 1}
            for _ in range(700):
                deep = {"next": deep}

            variants = {
                "none": None,
                "valid": summary,
                "missing": {"available": False, "reason": "pacing_logs_missing"},
                "surrogate": {"available": False, "reason": "bad-\ud800-surrogate"},
                "deep_nested": {"available": False, "reason": "deep", "causes": deep},
                "corrupt_type": "not-a-dict",
                "extra_field": {"available": True, "unexpected": 1},
                "available_true_bare": {"available": True},
                "available_true_incomplete": {**summary, "complete": False},
                "available_true_io_errors": {**summary, "display_io_errors": 1},
                "available_false_no_reason": {"available": False},
                "available_false_empty_reason": {"available": False, "reason": ""},
            }
            for base_name, base_cap, expected_rc, expected_verdict in (
                ("pass", v3(1800), 0, "PASS"),
                ("fail", v3(1800, audio=None), 1, "FAIL"),
            ):
                for var_name, vp_value in variants.items():
                    with self.subTest(base=base_name, variant=var_name):
                        cap = dict(base_cap)
                        if vp_value is not None:
                            cap["video_pacing"] = vp_value
                        cap_path = root / f"{base_name}-{var_name}-cap.json"
                        out_path = root / f"{base_name}-{var_name}-out.json"
                        if var_name == "deep_nested":
                            # Build deeply nested JSON text without hitting Python's json.dumps recursion limit.
                            base_json = json.dumps(base_cap)[:-1]
                            nested_json = '{"a":' * 700 + '1' + '}' * 700
                            cap_path.write_text(
                                f'{base_json},"video_pacing":{{"available":false,"reason":"deep","causes":{nested_json}}}}}',
                                encoding="utf-8",
                            )
                        else:
                            cap_path.write_text(json.dumps(cap), encoding="utf-8")
                        proc = subprocess.run(
                            [sys.executable, "-B", str(ROOT / "tools/perf/aa_perf_report.py"),
                             "--capture", str(cap_path), "--out", str(out_path),
                             "--now", "2026-12-02T00:00:00Z"],
                            capture_output=True, text=True, check=False)
                        self.assertEqual(proc.returncode, expected_rc, proc.stdout + proc.stderr)
                        doc = json.loads(out_path.read_text(encoding="utf-8"))
                        self.assertEqual(doc["verdict"], expected_verdict)
                        self.assertEqual(doc["invalid_telemetry"], [])
                        self.assertEqual(schema.validate(doc, schema.load_schema(schema.SCHEMA_V3)), [])
                        if var_name == "valid":
                            self.assertEqual(doc["video_pacing"], summary)
                            self.assertIn("video_pacing: joined=30/30", proc.stdout)
                        elif var_name == "none":
                            self.assertNotIn("video_pacing", doc)
                        elif var_name != "missing":
                            self.assertEqual(doc["video_pacing"], {"available": False, "reason": "invalid"})

            # P3: schema directly rejects inconsistent video_pacing states.
            v3_schema = schema.load_schema(schema.SCHEMA_V3)
            base_doc = reporter.build_result(v3(1800), duration_requested="30m", now="2026-12-02T00:00:00Z",
                                             capture_path=None, capture_sha256=None)
            self.assertNotIn("video_pacing", base_doc)
            self.assertEqual(schema.validate(base_doc, v3_schema), [])
            for bad_vp in (
                {"available": True},
                {**summary, "complete": False},
                {**summary, "receiver_io_errors": 1},
                {**summary, "display_io_errors": 1},
                {"available": False},
                {"available": False, "reason": ""},
                # #293: explicit types stop const matching across bool/number (1 == True, 0 == 0.0).
                {**summary, "available": 1},
                {**summary, "complete": 1},
                {**summary, "receiver_io_errors": 0.0},
                {**summary, "display_io_errors": 0.0},
                {"available": 0, "reason": "invalid"},
            ):
                with self.subTest(schema_reject=bad_vp):
                    self.assertTrue(schema.validate({**base_doc, "video_pacing": bad_vp}, v3_schema))

            # P2-a: a v3 schema lacking the optional video_pacing property still accepts the report.
            v3_without_pacing = schema.load_schema(schema.SCHEMA_V3)
            v3_without_pacing = json.loads(json.dumps(v3_without_pacing))
            v3_without_pacing["properties"].pop("video_pacing", None)
            v3_without_pacing["$defs"].pop("video_pacing", None)
            cap = v3(1800)
            cap["video_pacing"] = summary
            with mock.patch.object(schema, "load_schema", return_value=v3_without_pacing):
                doc = reporter.build_result(cap, duration_requested="30m", now="2026-12-02T00:00:00Z",
                                            capture_path=None, capture_sha256=None)
            self.assertEqual(doc["verdict"], "PASS")
            self.assertNotIn("video_pacing", doc)

    def _collector_args(self, rec_script: Path, disp_script: Path, state_dir: Path,
                        *, video_pacing: bool) -> object:
        import argparse  # noqa: E402
        return argparse.Namespace(
            receiver=str(rec_script), display=str(disp_script), no_display=False,
            port="1-2.1", transport="wired", phone_id=None, ap_interface=None, ap_channel=None,
            duration_seconds=1, interval=0.1, store=None, state_dir=str(state_dir),
            video_socket=None, input_socket=None, phone_serial=None, workload="none",
            media_uri=None, media_type=None, media_component=None, geo_uri=None,
            thermal_policy="strict-all-zones", startup_timeout_seconds=2,
            build_dir=None, build_dir_verified_locally=None, allow_unoptimized_build=False,
            run_file=None, run_file_record=None, video_pacing=video_pacing,
        )

    def test_collector_opt_in_default_uninstrumented_and_no_stale_evidence(self):
        # P1: default run sets no pacing env vars (even if set in parent env) and attaches nothing.
        # P3: second opt-in stage in the same state_dir whose binaries emit no pacing logs
        #     fails closed to pacing_logs_missing instead of reusing stage 1's files.
        import aa_projection_collect as collect  # noqa: E402
        import os  # noqa: E402
        from unittest import mock  # noqa: E402

        receiver_recs, offers = steady(T0, 33_333_333, 12, 5 * MS)
        display_recs = Presenter(phase=7 * MS).play(offers)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            state_dir = root / "state"
            rec_emit = root / "fake_rec_emit.py"
            disp_emit = root / "fake_disp_emit.py"
            rec_quiet = root / "fake_rec_quiet.py"
            disp_quiet = root / "fake_disp_quiet.py"
            rec_emit.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, time\n"
                "assert 'AA_DISPLAY_PACING_LOG' not in os.environ\n"
                "p = os.environ['AA_RECEIVER_PACING_LOG']\n"
                f"recs = {json.dumps(end(receiver_recs))!r}\n"
                "with open(p, 'w') as f:\n"
                "    for e in json.loads(recs): f.write(json.dumps(e) + '\\n')\n"
                "print(json.dumps({'event': 'ready'}), flush=True)\n"
                "time.sleep(0.4)\n"
                "print(json.dumps({'event': 'log_complete', 'runtime_dropped': 0, 'state_overflow': 0,"
                "'media_rate_limited': 0, 'media_backpressure': 0, 'shutdown_dropped': 0,"
                "'max_delivery_lag_ms': 0}), flush=True)\n",
                encoding="utf-8",
            )
            disp_emit.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, time\n"
                "assert 'AA_RECEIVER_PACING_LOG' not in os.environ\n"
                "p = os.environ['AA_DISPLAY_PACING_LOG']\n"
                f"recs = {json.dumps(display_recs)!r}\n"
                "with open(p, 'w') as f:\n"
                "    for e in json.loads(recs): f.write(json.dumps(e) + '\\n')\n"
                "time.sleep(0.4)\n"
                "print(json.dumps({'event': 'telemetry_complete'}), flush=True)\n",
                encoding="utf-8",
            )
            rec_quiet.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, time\n"
                "assert 'AA_DISPLAY_PACING_LOG' not in os.environ\n"
                "if os.environ.get('EXPECT_NO_PACING_ENV') == '1':\n"
                "    assert 'AA_RECEIVER_PACING_LOG' not in os.environ\n"
                "print(json.dumps({'event': 'ready'}), flush=True)\n"
                "time.sleep(0.4)\n"
                "print(json.dumps({'event': 'log_complete', 'runtime_dropped': 0, 'state_overflow': 0,"
                "'media_rate_limited': 0, 'media_backpressure': 0, 'shutdown_dropped': 0,"
                "'max_delivery_lag_ms': 0}), flush=True)\n",
                encoding="utf-8",
            )
            disp_quiet.write_text(
                "#!/usr/bin/env python3\n"
                "import json, os, time\n"
                "assert 'AA_RECEIVER_PACING_LOG' not in os.environ\n"
                "if os.environ.get('EXPECT_NO_PACING_ENV') == '1':\n"
                "    assert 'AA_DISPLAY_PACING_LOG' not in os.environ\n"
                "time.sleep(0.4)\n"
                "print(json.dumps({'event': 'telemetry_complete'}), flush=True)\n",
                encoding="utf-8",
            )
            for script in (rec_emit, disp_emit, rec_quiet, disp_quiet):
                script.chmod(0o755)

            # 1. Default (opt-out) run: strips ambient pacing env vars and attaches nothing.
            with mock.patch.dict(os.environ, {
                "AA_RECEIVER_PACING_LOG": "/tmp/should-not-leak-r",
                "AA_DISPLAY_PACING_LOG": "/tmp/should-not-leak-d",
                "EXPECT_NO_PACING_ENV": "1",
            }):
                default_cap = collect.collect(
                    self._collector_args(rec_quiet, disp_quiet, state_dir, video_pacing=False))
            self.assertNotIn("video_pacing", default_cap)

            # 2. Stage 1 (opt-in): emits pacing logs into state_dir.
            stage1 = collect.collect(
                self._collector_args(rec_emit, disp_emit, state_dir, video_pacing=True))
            self.assertTrue(stage1["video_pacing"]["available"], stage1["video_pacing"])
            self.assertEqual((stage1["video_pacing"]["presented_joined"], stage1["video_pacing"]["complete"]),
                             (12, True))

            # 3. Stage 2 (opt-in, same state_dir): binaries emit NO pacing logs -> must not reuse stage 1.
            stage2 = collect.collect(
                self._collector_args(rec_quiet, disp_quiet, state_dir, video_pacing=True))
            self.assertEqual(stage2["video_pacing"], {"available": False, "reason": "pacing_logs_missing"})


if __name__ == "__main__":
    unittest.main()
