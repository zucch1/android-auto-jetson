#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""#266: records emitted inside the window but read after it.

A fake receiver and display stream media on a virtual clock through the real
collector. As on the Jetson, a sample is stamped 0.4 s after its log poll, so
every run ends with unread window records; a lagging writer adds more.
Run: python3 -B tests/perf/test_cutoff_poll.py (synthetic HOST only)."""
from __future__ import annotations

import heapq
import json
import os
from pathlib import Path
import tempfile
from unittest.mock import patch

from test_startup_repair import args_ns, collector

import aa_transport as transport

MS = 1_000_000
SECOND = 1_000 * MS
FRAME = 100 * MS
SAMPLE_COST = 400 * MS  # poll -> t_ns, as measured on the Jetson (#266)
ACTIVE = 1 * SECOND
STAMPED = ("audio_write_completed", "media_timing", "decode_stats", "video_sent", "audio_chunks",
           "audio_catch_up", "audio_stall_bypass")


def frame(index: int, skew_ms: int = 10) -> list[tuple[str, int, dict]]:
    """(log, emission ns, record) of one frame, its audio slot and the periodic summaries."""
    at = ACTIVE + index * FRAME
    key = {"producer_pid": 1, "consumer_pid": 2, "frame": index, "sequence": index, "timestamp_ns": at}
    return [
        ("receiver", at + 1 * MS, {"event": "audio_write_completed", "scheduled_ns": at,
                                   "scheduled_end_ns": at + FRAME, "completed_ns": at + 1 * MS,
                                   "presented_ns": at + 2 * MS}),
        ("receiver", at + 2 * MS, {"event": "video_ipc_send", **key, "connection_ns": 2,
                                   "observed_ns": at + 2 * MS, "payload_bytes": 1000}),
        ("display", at + 3 * MS, {"event": "video_ipc_receive", **key, "connection_ns": 1,
                                  "observed_ns": at + 3 * MS, "payload_bytes": 1000}),
        ("display", at + 8 * MS, {"event": "video_decode_completed", "session_ns": 1, "frame": index,
                                  "sequence": index, "timestamp_ns": at, "submitted_ns": at + 4 * MS,
                                  "completed_ns": at + 8 * MS}),
        ("display", at + (2 + skew_ms) * MS, {"event": "video_presented", "scheduled_ns": at,
                                              "completed_ns": at + (2 + skew_ms) * MS}),
        ("receiver", at + 13 * MS, {"event": "video_sent", "units": index + 1}),
        ("receiver", at + 13 * MS, {"event": "audio_chunks", "count": index + 1}),
        ("receiver", at + 13 * MS, {"event": "media_timing", "audio_latency_ms": 100,
                                    "audio_scheduling_skew_ms": 1}),
        ("receiver", at + 13 * MS, {"event": "decode_stats", "frame_drops": 0}),
    ]


def run(mode: str, *, lag: dict[str, int] | None = None, extra: dict | None = None,
        edit=lambda log, at, record: record, frames: int = 200) -> dict:
    """One collector run; ``lag`` delays a log, ``extra``/``edit`` change its records.

    ``extra`` maps an offset to the window end (ns) to (log, record): the offset
    is resolved from the known virtual schedule, so both transports agree.
    """
    lag = lag or {}
    clock, spawned, taken = [0], [], []

    class Process:
        pid = os.getpid()

        def __init__(self, command=(), *, stdout=None, stdin=None, **kwargs) -> None:
            self.stdout, self.returncode, self.stdin = stdout, None, None
            spawned.append(self)

        def poll(self):
            return self.returncode

        def terminate(self) -> None:
            name = "receiver" if self is spawned[0] else "display"
            deliver(drain=name)  # the writer drains its queue, then completes
            line = ({"event": "telemetry_complete"} if name == "display" else
                    {"event": "log_complete", "runtime_dropped": 0, "state_overflow": 0,
                     "media_rate_limited": 0, "media_backpressure": 0, "shutdown_dropped": 0,
                     "max_delivery_lag_ms": 1})
            self.stdout.write(json.dumps(line) + "\n")
            self.stdout.flush()
            self.returncode = 0

        kill = terminate

        def wait(self, timeout=None):
            if self.returncode is None:
                advance(int(timeout * SECOND))
                raise collector.subprocess.TimeoutExpired("fixture", timeout)
            return 0

    queue: list[tuple[int, int, str, int, dict]] = []

    def put(log: str, at: int, record: dict) -> None:
        record = edit(log, at, dict(record))
        if record is not None:
            if record["event"] in STAMPED:
                record = {"emit_ns": at} | record
            if record.get("emit_ns", 0) is None:
                del record["emit_ns"]
            heapq.heappush(queue, (at + lag.get(log, 0), len(taken), log, at, record))
            taken.append(record)

    put("receiver", 0, {"event": "ready", "state": "waiting_for_consumer"})
    active = ({"event": "active", "startup_ms": 1000} if mode == "wired" else
              {"event": "diag", "kind": "session_state_changed", "session": 1, "mono_ns": ACTIVE,
               "to_state": "active", "transport": "wireless"})
    heapq.heappush(queue, (ACTIVE, len(taken), "receiver", ACTIVE, active))
    taken.append(active)
    for index in range(frames):
        for log, at, record in frame(index):
            put(log, at, record)
    for offset, (log, record) in (extra or {}).items():
        put(log, END[mode] + offset, record)

    def deliver(drain: str | None = None) -> None:
        kept = []
        while queue and (queue[0][0] <= clock[0] or drain):
            due, order, log, at, record = heapq.heappop(queue)
            index = 0 if log == "receiver" else 1
            if len(spawned) > index and (due <= clock[0] or (log == drain and at <= clock[0])):
                if spawned[index].returncode is None:
                    spawned[index].stdout.write(json.dumps(record) + "\n")
                    spawned[index].stdout.flush()
            else:
                kept.append((due, order, log, at, record))
        for item in kept:
            heapq.heappush(queue, item)

    def advance(ns: int) -> None:
        clock[0] += ns
        deliver()

    def zones(*_):
        advance(SAMPLE_COST)  # reading the zones, after the log poll
        return ()

    clean_usb = {"readable": True, "phone_attached": True, "aoa_attached": False}
    with tempfile.TemporaryDirectory(prefix="perf-cutoff-") as tmp:
        args = args_ns(duration_seconds=6, interval=1, startup_timeout_seconds=6, state_dir=tmp)
        if mode == "wireless":
            vars(args).update(transport="wireless", phone_id=7, ap_interface="wlan0", ap_channel=44,
                              store=str(Path(tmp) / "store.json"), phone_serial="SERIAL",
                              startup_timeout_seconds=None, workload="none")
        with (patch.object(collector.time, "monotonic_ns", side_effect=lambda: clock[0]),
              patch.object(collector.time, "monotonic", side_effect=lambda: clock[0] / SECOND),
              patch.object(collector.time, "sleep", side_effect=lambda s: advance(int(s * SECOND))),
              patch.object(collector.subprocess, "Popen", Process),
              patch.object(collector, "_display_connected", return_value=True),
              patch.object(collector, "_thermal_zones", side_effect=zones),
              patch.object(collector, "_rss_mb", return_value=10.0),
              patch.object(collector, "_cpu_ticks", return_value=0),
              patch.object(collector, "_target_hardware_state", return_value={}),
              patch.object(collector, "build_processes", return_value=[]),
              patch.object(transport, "host_usb_evidence", return_value=clean_usb),
              patch.object(transport, "verify_bound_session", return_value=(True, None)),
              patch.object(transport, "phone_power_snapshot", return_value={}),
              patch.object(transport, "link_snapshot", return_value={})):
            return collector.collect(args)


# The window end (last sample) of each transport's fixed virtual schedule.
END = {"wired": 0, "wireless": 0}
END.update({mode: run(mode)["samples"][-1]["t_ns"] for mode in END})


def emitted(mode: str, name: str) -> list[int]:
    """Emission times of a record type at or before the window end."""
    return [at for index in range(200) for _, at, record in frame(index)
            if record["event"] == name and at <= END[mode]]


def check_complete(capture: dict, mode: str) -> None:
    """Every in-window record is in the evidence, none after the window is."""
    assert capture["samples"][-1]["t_ns"] == END[mode], "the window moved"
    assert capture["invalid_telemetry"] == [], (mode, capture["invalid_telemetry"])
    painted = emitted(mode, "video_presented")
    assert capture["av_series"]["pair_t_ns"] == painted, mode  # in order, to the last frame
    assert set(capture["av_series"]["pair_skew_ns"]) == {10 * MS}
    # An audio slot extends 100 ms past its start; the last one starts in the window.
    assert capture["av_series"]["audio_intervals_ns"] == [
        [ACTIVE, emitted(mode, "audio_write_completed")[-1] - 1 * MS + FRAME]]
    blocks = capture["video_evidence"]["blocks"]
    start = blocks[0]["start_ns"]
    for stream, name in (("ipc_consumption", "video_ipc_receive"), ("decode", "video_decode_completed")):
        times = [at for at in emitted(mode, name) if at > start]
        assert blocks[-1][stream]["last_ns"] == times[-1], (mode, stream)
        # A frame that spans the window start is not a full contribution.
        assert len(times) - 1 <= sum(block[stream]["count"] for block in blocks) <= len(times), (mode, stream)
    # The quantile samples and totals hold the window's frames only.
    ipc = capture["video_telemetry"]
    received = [at for at in emitted(mode, "video_ipc_receive") if at > start]
    assert len(received) - 1 <= ipc["ipc_matched"] <= len(received), (mode, ipc)
    assert ipc["ipc_consumed_bytes"] == 1000 * sum(b["ipc_consumption"]["count"] for b in blocks), (mode, ipc)
    assert ipc["decode_samples_retained"] == sum(b["decode"]["count"] for b in blocks), (mode, ipc)
    assert blocks[-1]["ipc_matches"]["last_ns"] == emitted(mode, "video_ipc_receive")[-1]
    # The progress counters stay the last sample's.
    assert (capture["events"]["video_units"], capture["events"]["audio_chunks"]) == (
        capture["samples"][-1]["video_units"], capture["samples"][-1]["audio_chunks"])


def test_the_tail_after_the_last_poll_is_counted() -> None:
    for mode in END:
        unread = [at for at in emitted(mode, "video_presented") if at > END[mode] - SAMPLE_COST]
        assert len(unread) >= 3, (mode, unread)  # the fixture does exercise the gap
        check_complete(run(mode), mode)


def test_a_lagging_log_is_counted() -> None:
    for mode in END:
        for lag in ({"receiver": 300 * MS}, {"display": 300 * MS},
                    {"receiver": 300 * MS, "display": 450 * MS}):
            check_complete(run(mode, lag=lag), mode)


def test_a_log_later_than_the_settle_stays_invalid() -> None:
    for mode in END:
        for log, targets in (("receiver", {"av_sync_ms", "ipc_throughput_mbps"}),
                             ("display", {"av_sync_ms", "decode_frames", "ipc_throughput_mbps"})):
            capture = run(mode, lag={log: 600 * MS})
            assert targets | {"late_in_window_telemetry"} <= set(capture["invalid_telemetry"]), (
                mode, log, capture["invalid_telemetry"])


def test_tail_values_count_at_their_emission_time() -> None:
    tail = {"event": "media_timing", "audio_latency_ms": 260, "audio_scheduling_skew_ms": 2}
    lossy = {"event": "audio_catch_up", "frames": 480, "frames_total": 480, "rate": 48000,
             "events_lifetime": 1, "frames_lifetime": 480}
    for mode in END:
        # Given: a peak, a drop count and a catch-up loss in the last 0.2 s.
        capture = run(mode, extra={-200 * MS: ("receiver", tail),
                                   -150 * MS: ("receiver", {"event": "decode_stats", "frame_drops": 4}),
                                   -100 * MS: ("receiver", lossy)},
                      edit=lambda log, at, r: r if r["event"] != "decode_stats" or r["frame_drops"]
                      or at < END[mode] - 150 * MS else None)
        assert capture["invalid_telemetry"] == [], (mode, capture["invalid_telemetry"])
        events = capture["events"]
        assert (events["audio_latency_ms"], events["frame_drops"], events["audio_catch_up_frames"]) == (
            260, 4, 480), (mode, events)
        # And: the same records emitted just after the window change nothing,
        # whether the cutoff poll or the final one reads them.
        for after in (1 * MS, 2 * SECOND):
            capture = run(mode, extra={after: ("receiver", tail), after + 1: ("receiver", lossy),
                                       after + 2: ("receiver", {"event": "decode_stats", "frame_drops": 4})})
            check_complete(capture, mode)
            events = capture["events"]
            assert (events["audio_latency_ms"], events["frame_drops"], events["audio_catch_up_frames"]) == (
                100, 0, 0), (mode, after, events)


def test_after_window_pairs_stay_out() -> None:
    # Given: A/V endpoints 1 ms past the window with a 500 ms skew, read by the cutoff poll.
    for mode in END:
        at = END[mode] + 1 * MS
        extra = {1 * MS: ("receiver", {"event": "audio_write_completed", "scheduled_ns": at - 60 * MS,
                                       "scheduled_end_ns": at, "completed_ns": at, "presented_ns": at}),
                 2 * MS: ("display", {"event": "video_presented", "scheduled_ns": at - 500 * MS,
                                      "completed_ns": at + 1 * MS})}
        check_complete(run(mode, extra=extra), mode)


def test_missing_truncated_or_dropped_evidence_still_invalidates() -> None:
    for mode in END:
        lo = END[mode] - 300 * MS

        def unstamp(name):
            return lambda log, at, r: r | {"emit_ns": None} if r["event"] == name and at > lo else r
        # An unstamped record read by either poll cannot be placed.
        for name, target in (("media_timing", "audio_latency_ms"), ("decode_stats", "frame_drops"),
                             ("audio_write_completed", "av_sync_ms")):
            capture = run(mode, edit=unstamp(name))
            assert {target, "late_in_window_telemetry"} <= set(capture["invalid_telemetry"]), (mode, name)
        capture = run(mode, extra={-50 * MS: ("receiver", {"event": "audio_catch_up", "frames": 1,
                                                           "emit_ns": None})})
        assert "audio_catch_up_frames" in capture["invalid_telemetry"], mode
        # A malformed in-window value read by the cutoff poll.
        capture = run(mode, extra={-50 * MS: ("receiver", {"event": "media_timing",
                                                           "audio_latency_ms": "bad"})})
        assert "audio_latency_ms" in capture["invalid_telemetry"], mode
        capture = run(mode, extra={-50 * MS: ("display", {"event": "video_ipc_receive",
                                                          "observed_ns": END[mode] - 50 * MS})})
        assert "ipc_throughput_mbps" in capture["invalid_telemetry"], mode
        # A drop notice in the cutoff poll (the missing record's time is unknown).
        capture = run(mode, extra={-50 * MS: ("receiver", {"event": "media_telemetry_dropped",
                                                           "rate_limited": 1, "backpressure": 0})})
        assert {"media_telemetry_dropped", "av_sync_ms"} <= set(capture["invalid_telemetry"]), mode
        assert capture["events"]["audio_catch_up_frames"] is None, mode
        # A record after the completion record, and a lifecycle error in the settle.
        capture = run(mode, extra={-50 * MS: ("display", {"event": "telemetry_complete"})})
        assert "display_log_incomplete" in capture["invalid_telemetry"], mode
        capture = run(mode, extra={100 * MS: ("receiver", {"event": "err", "code": "fixture"})})
        assert {"event": "err", "code": "fixture"} in capture["terminal_errors"], mode


def test_the_settle_is_bounded_and_the_window_is_not_moved() -> None:
    for mode in END:
        capture = run(mode)
        # Given: the loop ended at the last sample; the settle follows it.
        assert capture["observed_duration_seconds"] * SECOND == END[mode], mode
        assert capture["samples"][-1]["t_ns"] - capture["video_evidence"]["blocks"][0]["start_ns"] == (
            capture["active_projection_seconds"] * SECOND)


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} cutoff poll tests")
