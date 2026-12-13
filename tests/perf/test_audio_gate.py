#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_audio_gate.py
"""The per-transport audio gate (owner decision 2026-12-12, #186).

Wired keeps ``audio_latency_ms`` <= 200 ms. Wireless gates ``audio_latency_ms``
<= 300 ms, zero lost audio (``audio_loss_sources``: every loss component known
and zero - stall dropouts, unrecovered stalls, catch-ups, playout overflows,
stop discards, trimmed frames) and at most 2 playout underruns per 7200 s, pro
rata over the requested stage and rounded up. The collector derives the new
counters from the receiver's own log records; none of them can change a wired
verdict.
"""
from __future__ import annotations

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
         "audio_stop_discarded_chunks": 0, "audio_trimmed_frames": 0}
NEW_COUNTERS = ("audio_playout_underruns", "audio_playout_overflows", "audio_stop_discards",
                "audio_trimmed_frames")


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


def test_loss_rule_known_loss_fails_unknown_blocks() -> None:
    known = {name: 0 for name, _ in gate.LOSS_COMPONENTS}
    assert gate.loss_sources(known) == 0
    assert gate.loss_sources(known | {"audio_stop_discards": None}) is None
    # A known loss is definite even when another component is unknown.
    assert gate.loss_sources(known | {"audio_playout_overflows": 1, "audio_catch_up_events": None}) == 1
    assert gate.loss_sources(known | {"audio_playout_overflows": 3, "audio_trimmed_frames": 480}) == 2
    assert [gate.counter(v) for v in (0, 4, -1, True, 1.0, None, "2")] == [0, 4, None, None, None, None, None]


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
    for key, _ in gate.LOSS_COMPONENTS:
        events: dict[str, object] = {key: 1}
        if key == "audio_catch_up_events":
            events.update(audio_catch_up_frames=480, audio_catch_up_ms=10.0)
        doc = judged(capture("wireless", **events))
        assert doc["verdict"] == "FAIL", (key, doc["blocked_on"])
        found = violation(doc, "audio_loss_sources")
        assert found and found["value"] == 1 and "wireless allows none" in found["detail"], (key, found)
        label = dict(gate.LOSS_COMPONENTS)[key]
        assert f"{label} 1" in found["detail"], (key, found)
    clean = judged(capture("wireless"))
    assert clean["verdict"] == "PASS", (clean["violations"], clean["blocked_on"])
    assert clean["metrics"]["audio_loss_sources"] | {"note": None} == {
        "value": 0, "unit": "sources", "budget_max": 0.0, "gated": True, "status": "PASS", "note": None}
    for key in ("audio_playout_overflows", "audio_stop_discards", "audio_trimmed_frames"):
        assert clean["metrics"][key]["value"] == 0, key  # every component is exported


def test_wireless_drift_trims_are_lost_audio() -> None:
    # #417 review (fifth P2): legacy arrival-model drift trims (frames_trimmed,
    # no catch-up record) lose phone audio and must fail wireless.
    doc = judged(capture("wireless", audio_trimmed_frames=480))
    assert doc["verdict"] == "FAIL", doc["blocked_on"]
    found = violation(doc, "audio_loss_sources")
    assert found and "trimmed frames 480" in found["detail"], found


def test_known_loss_fails_even_when_another_component_is_unknown() -> None:
    # #417 review: a known overflow with unknown catch-up totals is FAIL, not BLOCKED.
    doc = judged(capture("wireless", audio_playout_overflows=1, audio_catch_up_events=None,
                         audio_catch_up_frames=None, audio_catch_up_ms=None))
    assert doc["verdict"] == "FAIL", (doc["verdict"], doc["blocked_on"])
    found = violation(doc, "audio_loss_sources")
    assert found and "catch-ups unknown" in found["detail"] and "playout overflows 1" in found["detail"]
    # All observed components zero and one unknown: BLOCKED.
    doc = judged(capture("wireless", audio_stop_discards=None))
    assert doc["verdict"] == "BLOCKED" and "audio_loss_sources" in doc["blocked_on"], doc["blocked_on"]


