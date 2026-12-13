#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_audio_gate.py
"""The per-transport audio gate (owner decision 2026-12-12, #186).

Wired keeps ``audio_latency_ms`` <= 200 ms. Wireless gates ``audio_latency_ms``
<= 300 ms, zero lost audio (``audio_lost_events``: stall dropouts, unrecovered
stalls, catch-ups, playout overflows, stop discards) and at most 2 playout
underruns per 7200 s, pro rata over the requested stage and rounded up. The
collector derives the new counters from the receiver's own log records.
"""
from __future__ import annotations

import copy
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import aa_audio_gate as gate  # noqa: E402
import aa_perf_schema as schema  # noqa: E402
import aa_projection_collect as collector  # noqa: E402
from test_v3_av_contract import result, v3  # noqa: E402

CLEAN = {"audio_stall_dropouts": 0, "audio_stall_dropped_chunks": 0, "audio_stall_unrecovered": 0,
         "audio_catch_up_events": 0, "audio_catch_up_frames": 0, "audio_catch_up_ms": 0.0,
         "audio_playout_underruns": 0, "audio_playout_overflows": 0, "audio_stop_discards": 0,
         "audio_stop_discarded_chunks": 0}


def capture(mode: str, seconds: int = 1800, **events: object) -> dict:
    raw = v3(seconds)
    raw["mode"] = mode
    raw["events"].update(CLEAN)
    raw["events"].update(events)
    return raw


def judged(raw: dict) -> dict:
    doc = result(raw)
    assert not schema.validate(doc, schema.load_schema(schema.SCHEMA_V3)), doc
    return doc


def violation(doc: dict, metric: str) -> dict | None:
    return next((v for v in doc["violations"] if v["metric"] == metric), None)


def test_underrun_allowance_is_pro_rata_rounded_up() -> None:
    assert [gate.underrun_allowance(s) for s in (1800, 3600, 3601, 5400, 7200, 7200.4)] == [1, 1, 2, 2, 2, 3]
    assert gate.underrun_allowance(0) == 0


def test_latency_limit_is_per_transport() -> None:
    for mode, limit in (("wired", 200.0), ("wireless", 300.0)):
        ok = judged(capture(mode, audio_latency_ms=limit))
        assert ok["verdict"] == "PASS", (mode, ok["violations"], ok["blocked_on"])
        assert ok["metrics"]["audio_latency_ms"]["budget_max"] == limit
        bad = judged(capture(mode, audio_latency_ms=limit + 0.1))
        assert bad["verdict"] == "FAIL", (mode, bad["blocked_on"])
        found = violation(bad, "audio_latency_ms")
        assert found and f"exceeds the {mode} limit of {limit:g} ms" in found["detail"], found
    # The 2026-12-12 wireless figures fail wired but pass wireless.
    assert judged(capture("wired", audio_latency_ms=257.4))["verdict"] == "FAIL"
    assert judged(capture("wireless", audio_latency_ms=257.4))["verdict"] == "PASS"


def test_wireless_fails_on_any_lost_audio() -> None:
    for key in ("audio_stall_dropouts", "audio_stall_unrecovered", "audio_catch_up_events",
                "audio_playout_overflows", "audio_stop_discards"):
        events = {key: 1}
        if key == "audio_catch_up_events":
            events.update(audio_catch_up_frames=480, audio_catch_up_ms=10.0)
        doc = judged(capture("wireless", **events))
        assert doc["verdict"] == "FAIL", (key, doc["blocked_on"])
        found = violation(doc, "audio_lost_events")
        assert found and found["value"] == 1 and "wireless allows none" in found["detail"], (key, found)
        label = dict(gate.LOSS_COMPONENTS)[key]
        assert f"{label} 1" in found["detail"], (key, found)
    clean = judged(capture("wireless"))
    assert clean["verdict"] == "PASS", (clean["violations"], clean["blocked_on"])
    assert clean["metrics"]["audio_lost_events"] | {"note": None} == {
        "value": 0, "unit": "events", "budget_max": 0.0, "gated": True, "status": "PASS", "note": None}


def test_wireless_underruns_within_the_pro_rata_allowance() -> None:
    for seconds, allowed in ((1800, 1), (7200, 2)):
        ok = judged(capture("wireless", seconds, audio_playout_underruns=allowed))
        assert ok["verdict"] == "PASS", (seconds, ok["violations"], ok["blocked_on"])
        assert ok["metrics"]["audio_playout_underruns"]["budget_max"] == allowed
        bad = judged(capture("wireless", seconds, audio_playout_underruns=allowed + 1))
        assert bad["verdict"] == "FAIL", (seconds, bad["blocked_on"])
        found = violation(bad, "audio_playout_underruns")
        assert found and f"wireless allows {allowed}" in found["detail"], found


