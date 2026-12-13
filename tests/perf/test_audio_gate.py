#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_audio_gate.py
"""The per-transport audio gate (owner decision 2026-12-12, #186).

Wired keeps ``audio_latency_ms`` <= 200 ms. Wireless gates ``audio_latency_ms``
<= 300 ms, zero lost audio (``audio_loss_sources``: stall dropouts, unrecovered
stalls, catch-ups, playout overflows, stop discards, trimmed frames) and at
most 2 playout underruns per 7200 s, pro rata over the requested stage and
rounded up.

Wireless is judged from monotonic gate evidence (aa_audio_gate.Evidence): a
proven lower bound per counter from well-formed in-window records, plus
doubts. A proven FAIL can never be turned into BLOCKED or PASS by a later
missing, malformed or unknown record (#417 review round 3); none of it can
change a wired verdict.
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

LOSS = tuple(name for name, _ in gate.LOSS_COMPONENTS)
STALL_CATCH_UP = {"audio_stall_dropouts": 0, "audio_stall_dropped_chunks": 0, "audio_stall_unrecovered": 0,
                  "audio_catch_up_events": 0, "audio_catch_up_frames": 0, "audio_catch_up_ms": 0.0}


def evidence(uncertain: tuple[str, ...] = (), **proven: float) -> dict:
    values = {key: 0 for key in gate.EVIDENCE_KEYS}
    values.update(proven)
    return {"proven": values, "uncertain": list(uncertain)}


def capture(mode: str, seconds: int = 1800, *, audio_gate: object = None, **events: object) -> dict:
    raw = v3(seconds)
    raw["mode"] = mode
    raw["events"].update(STALL_CATCH_UP)
    raw["events"]["audio_gate"] = evidence() if audio_gate is None else audio_gate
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


def test_clause_is_monotonic_in_proven_breaches() -> None:
    assert gate.clause(0, False, 0) == 0
    assert gate.clause(0, True, 0) is None
    assert gate.clause(1, True, 0) == 1  # a proven breach outranks any doubt
    assert gate.clause(2, True, 1) == 2 and gate.clause(1, True, 1) is None
    assert gate.clause(300.5, True, 300.0) == 300.5
    # read_evidence validates once: malformed values are 0 and uncertain.
    proven, uncertain = gate.read_evidence(evidence(audio_stop_discards=-1, audio_latency_ms=float("nan")))
    assert proven["audio_stop_discards"] == 0 and {"audio_stop_discards", "audio_latency_ms"} <= uncertain
    proven, uncertain = gate.read_evidence(None)
    assert uncertain == set(gate.EVIDENCE_KEYS)
    assert gate.read_evidence({"proven": {}, "uncertain": ["bogus"]})[1] == set(gate.EVIDENCE_KEYS)


def test_latency_limit_is_per_transport() -> None:
    for mode, limit in (("wired", 200.0), ("wireless", 300.0)):
        ok = judged(capture(mode, audio_latency_ms=limit, audio_gate=evidence(audio_latency_ms=limit)))
        assert ok["verdict"] == "PASS", (mode, ok["violations"], ok["blocked_on"])
        assert ok["metrics"]["audio_latency_ms"]["budget_max"] == limit
        over = limit + 0.1
        bad = judged(capture(mode, audio_latency_ms=over, audio_gate=evidence(audio_latency_ms=over)))
        assert bad["verdict"] == "FAIL", (mode, bad["blocked_on"])
        found = violation(bad, "audio_latency_ms")
        assert found and f"exceeds the {mode} limit of {limit:g} ms" in found["detail"], found
    # The 2026-12-12 wireless figures fail wired but pass wireless.
    assert judged(capture("wired", audio_latency_ms=257.4))["verdict"] == "FAIL"
    assert judged(capture("wireless", audio_gate=evidence(audio_latency_ms=257.4)))["verdict"] == "PASS"


def test_each_wireless_clause_proven_breach_fails_whatever_else_is_unknown() -> None:
    # #417 review round 3, table-driven over every clause: a proven breach
    # FAILs even when every counter is also uncertain; the same counter only
    # uncertain BLOCKs; clean evidence PASSes.
    breaches = {name: (1, "audio_loss_sources") for name in LOSS}
    breaches["audio_trimmed_frames"] = (480, "audio_loss_sources")
    breaches[gate.UNDERRUNS] = (2, "audio_playout_underruns")  # allowance 1 at 1800 s
    breaches[gate.LATENESS] = (300.1, "audio_latency_ms")
    assert set(breaches) == set(gate.EVIDENCE_KEYS)
    for key, (value, metric) in breaches.items():
        for doubts in ((), (key,), gate.EVIDENCE_KEYS):
            doc = judged(capture("wireless", audio_gate=evidence(doubts, **{key: value})))
            assert doc["verdict"] == "FAIL", (key, doubts, doc["verdict"], doc["blocked_on"])
            assert violation(doc, metric), (key, doubts, doc["violations"])
        blocked = judged(capture("wireless", audio_gate=evidence((key,))))
        assert blocked["verdict"] == "BLOCKED" and metric in blocked["blocked_on"], (key, blocked["blocked_on"])
    clean = judged(capture("wireless"))
    assert clean["verdict"] == "PASS", (clean["violations"], clean["blocked_on"])
    assert clean["metrics"]["audio_loss_sources"] | {"note": None} == {
        "value": 0, "unit": "sources", "budget_max": 0.0, "gated": True, "status": "PASS", "note": None}


def test_loss_detail_names_each_source() -> None:
    for name, label in gate.LOSS_COMPONENTS:
        doc = judged(capture("wireless", audio_gate=evidence(("audio_catch_up_events",), **{name: 3})))
        found = violation(doc, "audio_loss_sources")
        assert found and "wireless allows none" in found["detail"], (name, found)
        expected = f"{label} at least 3" if name == "audio_catch_up_events" else f"{label} 3"
        assert expected in found["detail"], (name, found["detail"])


def test_wireless_underruns_within_the_pro_rata_allowance() -> None:
    for seconds, allowed in ((1800, 1), (7200, 2)):
        ok = judged(capture("wireless", seconds, audio_gate=evidence(audio_playout_underruns=allowed)))
        assert ok["verdict"] == "PASS", (seconds, ok["violations"], ok["blocked_on"])
        assert ok["metrics"]["audio_playout_underruns"]["budget_max"] == allowed
        bad = judged(capture("wireless", seconds, audio_gate=evidence(audio_playout_underruns=allowed + 1)))
        assert bad["verdict"] == "FAIL", (seconds, bad["blocked_on"])
        found = violation(bad, "audio_playout_underruns")
        assert found and f"wireless allows {allowed}" in found["detail"], found


def test_wired_verdict_ignores_the_gate_evidence_in_every_state() -> None:
    base = judged(capture("wired"))
    assert base["verdict"] == "PASS", (base["violations"], base["blocked_on"])
    for block in (evidence(gate.EVIDENCE_KEYS, audio_playout_underruns=5, audio_playout_overflows=1,
                           audio_trimmed_frames=9, audio_latency_ms=999.0),
                  evidence(gate.EVIDENCE_KEYS), {"proven": "x"}, None):
        raw = capture("wired")
        if block is None:
            del raw["events"]["audio_gate"]
        else:
            raw["events"]["audio_gate"] = block
        doc = judged(raw)
        assert doc["verdict"] == "PASS", (block, doc["violations"], doc["blocked_on"])
        assert doc["violations"] == base["violations"] and doc["blocked_on"] == base["blocked_on"]
        for key in ("audio_loss_sources", "audio_playout_underruns"):
            assert doc["metrics"][key]["gated"] is False, (key, doc["metrics"][key])
        assert doc["metrics"]["audio_latency_ms"] == base["metrics"]["audio_latency_ms"]


def test_wireless_capture_without_the_evidence_is_blocked_not_passed() -> None:
    raw = capture("wireless")
    del raw["events"]["audio_gate"]
    doc = judged(raw)
    assert doc["verdict"] == "BLOCKED", doc["verdict"]
    for key in ("audio_loss_sources", "audio_playout_underruns", "audio_latency_ms"):
        assert key in doc["blocked_on"], doc["blocked_on"]


# --- the collector ------------------------------------------------------------

def windowed(*, frozen: bool = False, cutoff: int | None = 1_000) -> collector.EventParser:
    parser = collector.EventParser()
    parser.cutoff_ns = cutoff
    parser.video_measurements.frozen = frozen  # True: the final poll, after the metrics froze
    return parser


def feed(parser: collector.EventParser, *records: str) -> dict:
    for record in records:
        parser._consume(record)
    return parser.gate_evidence()


def at(record: str, emit_ns: int | None) -> str:
    return record if emit_ns is None else record[:-1] + ',"emit_ns":%d}' % emit_ns


TIMING = '{"event":"media_timing","audio_latency_ms":%s,"frames_trimmed":%s}'
UNDERRUN = '{"event":"audio_playout_underrun","underruns_lifetime":%s,"late_ms":8.3,"depth_ms":120}'
BOUNDARY = at(TIMING % (1.0, 0), 1_100)
# Per evidence key: a well-formed in-window record proving it, and a doubtful
# record of the same kind (malformed value).
PROOF = {
    "audio_stall_dropouts": ('{"event":"audio_stall_bypass","phase":"begin","trigger":"write"}',
                             '{"event":"audio_stall_bypass","phase":"middle"}'),
    "audio_stall_unrecovered": ('{"event":"audio_stall_bypass","phase":"end","outcome":"reopen_failed","dropped":1}',
                                '{"event":"audio_stall_bypass","phase":"end"}'),
    "audio_catch_up_events": ('{"event":"audio_catch_up","frames":480,"rate":48000,"events_lifetime":1,"frames_lifetime":480}',
                              '{"event":"audio_catch_up","frames":480,"rate":48000,"events_lifetime":-1,"frames_lifetime":480}'),
    "audio_playout_overflows": ('{"event":"audio_playout_overflow","frames":96,"frames_lifetime":96,"depth_ms":400}', None),
    "audio_stop_discards": ('{"event":"audio_stop_discarded","role":1,"chunks":2}', None),
    "audio_trimmed_frames": (TIMING % (1.0, 480), TIMING % (1.0, -5)),
    gate.UNDERRUNS: (UNDERRUN % 2, UNDERRUN % 0),
    gate.LATENESS: (TIMING % (310.0, 0), TIMING % ('"x"', 0)),
}
LIMITS = {gate.UNDERRUNS: 1, gate.LATENESS: 300.0}  # 1800 s stage; loss: 0


def test_collector_proves_each_counter_and_doubts_never_lower_it() -> None:
    # Table over every evidence key: a proof read live, in the cutoff poll or
    # in the final poll (after the freeze) proves the same bound, and later
    # doubts - an unstamped record, a malformed one, a lost media record -
    # leave it proven (FAIL), never BLOCKED or PASS.
    assert set(PROOF) == set(gate.EVIDENCE_KEYS)
    for key, (proof, malformed) in PROOF.items():
        for frozen in (False, True):
            parser = windowed(frozen=frozen)
            found = feed(parser, at(proof, 950), BOUNDARY)
            proven = found["proven"][key]
            assert proven > LIMITS.get(key, 0), (key, frozen, found)
            doubts = [proof, '{"event":"media_telemetry_dropped","rate_limited":1,"backpressure":0}']
            if malformed:
                doubts.append(at(malformed, 960))
            found = feed(parser, *doubts)
            assert found["proven"][key] == proven and key in found["uncertain"], (key, found)
            doc = judged(capture("wireless", audio_gate=found))
            assert doc["verdict"] == "FAIL", (key, frozen, doc["verdict"], doc["blocked_on"])
            assert parser.invalid_telemetry == [] or key == gate.LATENESS, (key, parser.invalid_telemetry)
        # The same proof emitted after the window proves nothing.
        found = feed(windowed(), at(proof, 2_000), BOUNDARY)
        if key != "audio_trimmed_frames":  # a trim total there is the boundary reading itself
            assert found["proven"][key] == 0, (key, found)


def test_final_poll_stall_bypass_is_a_proven_loss() -> None:
    # #417 review round 3 (r4901768832): a bypass begin/end at 950/960 read in
    # the final poll after the freeze is a loss (FAIL), not invalid telemetry.
    parser = windowed(frozen=True)
    found = feed(parser, BOUNDARY,
                 at('{"event":"audio_stall_bypass","phase":"begin","trigger":"write"}', 950),
                 at('{"event":"audio_stall_bypass","phase":"end","outcome":"write_returned","dropped":1}', 960))
    assert found["proven"]["audio_stall_dropouts"] == 1, found
    doc = judged(capture("wireless", audio_gate=found))
    assert doc["verdict"] == "FAIL" and violation(doc, "audio_loss_sources"), doc["blocked_on"]


def test_proven_underrun_breach_survives_a_doubtful_underrun_record() -> None:
    # #417 review round 3 (r4901768833): lifetime 2 on an 1800 s stage proves
    # a breach; a later invalid or unstamped underrun record cannot erase it.
    for doubtful in (at(UNDERRUN % -1, 970), UNDERRUN % 3):
        found = feed(windowed(), BOUNDARY, at(UNDERRUN % 2, 950), doubtful)
        assert found["proven"][gate.UNDERRUNS] == 2 and gate.UNDERRUNS in found["uncertain"], found
        doc = judged(capture("wireless", audio_gate=found))
        assert doc["verdict"] == "FAIL" and violation(doc, "audio_playout_underruns"), doc["blocked_on"]
    # Within the allowance an uncertain count still blocks.
    found = feed(windowed(), BOUNDARY, at(UNDERRUN % 1, 950), at(UNDERRUN % 0, 960))
    doc = judged(capture("wireless", audio_gate=found))
    assert doc["verdict"] == "BLOCKED" and "audio_playout_underruns" in doc["blocked_on"], doc["blocked_on"]


def test_zero_trims_need_a_reading_at_or_after_the_window_end() -> None:
    # media_timing is periodic (every 50 chunks): zero trims are certified only
    # by the lifetime total emitted at or after the window end.
    tail = feed(windowed(), at(TIMING % (1.0, 0), 900), at(TIMING % (1.0, 480), 1_100))
    assert tail["proven"]["audio_trimmed_frames"] == 480, tail
    none = feed(windowed(), at(TIMING % (1.0, 0), 900))
    assert none["proven"]["audio_trimmed_frames"] == 0 and "audio_trimmed_frames" in none["uncertain"]
    clean = feed(windowed(frozen=True), at(TIMING % (1.0, 0), 900), at(TIMING % (1.0, 0), 1_050),
                 at(TIMING % (1.0, 96), 9_000))  # a trim long after the window: the earliest reading counts
    assert clean["proven"]["audio_trimmed_frames"] == 0 and "audio_trimmed_frames" not in clean["uncertain"]
    # Neon review of 33a2cd67: the boundary is inclusive - a reading stamped
    # exactly at the cutoff certifies (and also counts inside the window).
    exact = feed(windowed(), IN_WINDOW_LATENESS, at(TIMING % (1.0, 0), 1_000))
    assert exact["uncertain"] == [] and exact["proven"]["audio_trimmed_frames"] == 0, exact
    exact = feed(windowed(), IN_WINDOW_LATENESS, at(TIMING % (1.0, 48), 1_000), at(TIMING % (1.0, 96), 1_001))
    assert exact["proven"]["audio_trimmed_frames"] == 48, exact  # the earliest reading at or after the end
    doc = judged(capture("wireless", audio_gate=none))
    assert doc["verdict"] == "BLOCKED" and "audio_loss_sources" in doc["blocked_on"], doc["blocked_on"]
    assert judged(capture("wired", audio_gate=none))["verdict"] == "PASS"


METRIC = {**{name: "audio_loss_sources" for name in LOSS}, gate.UNDERRUNS: "audio_playout_underruns",
          gate.LATENESS: "audio_latency_ms"}
IN_WINDOW_LATENESS = at(TIMING % (120.0, 0), 900)


def test_every_key_starts_unobserved_and_blocks_without_an_observation() -> None:
    # #417 review round 4: a clause passes only on positive evidence. Every
    # key starts uncertain; lateness is observed by an in-window lateness
    # record, the loss counters and underruns by the window-end reading.
    assert gate.Evidence().uncertain == set(gate.EVIDENCE_KEYS)
    assert feed(windowed())["uncertain"] == sorted(gate.EVIDENCE_KEYS)  # nothing read at all
    full = feed(windowed(), IN_WINDOW_LATENESS, BOUNDARY)
    assert full["uncertain"] == [], full
    assert judged(capture("wireless", audio_gate=full))["verdict"] == "PASS"
    for key in gate.EVIDENCE_KEYS:
        # Drop only the observation this key depends on.
        records = [BOUNDARY] if key == gate.LATENESS else [IN_WINDOW_LATENESS]
        found = feed(windowed(), *records)
        assert key in found["uncertain"] and found["proven"][key] == 0, (key, found)
        doc = judged(capture("wireless", audio_gate=found))
        assert doc["verdict"] == "BLOCKED" and METRIC[key] in doc["blocked_on"], (key, doc["blocked_on"])
        assert judged(capture("wired", audio_gate=found))["verdict"] == "PASS", key
    # A post-window lateness value does not observe the window.
    late_only = feed(windowed(), BOUNDARY, at(TIMING % (50.0, 0), 1_200))
    assert gate.LATENESS in late_only["uncertain"]


def test_clean_run_evidence_passes_and_counts_live_records() -> None:
    parser = windowed(cutoff=None)
    found = feed(parser, at(UNDERRUN % 1, 100), at(TIMING % (120.5, 0), 200), at(TIMING % (248.0, 0), 300))
    assert found["proven"][gate.UNDERRUNS] == 1 and found["proven"][gate.LATENESS] == 248.0
    # Lateness is observed; the rest waits for the window-end reading.
    assert gate.LATENESS not in found["uncertain"] and parser.invalid_telemetry == []
    assert set(found["uncertain"]) == set(gate.EVIDENCE_KEYS) - {gate.LATENESS}, found
    parser.cutoff_ns = 10**18  # the window closes after everything was read
    found = feed(parser, at(TIMING % (1.0, 0), 10**18 + 1))
    doc = judged(capture("wireless", audio_gate=found))
    assert doc["verdict"] == "PASS", (doc["violations"], doc["blocked_on"])


def test_unstamped_records_before_the_cutoff_are_doubt_not_proof() -> None:
    # #417 review round 5: during live polling (no cutoff yet) an unstamped
    # record cannot be placed in the window, so it only adds doubt.
    for key, record in ((gate.LATENESS, TIMING % (120.0, 0)), (gate.UNDERRUNS, UNDERRUN % 1),
                        ("audio_playout_overflows", PROOF["audio_playout_overflows"][0])):
        parser = windowed(cutoff=None)
        parser._consume(record)
        parser.cutoff_ns = 1_000  # the window closes; the boundary reading arrives
        found = feed(parser, IN_WINDOW_LATENESS if key != gate.LATENESS else BOUNDARY, BOUNDARY)
        assert key in found["uncertain"] and found["proven"][key] == 0, (key, found)
        doc = judged(capture("wireless", audio_gate=found))
        assert doc["verdict"] == "BLOCKED" and METRIC[key] in doc["blocked_on"], (key, doc["blocked_on"])
    # A stamped proof after an unstamped repeat still fails: doubt never lowers it.
    parser = windowed(cutoff=None)
    found = feed(parser, at(UNDERRUN % 2, 100), UNDERRUN % 2)
    assert found["proven"][gate.UNDERRUNS] == 2 and gate.UNDERRUNS in found["uncertain"]


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} audio gate tests")