def test_negative_or_malformed_counters_are_unknown_never_zero() -> None:
    # #417 review: validated once on input; a negative never reads as a qualifying zero.
    for key in (*NEW_COUNTERS, "audio_stall_dropouts"):
        for bad in (-1, True, 1.5):
            raw = capture("wireless", **{key: bad})
            if key == "audio_stall_dropouts" and bad != -1:
                continue  # non-integer stall counters were already a contract error
            doc = judged(raw)
            assert doc["verdict"] == "BLOCKED", (key, bad, doc["verdict"], doc["violations"])


def test_wireless_underruns_within_the_pro_rata_allowance() -> None:
    for seconds, allowed in ((1800, 1), (7200, 2)):
        ok = judged(capture("wireless", seconds, audio_playout_underruns=allowed))
        assert ok["verdict"] == "PASS", (seconds, ok["violations"], ok["blocked_on"])
        assert ok["metrics"]["audio_playout_underruns"]["budget_max"] == allowed
        bad = judged(capture("wireless", seconds, audio_playout_underruns=allowed + 1))
        assert bad["verdict"] == "FAIL", (seconds, bad["blocked_on"])
        found = violation(bad, "audio_playout_underruns")
        assert found and f"wireless allows {allowed}" in found["detail"], found


def test_wired_verdict_ignores_the_new_counters_in_every_state() -> None:
    # #417 review: informational on wired - loss, excess underruns, unknown,
    # negative or missing counters never change a wired PASS.
    base = judged(capture("wired"))
    assert base["verdict"] == "PASS", (base["violations"], base["blocked_on"])
    for events in ({"audio_playout_underruns": 5, "audio_playout_overflows": 1, "audio_trimmed_frames": 9},
                   {key: None for key in NEW_COUNTERS}, {key: -1 for key in NEW_COUNTERS}):
        doc = judged(capture("wired", **events))
        assert doc["verdict"] == "PASS", (events, doc["violations"], doc["blocked_on"])
        assert doc["violations"] == base["violations"] and doc["blocked_on"] == base["blocked_on"]
        for key in ("audio_loss_sources", "audio_playout_underruns"):
            assert doc["metrics"][key]["gated"] is False, (key, doc["metrics"][key])
    missing = capture("wired")
    for key in NEW_COUNTERS:
        del missing["events"][key]
    assert judged(missing)["verdict"] == "PASS"
    assert base["metrics"]["audio_latency_ms"]["budget_max"] == 200.0


def test_wireless_capture_without_the_counters_is_blocked_not_passed() -> None:
    raw = capture("wireless")
    for key in NEW_COUNTERS:
        del raw["events"][key]
    doc = judged(raw)
    assert doc["verdict"] == "BLOCKED", doc["verdict"]
    for key in ("audio_loss_sources", "audio_playout_underruns"):
        assert key in doc["blocked_on"], doc["blocked_on"]
        assert doc["metrics"][key]["status"] == "UNAVAILABLE"


def parse(lines: list[str]) -> collector.EventParser:
    parser = collector.EventParser()
    for line in lines:
        parser._consume(line)
    return parser


UNDERRUN = '{"event":"audio_playout_underrun","underruns_lifetime":%s,"late_ms":8.3,"depth_ms":120}'
TIMING = '{"event":"media_timing","audio_latency_ms":40.0,"frames_trimmed":%s,"frames_caught_up":0}'