def test_wired_reports_loss_and_underruns_without_gating_them() -> None:
    doc = judged(capture("wired", audio_playout_underruns=5, audio_playout_overflows=1))
    assert doc["verdict"] == "PASS", (doc["violations"], doc["blocked_on"])
    for key, value in (("audio_lost_events", 1), ("audio_playout_underruns", 5)):
        entry = doc["metrics"][key]
        assert entry["value"] == value and entry["gated"] is False, (key, entry)
        assert entry["status"] == "INFORMATIONAL", (key, entry)
    assert doc["metrics"]["audio_latency_ms"]["budget_max"] == 200.0


def test_wireless_capture_without_the_counters_is_blocked_not_passed() -> None:
    raw = capture("wireless")
    for key in ("audio_playout_underruns", "audio_playout_overflows", "audio_stop_discards"):
        del raw["events"][key]
    doc = judged(raw)
    assert doc["verdict"] == "BLOCKED", doc["verdict"]
    for key in ("audio_lost_events", "audio_playout_underruns"):
        assert key in doc["blocked_on"], doc["blocked_on"]
        assert doc["metrics"][key]["status"] == "UNAVAILABLE"
    # Wired stays judged on its old clauses.
    wired = capture("wired")
    for key in ("audio_playout_underruns", "audio_playout_overflows", "audio_stop_discards"):
        del wired["events"][key]
    assert judged(wired)["verdict"] == "PASS"


def parse(lines: list[str]) -> collector.EventParser:
    parser = collector.EventParser()
    for line in lines:
        parser._consume(line)
    return parser


UNDERRUN = '{"event":"audio_playout_underrun","underruns_lifetime":%d,"late_ms":8.3,"depth_ms":120}'


def test_collector_counts_underruns_overflows_and_stop_discards() -> None:
    empty = parse([])
    for key in collector._PLAYOUT_KEYS:
        assert empty.metrics[key] == 0, (key, empty.metrics)
    # Underruns from the lifetime count: a record the media log lost is restored.
    parser = parse([UNDERRUN % 1, UNDERRUN % 3,
                    '{"event":"audio_playout_overflow","frames":96,"frames_lifetime":96,"depth_ms":400}',
                    '{"event":"audio_stop_discarded","role":1,"chunks":2}',
                    '{"event":"audio_stop_discarded","role":null,"chunks":1,"frames":512}'])
    assert parser.metrics["audio_playout_underruns"] == 3, parser.metrics
    assert parser.metrics["audio_playout_overflows"] == 1, parser.metrics
    assert parser.metrics["audio_stop_discards"] == 2, parser.metrics
    assert parser.metrics["audio_stop_discarded_chunks"] == 3, parser.metrics
    assert parser.invalid_telemetry == []
    # A catch-up's frames_lifetime is not an overflow or underrun.
    caught = parse(['{"event":"audio_catch_up","frames":480,"rate":48000,'
                    '"events_lifetime":1,"frames_lifetime":480}'])
    assert caught.metrics["audio_playout_overflows"] == 0 and caught.metrics["audio_playout_underruns"] == 0


def test_collector_marks_malformed_playout_records_invalid() -> None:
    parser = parse(['{"event":"audio_playout_underrun","late_ms":8.3}'])
    assert parser.metrics["audio_playout_underruns"] is None
    assert "audio_playout_underruns" in parser.invalid_telemetry
    parser = parse(['{"event":"audio_stop_discarded","role":1,"chunks":"x"}'])
    assert parser.metrics["audio_stop_discarded_chunks"] is None
    assert parser.metrics["audio_stop_discards"] == 1


def test_collector_after_cutoff_merges_underruns_and_ignores_post_window_discards() -> None:
    parser = collector.EventParser()
    parser.cutoff_ns = 1_000
    parser.video_measurements.frozen = True  # the final poll, after the metrics froze
    parser._consume('{"event":"audio_playout_underrun","underruns_lifetime":2,"emit_ns":900}')
    parser._consume('{"event":"audio_stop_discarded","role":null,"chunks":4,"emit_ns":2000}')
    assert parser.late_values.get("audio_playout_underruns") == 2, parser.late_values
    assert parser.late_targets == set(), parser.late_targets
    assert parser.metrics["audio_stop_discards"] == 0  # the shutdown drain is after the window
    parser._consume('{"event":"audio_stop_discarded","role":1,"chunks":1,"emit_ns":950}')
    assert {"audio_stop_discards", "audio_stop_discarded_chunks"} <= parser.late_targets


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} audio gate tests")