def test_collector_counts_underruns_overflows_stop_discards_and_trims() -> None:
    empty = parse([])
    for key in collector._PLAYOUT_KEYS:
        assert empty.metrics[key] == 0, (key, empty.metrics)
    # Underruns and trims from lifetime totals: a record the media log lost is restored.
    parser = parse([UNDERRUN % 1, UNDERRUN % 3, TIMING % 240, TIMING % 480,
                    '{"event":"audio_playout_overflow","frames":96,"frames_lifetime":96,"depth_ms":400}',
                    '{"event":"audio_stop_discarded","role":1,"chunks":2}',
                    '{"event":"audio_stop_discarded","role":null,"chunks":1,"frames":512}'])
    assert parser.metrics["audio_playout_underruns"] == 3, parser.metrics
    assert parser.metrics["audio_trimmed_frames"] == 480, parser.metrics
    assert parser.metrics["audio_playout_overflows"] == 1, parser.metrics
    assert parser.metrics["audio_stop_discards"] == 2, parser.metrics
    assert parser.metrics["audio_stop_discarded_chunks"] == 3, parser.metrics
    assert parser.invalid_telemetry == []
    # A catch-up's frames_lifetime is not an overflow, underrun or trim.
    caught = parse(['{"event":"audio_catch_up","frames":480,"rate":48000,'
                    '"events_lifetime":1,"frames_lifetime":480}'])
    for key in ("audio_playout_overflows", "audio_playout_underruns", "audio_trimmed_frames"):
        assert caught.metrics[key] == 0, (key, caught.metrics)


def test_collector_malformed_playout_records_are_unknown_not_invalid_telemetry() -> None:
    # #417 review: a missing, zero or negative underrun lifetime is unknown,
    # never a qualifying zero; and never global invalid telemetry (wired).
    for line in ('{"event":"audio_playout_underrun","late_ms":8.3}', UNDERRUN % 0, UNDERRUN % -1,
                 UNDERRUN % "true"):
        parser = parse([line])
        assert parser.metrics["audio_playout_underruns"] is None, (line, parser.metrics)
        assert parser.invalid_telemetry == [], (line, parser.invalid_telemetry)
        # Sticky: a later valid record does not restore a doubtful count.
        parser._consume(UNDERRUN % 2)
        assert parser.metrics["audio_playout_underruns"] is None, line
    parser = parse([TIMING % -5])
    assert parser.metrics["audio_trimmed_frames"] is None and parser.invalid_telemetry == []
    parser = parse(['{"event":"audio_stop_discarded","role":1,"chunks":"x"}'])
    assert parser.metrics["audio_stop_discarded_chunks"] is None
    assert parser.metrics["audio_stop_discards"] == 1 and parser.invalid_telemetry == []


def frozen_parser() -> collector.EventParser:
    parser = collector.EventParser()
    parser.cutoff_ns = 1_000
    parser.video_measurements.frozen = True  # the final poll, after the metrics froze
    return parser


def test_collector_after_cutoff_merges_peaks_and_never_invalidates() -> None:
    parser = frozen_parser()
    parser._consume('{"event":"audio_playout_underrun","underruns_lifetime":2,"emit_ns":900}')
    parser._consume('{"event":"media_timing","frames_trimmed":96,"emit_ns":950}')
    parser._consume('{"event":"audio_stop_discarded","role":null,"chunks":4,"emit_ns":2000}')
    assert parser.playout_late == {"audio_playout_underruns": 2, "audio_trimmed_frames": 96}
    assert parser.metrics["audio_stop_discards"] == 0  # the shutdown drain is after the window
    # #417 review: an in-window stop discard read only now makes the count
    # unknown (wireless BLOCKED) without touching invalid_telemetry (wired).
    parser._consume('{"event":"audio_stop_discarded","role":1,"chunks":1,"emit_ns":950}')
    assert {"audio_stop_discards", "audio_stop_discarded_chunks"} <= parser.playout_unknown
    assert parser.late_targets == set() and parser.invalid_telemetry == []
    parser._consume('{"event":"audio_playout_underrun","underruns_lifetime":-3,"emit_ns":960}')
    assert "audio_playout_underruns" in parser.playout_unknown
    unstamped = frozen_parser()
    unstamped._consume('{"event":"audio_playout_overflow","frames":1,"frames_lifetime":1}')
    assert unstamped.playout_unknown == {"audio_playout_overflows"} and unstamped.late_targets == set()


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} audio gate tests")
