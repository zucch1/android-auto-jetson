#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Task-32 perf reporter: turn a raw capture into a validated result document.

Stdlib only. The capture (produced live by ``tools/perf/aa-projection-collect.py``
on the target, or supplied by a fixture) holds time-series samples plus
event-derived observations. This reporter:

* computes every observable metric (receiver RSS peak/mean, sustained and peak
  CPU, RSS growth, A/V sync, audio latency, frame drops, decode and IPC timing,
  thermal state),
* compares each *gated* metric against the CONTRACTUAL budgets (fixed here and
  in the schema; never weakened, never hidden),
* fails closed: an unavailable gated metric yields BLOCKED, a measured budget
  miss yields FAIL and a non-zero exit,
* enforces the plan-mandated provenance contract: ``package_digest`` is forced
  to ``null`` and ``equivalence_status`` to ``"provisional"``; a capture that
  claims otherwise is rejected,
* records ``helper_rss_mb`` as ``null`` (the wired path does not require the
  helper before todo 34); a non-null value is rejected,
* validates the document it produced against its version's schema before
  writing it, so the tool can never emit an off-schema document.

Versions (#137): a capture ``aa-projection-perf-capture/2`` reports to an
``aa-projection-perf/2`` result under the historical budgets (``BUDGETS_V2``:
A/V max <= 50 ms), byte-for-byte the contract it was measured under, so history
is never reinterpreted. A capture ``/3`` (with ``av_series``) reports to an
``aa-projection-perf/3`` result under ``BUDGETS``: the signed A/V contract of
tools/perf/aa_av_contract.py over the replayed active window, and, live, the
moving-map workload.

Exit: 0 PASS, 1 FAIL (budget violation), 3 BLOCKED (prerequisite/metric
unavailable), 2 usage or I/O error, 4 internal contract violation.
"""
from __future__ import annotations

# allow: SIZE_OK -- Existing single-file result CLI contract; preserve lifecycle/budget semantics in this scoped policy change.

import argparse
import json
import math
import re
import sys
from datetime import datetime, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aa_perf_schema  # noqa: E402
import aa_transport as transport  # noqa: E402
import aa_av_contract as av_contract  # noqa: E402
import aa_av_same_content as av_same_content  # noqa: E402
import aa_audio_gate as audio_gate  # noqa: E402
import aa_video_pacing as video_pacing  # noqa: E402
import aa_video_setup as video_setup  # noqa: E402
from aa_moving_map import MAX_DRAG_GAP_S, MIN_DRAG_RATE_HZ, cleanup_gaps, max_drag_gap_s  # noqa: E402
from aa_measurement_coverage import (
    CoverageError, Window, coverage_gaps, coverage_to_json, parse_capture, reduce_capture, thermal_policy_option,
)
from aa_projection_collect import CAPTURE_SCHEMA, ProjectionProgress
from aa_build_guard import is_optimized

TASK = "32. Measure wired performance and two-hour soak"
SCHEMA_VERSION = "aa-projection-perf/4"
# Historical captures replay under their own contracts.
SCHEMA_VERSION_V3 = "aa-projection-perf/3"
CAPTURE_SCHEMA_V3 = "aa-projection-perf-capture/3"
SCHEMA_VERSION_V2 = "aa-projection-perf/2"
CAPTURE_SCHEMA_V2 = "aa-projection-perf-capture/2"
RESULT_FOR_CAPTURE = {CAPTURE_SCHEMA_V2: SCHEMA_VERSION_V2, CAPTURE_SCHEMA_V3: SCHEMA_VERSION_V3,
                      CAPTURE_SCHEMA: SCHEMA_VERSION}
# Marker recorded on a run the build guard admitted only through its debugging
# override: the measured values stay visible, the run is never a PASS.
NOT_QUALIFYING_UNOPTIMIZED = "NOT_QUALIFYING: unoptimized_build"
EVENT_METRICS = ("frame_drops", "decode_p50_ms", "decode_p95_ms", "decode_fps",
                 "decode_frames", "ipc_throughput_mbps", "ipc_p95_added_latency_ms")

# Contractual budgets (plan "Contract budgets" line + task-32 acceptance).
# Do NOT edit to make a run pass.
# The signed A/V contract uses the soak rate rule (owner decision 2026-11-17): at most one pair
# over 90 ms per 1800 s of active window, none over 150 ms.
BUDGETS = {
    "receiver_rss_mb_max": 250.0,
    "receiver_cpu_pct_one_core_max": 50.0,
    "av_window_mean_abs_ms_max": av_contract.AV_MEAN_MAX_ABS_MS,
    "av_p99_abs_ms_max": av_contract.AV_P99_ABS_MAX_MS,
    "av_excursion_ms": av_contract.AV_SOAK_EXCURSION_MS,
    "av_excursions_per_s": av_contract.AV_SOAK_EXCURSIONS_PER_S,
    "av_hard_cap_ms": av_contract.AV_SOAK_HARD_CAP_MS,
    "av_coverage_pct_min": av_contract.AV_COVERAGE_MIN * 100,
    "audio_latency_ms_max": audio_gate.AUDIO_LATENCY_MS_MAX["wired"],
    # Wireless audio gate (owner decision 2026-12-12, #186; aa_audio_gate.py):
    # its own lateness limit, zero lost audio and a pro-rata underrun allowance.
    "audio_latency_ms_max_wireless": audio_gate.AUDIO_LATENCY_MS_MAX["wireless"],
    "audio_loss_sources_max": audio_gate.AUDIO_LOSS_SOURCES_MAX,
    "audio_playout_underruns_per_7200s": audio_gate.UNDERRUNS_PER_PERIOD,
    "rss_growth_pct_max": 10.0,  # strict: growth must be < 10 %
    "crashes_max": 0,
    "helper_rss_mb_max": 32.0,
}
BUDGETS_V4 = {**BUDGETS, "av_same_content_abs_ms_max": av_same_content.SAME_CONTENT_MAX_ABS_MS,
              "av_same_content_coverage_pct_min": av_same_content.WINDOW_COVERAGE_MIN * 100}
# The historical v2 contract, applied only to v2 captures (never edit).
BUDGETS_V2 = {
    "receiver_rss_mb_max": 250.0,
    "receiver_cpu_pct_one_core_max": 50.0,
    "av_sync_ms_max": 50.0,
    "audio_latency_ms_max": 200.0,
    "rss_growth_pct_max": 10.0,  # strict: growth must be < 10 %
    "crashes_max": 0,
    "helper_rss_mb_max": 32.0,
}

# Rewrite note carried on the decode metrics: the <=33 ms p95 budget is
# WITHDRAWN (task-9 owner sign-off). The tool measures decode timing but never
# gates it and never asserts the withdrawn budget.
DECODE_NOTE = "informational only; p95 <=33 ms budget WITHDRAWN by task-9 owner sign-off"


class ContractError(RuntimeError):
    """The capture violates a plan-mandated contract; fail closed (exit 4)."""


def _as_float(value: object) -> float | None:
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ContractError(f"expected a number or null, got {value!r}")
    try:
        number = float(value)
    except OverflowError:
        return None
    return number if math.isfinite(number) else None


def _as_int(value: object) -> int | None:
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, int):
        raise ContractError(f"expected an integer or null, got {value!r}")
    return value


CATCH_UP_METRICS = ("audio_catch_up_events", "audio_catch_up_frames", "audio_catch_up_ms")


def _catch_up_metrics(events: dict) -> dict:
    """Informational catch-up loss (#154), never gated and never a stall dropout.

    A receiver with catch-up enabled drops a placement backlog past its catch-up
    watermark in one run (``audio_catch_up``); the A/V metrics cannot see it
    (they measure from the placed slot), so the loss is reported on its own.
    A v3 capture recorded before the event existed carries none of the three
    keys and reports null; so does one whose collector could not establish
    the totals (a malformed record, or a media_telemetry_dropped notice after
    the newest catch-up record). A capture carrying only some keys, mixed null
    and non-null values, non-finite ms, or values that are negative or disagree
    about whether any catch-up happened, is malformed.
    """
    present = [name in events for name in CATCH_UP_METRICS]
    if any(present) and not all(present):
        raise ContractError("capture.events must carry all or none of " + ", ".join(CATCH_UP_METRICS))
    count = _as_int(events.get("audio_catch_up_events"))
    frames = _as_int(events.get("audio_catch_up_frames"))
    raw_duration = events.get("audio_catch_up_ms")
    duration = _as_float(raw_duration)
    if raw_duration is not None and duration is None:
        raise ContractError("audio_catch_up_ms must be a finite number or null")
    values = (count, frames, duration)
    if any(value is None for value in values) and not all(value is None for value in values):
        raise ContractError("catch-up events, frames and ms must all be null or all present")
    if any(value is not None and value < 0 for value in values):
        raise ContractError("catch-up counters must be nonnegative")
    if None not in values and len({value == 0 for value in values}) != 1:
        raise ContractError("catch-up events, frames and ms must agree on whether any catch-up happened")
    return {
        "audio_catch_up_events": _metric(
            count, "events",
            note="audio_catch_up events (#154): render steps that dropped a placement backlog past "
                 "the 90 ms catch-up watermark; not sink stalls, so never in audio_stall_*; null "
                 "when dropped media telemetry left the totals unconfirmed",
        ),
        "audio_catch_up_frames": _metric(
            frames, "frames",
            note="output-rate frames catch-up dropped beyond the ordinary bounded (5 ms per run) "
                 "drift trim; each run's ordinary drift-trim allowance is not included",
        ),
        "audio_catch_up_ms": _metric(
            duration, "ms",
            note="audio_catch_up_frames as audio duration at the logged output rate: audio the "
                 "phone sent that is never played, invisible to the A/V metrics",
        ),
    }


def _audio_playout_metrics(events: dict, *, mode: str,
                           requested_seconds: float | None) -> tuple[dict, dict[str, str]]:
    """The wireless audio gate's loss and underrun clauses (#186, owner 2026-12-12).

    Judged from the capture's ``audio_gate`` evidence (aa_audio_gate.Evidence,
    validated once by read_evidence): per counter a proven lower bound and
    whether a doubtful record left it uncertain. Every clause uses
    aa_audio_gate.clause, so a proven breach fails whatever else is unknown
    (#417 review round 3). ``audio_loss_sources`` counts loss components
    proven nonzero: sink-stall dropouts and unrecovered stalls, catch-ups,
    playout overflows, stop discards and trimmed frames.
    ``audio_playout_underruns`` must stay within 2 per 7200 s, pro rata over the
    requested stage, rounded up. Gated on wireless; informational on wired,
    where nothing here can change the verdict, BLOCKED included. A capture
    without the evidence (recorded before it existed) is all uncertain.
    """
    gated = mode in audio_gate.STRICT_PLAYOUT_MODES
    proven, uncertain = audio_gate.read_evidence(events.get("audio_gate"))
    sources, breakdown = audio_gate.loss_clause(proven, uncertain)
    allowance = audio_gate.underrun_allowance(requested_seconds or 0.0)
    underruns = audio_gate.clause(proven[audio_gate.UNDERRUNS], audio_gate.UNDERRUNS in uncertain,
                                  allowance)
    rule = (f"at most {audio_gate.UNDERRUNS_PER_PERIOD} per {audio_gate.UNDERRUN_PERIOD_S:g} s, "
            "pro rata over the requested stage, rounded up")
    scope = "gated on wireless" if gated else "informational on wired"

    def component(name: str) -> int | None:
        # A proven loss is shown even when uncertain (a lower bound); a clean
        # but uncertain component is unknown.
        return audio_gate.clause(proven[name], name in uncertain, 0)  # type: ignore[return-value]

    metrics = {
        "audio_playout_overflows": _metric(
            component("audio_playout_overflows"), "events",
            note="audio_playout_overflow records: lossless playout hit its emergency bound and "
                 f"cut phone audio; a loss source ({scope})"),
        "audio_stop_discards": _metric(
            component("audio_stop_discards"), "events",
            note="audio_stop_discarded records in the window: queued chunks dropped when a role or "
                 f"the worker stopped; a loss source ({scope})"),
        "audio_trimmed_frames": _metric(
            component("audio_trimmed_frames"), "frames",
            note="media_timing frames_trimmed lifetime total, certified at the window end: drift "
                 f"head trims (legacy arrival model) and overflow cuts; a loss source ({scope})"),
        "audio_loss_sources": _metric(
            sources, "sources", budget_max=float(audio_gate.AUDIO_LOSS_SOURCES_MAX) if gated else None,
            gated=gated,
            note=("loss components proven to have lost phone audio (" + breakdown + "); a proven "
                  "loss fails even with others unknown; zero needs every one known; "
                  + ("wireless allows none" if gated else "informational on wired")),
        ),
        "audio_playout_underruns": _metric(
            underruns, "events", budget_max=float(allowance) if gated else None, gated=gated,
            note=("playout re-anchors after a late chunk (silence, no audio lost); proven "
                  f"{proven[audio_gate.UNDERRUNS]}"
                  + (" (uncertain)" if audio_gate.UNDERRUNS in uncertain else "") + "; "
                  + (f"wireless allows {allowance} ({rule})" if gated else "informational on wired")),
        ),
    }
    details = {
        "audio_loss_sources": (f"lost audio from {sources} source(s) ({breakdown}); "
                               "wireless allows none"),
        "audio_playout_underruns": (f"{underruns} playout underrun(s) in a {requested_seconds or 0:g} s "
                                    f"stage; wireless allows {allowance} ({rule})"),
    }
    return metrics, details


def _metric(
    value: float | None,
    unit: str,
    *,
    budget_max: float | None = None,
    budget_min: float | None = None,
    op: str = "le",
    gated: bool = False,
    status: str | None = None,
    note: str | None = None,
) -> dict:
    if value is not None and not math.isfinite(value):
        value = None
    if status is None:
        if not gated:
            status = "INFORMATIONAL"
        elif value is None:
            status = "UNAVAILABLE"
        else:
            if op == "ge":
                failed = value < budget_min
            else:
                failed = value > budget_max if op == "le" else value >= budget_max
            status = "FAIL" if failed else "PASS"
    entry: dict = {
        "value": value,
        "unit": unit,
        "budget_max": budget_max,
        "gated": gated,
        "status": status,
    }
    if budget_min is not None:
        entry["budget_min"] = budget_min
    if op != "le":
        entry["op"] = op
    if note is not None:
        entry["note"] = note
    return entry


def _load_logged_progress(capture: dict) -> dict[int, dict[str, dict]]:
    """Load persisted receiver-log evidence keyed by sample t_ns.

    Backward compatible with pre-#90 captures (no ``interference`` or
    ``progress_evidence``) and initial #90 captures (evidence only inside
    ``interference[*].logged_progress``).
    """
    raw_interference = capture.get("interference", [])
    if not isinstance(raw_interference, list) or any(not isinstance(item, dict)
                                                     for item in raw_interference):
        raise ContractError("capture.interference must be an array of objects")
    logged_by_ns: dict[int, dict[str, dict]] = {}
    for item in raw_interference:
        stamp = item.get("t_ns")
        logged = item.get("logged_progress")
        if type(stamp) is int and isinstance(logged, dict):
            logged_by_ns[stamp] = logged
    if "progress_evidence" in capture:
        raw_evidence = capture["progress_evidence"]
        if not isinstance(raw_evidence, list) or any(not isinstance(item, dict)
                                                     for item in raw_evidence):
            raise ContractError("capture.progress_evidence must be an array of objects")
        seen: set[int] = set()
        for item in raw_evidence:
            stamp = item.get("t_ns")
            logged = item.get("logged_progress")
            if (set(item) != {"t_ns", "logged_progress"}
                    or type(stamp) is not int or stamp < 0 or not isinstance(logged, dict)):
                raise ContractError(
                    "capture.progress_evidence entries must have nonnegative int t_ns and object logged_progress"
                )
            if stamp in seen:
                raise ContractError(f"duplicate t_ns in capture.progress_evidence: {stamp}")
            seen.add(stamp)
            logged_by_ns[stamp] = logged
    return logged_by_ns


def _build_record(capture: dict) -> dict:
    """The capture's build provenance, normalised for the result document.

    Older captures carry no ``build`` block: they report an unknown type and no
    build directory, never an assumed optimized build.
    """
    raw = capture.get("build")
    if raw is None:
        raw = {}
    if not isinstance(raw, dict):
        raise ContractError("capture.build must be an object")
    build_type = raw.get("build_type")
    if build_type is not None and not isinstance(build_type, str):
        raise ContractError("capture.build.build_type must be a string or null")
    build_dir = raw.get("build_dir")
    if build_dir is not None and not isinstance(build_dir, str):
        raise ContractError("capture.build.build_dir must be a string or null")
    allow_unoptimized = raw.get("allow_unoptimized_build", False)
    if not isinstance(allow_unoptimized, bool):
        raise ContractError("capture.build.allow_unoptimized_build must be a boolean")
    verified_on = raw.get("verified_on") or ("target" if build_dir else "none")
    if verified_on not in ("target", "host", "none"):
        raise ContractError("capture.build.verified_on must be target, host or none")
    binaries = raw.get("binaries") or {}
    if not isinstance(binaries, dict):
        raise ContractError("capture.build.binaries must be an object")
    record = {
        "build_type": build_type,
        "build_dir": build_dir,
        "allow_unoptimized_build": allow_unoptimized,
        "verified_on": verified_on,
        "non_qualifying": None,
    }
    if binaries:
        record["binaries"] = binaries
    return record


def build_result(capture: dict, *, duration_requested: str | None, now: str,
                 capture_path: str | None, capture_sha256: str | None,
                 provenance_override: dict | None = None,
                 blocked_on_override: str | None = None,
                 requested_setup: str | None = None) -> dict:
    if not isinstance(capture, dict):
        raise ContractError("capture must be a JSON object")
    if capture.get("schema") not in RESULT_FOR_CAPTURE:
        raise ContractError(f"unexpected capture schema: {capture.get('schema')!r}")
    version4 = capture["schema"] == CAPTURE_SCHEMA
    signed_contract = capture["schema"] != CAPTURE_SCHEMA_V2
    if signed_contract and isinstance(capture.get("events"), dict):
        raw_catch_up_ms = capture["events"].get("audio_catch_up_ms")
        if (isinstance(raw_catch_up_ms, (int, float)) and not isinstance(raw_catch_up_ms, bool)
                and not math.isfinite(raw_catch_up_ms)):
            raise ContractError("audio_catch_up_ms must be a finite number or null")
    budgets = BUDGETS_V4 if version4 else BUDGETS if signed_contract else BUDGETS_V2
    evidence = parse_capture(capture)
    has_video_pacing = "video_pacing" in capture
    raw_video_pacing = capture.get("video_pacing")
    capture_for_checks = (
        {k: v for k, v in capture.items() if k != "video_pacing"} if has_video_pacing else capture
    )
    raw_same_content = capture.get("av_same_content_series")
    capture, numeric_errors = aa_perf_schema.finite_numbers(capture_for_checks)
    # Only moving-map soak captures (v3 onward) may be wireless; older ones are wired.
    modes = ("wired", "wireless") if signed_contract else ("wired",)
    if capture.get("mode") not in modes:
        raise ContractError(f"capture mode must be one of {modes}, got {capture.get('mode')!r}")

    crashes = _as_int(capture.get("crashes"))
    if crashes is not None and crashes < 0:
        raise ContractError("crashes must be nonnegative")
    samples = evidence.samples
    progress = ProjectionProgress.replay(samples, _load_logged_progress(capture))
    if capture.get("display_survived") is True:
        progress.judge_display_log(samples, capture.get("display_log_blocked_ns"))
    window = (Window(progress.started_ns, progress.last_ns)
              if progress.started_ns is not None else None)
    reduced = reduce_capture(evidence, window)
    values = reduced.metrics
    duration_seconds = progress.seconds
    active_assertion = _as_float(capture.get("active_projection_seconds"))
    coverage_missing = list(coverage_gaps(reduced.measurement_coverage, active_assertion))

    events = capture.get("events") or {}
    if not isinstance(events, dict):
        raise ContractError("capture.events must be an object")
    if any(name in events for name in EVENT_METRICS if name != "frame_drops"):
        raise ContractError("v2 video metrics must be derived exclusively from video_evidence")
    helper_rss = events.get("helper_rss_mb")
    if helper_rss is not None:
        raise ContractError(
            "helper_rss_mb must be null on the wired path until todo 34 (plan-mandated)"
        )

    latency_limit = (budgets["audio_latency_ms_max_wireless"]
                     if signed_contract and capture["mode"] == "wireless" else budgets["audio_latency_ms_max"])
    # Verdict text for a violation, where the generic budget line says too little.
    details: dict[str, str] = {}
    thermal_state = ({"peak_c": reduced.thermal_state.peak_c,
                      "zones": [{"zone": zone.zone, "temp_c": zone.temp_c}
                                for zone in reduced.thermal_state.zones]}
                     if reduced.thermal_state else None)

    metrics = {
        "receiver_rss_peak_mb": _metric(
            values["receiver_rss_peak_mb"], "MB", budget_max=budgets["receiver_rss_mb_max"], gated=True
        ),
        "receiver_rss_mean_mb": _metric(values["receiver_rss_mean_mb"], "MB"),
        "receiver_cpu_sustained_pct_one_core": _metric(
            values["receiver_cpu_sustained_pct_one_core"], "% of one core",
            budget_max=budgets["receiver_cpu_pct_one_core_max"], gated=True,
        ),
        "receiver_cpu_peak_pct_one_core": _metric(values["receiver_cpu_peak_pct_one_core"], "% of one core"),
        "rss_growth_pct": _metric(
            values["rss_growth_pct"], "%", budget_max=budgets["rss_growth_pct_max"], op="lt", gated=True
        ),
        "av_sync_ms": (_metric(
            _as_float(events.get("av_sync_ms")), "ms", budget_max=budgets["av_sync_ms_max"],
            gated=True,
        ) if not signed_contract else _metric(
            _as_float(events.get("av_sync_ms")), "ms",
            note="run-cumulative max |skew| through the measurement cutoff; v3 gates the "
                 "signed contract (av_window_mean_abs_ms, av_p99_abs_ms, av_excursions, av_hard_cap_pairs, "
                 "av_coverage_pct) instead")),
        "audio_latency_ms": _metric(
            _as_float(events.get("audio_latency_ms")), "ms",
            budget_max=latency_limit, gated=True,
            note=f"lifetime max write lateness; {capture['mode']} limit {latency_limit:g} ms",
        ),
        "audio_scheduling_skew_ms": _metric(
            _as_float(events.get("audio_scheduling_skew_ms")), "ms",
            note="audio write completion minus scheduled audio presentation; not A/V sync",
        ),
        "helper_rss_mb": _metric(None, "MB", budget_max=budgets["helper_rss_mb_max"],
                                 status="NOT_REQUIRED",
                                 note="wired path does not require the helper before todo 34"),
        "frame_drops": _metric(_as_int(events.get("frame_drops")), "frames"),
        "audio_stall_dropouts": _metric(
            _as_int(events.get("audio_stall_dropouts")), "events",
            note="audio sink stalls survived by dropping audio (#60); each is an audible gap",
        ),
        "audio_stall_dropped_chunks": _metric(
            _as_int(events.get("audio_stall_dropped_chunks")), "chunks",
            note="phone audio chunks dropped or partly cut while the sink was stalled, survived "
                 "or not; excludes in-flight chunks the blocked write fully delivered",
        ),
        "audio_stall_unrecovered": _metric(
            _as_int(events.get("audio_stall_unrecovered")), "events",
            note="sink stalls whose recovery failed, was stopped, or had not ended (#60)",
        ),
        "decode_p50_ms": _metric(values["decode_p50_ms"], "ms", note=DECODE_NOTE),
        "decode_p95_ms": _metric(values["decode_p95_ms"], "ms", note=DECODE_NOTE),
        "decode_fps": _metric(values["decode_fps"], "fps", note=DECODE_NOTE),
        "decode_frames": _metric(values["decode_frames"], "frames", note=DECODE_NOTE),
        "ipc_throughput_mbps": _metric(values["ipc_throughput_mbps"], "Mbps"),
        "ipc_p95_added_latency_ms": _metric(
            values["ipc_p95_added_latency_ms"], "ms"
        ),
        "thermal_peak_c": _metric(values["thermal_peak_c"], "C"),
    }

    if signed_contract:
        metrics.update(_catch_up_metrics(events))
        audio_metrics, audio_details = _audio_playout_metrics(
            events, mode=capture["mode"], requested_seconds=_as_float(capture.get("duration_seconds")))
        if capture["mode"] in audio_gate.STRICT_PLAYOUT_MODES:
            # Wireless lateness is judged from the monotonic gate evidence too:
            # a proven breach fails whatever is unknown (#417 review round 3).
            proven, uncertain = audio_gate.read_evidence(events.get("audio_gate"))
            metrics["audio_latency_ms"] = _metric(
                audio_gate.clause(proven[audio_gate.LATENESS], audio_gate.LATENESS in uncertain,
                                  latency_limit), "ms",
                budget_max=latency_limit, gated=True,
                note=f"lifetime max write lateness; wireless limit {latency_limit:g} ms; proven "
                     f"peak {proven[audio_gate.LATENESS]:g} ms"
                     + (" (uncertain)" if audio_gate.LATENESS in uncertain else ""))
        metrics.update(audio_metrics)
        details.update(audio_details)

    av_block = same_block = None
    if signed_contract:
        av_block, av_metrics, pairs = _signed_av(capture, window, invalid=(
            "av_sync_ms" in (capture.get("invalid_telemetry") or [])))
        metrics.update(av_metrics)
    if version4:
        same_block, metrics["av_same_content"] = _same_content(
            raw_same_content, window, pairs, capture.get("invalid_telemetry") or [])

    # Violations + verdict. A measured violation is a definite FAIL; an
    # unavailable gated metric is BLOCKED (never a pass).
    violations: list[dict] = []
    unavailable: list[str] = []
    for name, entry in metrics.items():
        if not entry["gated"]:
            continue
        if entry["value"] is None:
            unavailable.append(name)
        elif entry["status"] == "FAIL":
            bound = entry["budget_min"] if entry.get("op") == "ge" else entry["budget_max"]
            if name == "audio_latency_ms":
                details[name] = (f"lifetime max write lateness {entry['value']:g} ms exceeds the "
                                 f"{capture['mode']} limit of {bound:g} ms")
            violations.append(
                {
                    "metric": name,
                    "value": entry["value"],
                    "budget_max": bound,
                    "detail": details.get(name) or f"{entry['value']} {entry['unit']} violates budget "
                    f"{bound} ({entry.get('op', 'le')})",
                }
            )
    if crashes is None:
        unavailable.append("crashes")
    elif crashes > budgets["crashes_max"]:
        violations.append(
            {
                "metric": "crashes",
                "value": float(crashes),
                "budget_max": float(budgets["crashes_max"]),
                "detail": f"{crashes} crash(es); budget is {budgets['crashes_max']}",
            }
        )

    origin = capture.get("measurement_origin", "offline")
    if origin not in ("live", "offline"):
        raise ContractError("measurement_origin must be live or offline")
    run_status = {name: capture.get(name) for name in
                  ("early_exit", "receiver_exit_code", "receiver_stopped_by_collector",
                   "display_survived", "display_exit_code", "display_connected", "terminal_errors")}
    run_status.update({name: events.get(name) for name in
                        ("startup_ms", "video_units", "audio_chunks")})
    run_status.update(active_projection_seconds=progress.seconds if window else None,
                      startup_wait_seconds=progress.started_ns / 1e9
                      if progress.started_ns is not None else None,
                      projection_failure=progress.failure)
    if signed_contract:
        # Build/compiler processes the collector saw on the target during the
        # stage (#137); null when the capture carries no watch at all.
        builds_seen = capture.get("concurrent_builds")
        run_status["concurrent_builds"] = (
            [{"t_s": item["t_ns"] / 1e9, "processes": [str(p) for p in item["processes"]]}
             for item in builds_seen]
            if isinstance(builds_seen, list) and all(
                isinstance(item, dict) and isinstance(item.get("t_ns"), int)
                and isinstance(item.get("processes"), list) for item in builds_seen)
            else None)
    if progress.interferences:
        # Shown beside the coverage result: a gap over 10 s is why coverage:sampling
        # fails. Omitted when empty so uninterrupted results are unchanged.
        run_status["interference"] = progress.interferences
    run_failures = []
    if run_status["early_exit"]:
        run_failures.append("early_exit")
    if run_status["receiver_exit_code"] not in (None, 0):
        run_failures.append("receiver_exit_code")
    if run_status["display_survived"] is False:
        run_failures.append("display_survived")
    if run_status["display_exit_code"] is not None and (
        type(run_status["display_exit_code"]) is not int or run_status["display_exit_code"] != 0
    ):
        run_failures.append("display_exit_code")
    if run_status["display_connected"] is False:
        run_failures.append("display_disconnected")
    if run_status["terminal_errors"]:
        run_failures.append("terminal_errors")
    requested_window = _as_float(capture.get("duration_seconds"))
    if requested_window is None or requested_window < 0:
        raise ContractError("requested duration must be finite and nonnegative")
    if progress.started_ns is not None:
        if requested_window is None or progress.seconds < requested_window:
            run_failures.append("incomplete_active_window")
        if progress.failure:
            run_failures.append(progress.failure)
    for failure in run_failures:
        violations.append({"metric": failure, "value": None, "budget_max": 0,
                           "detail": "projection run failed: " + failure})
    named_gaps = [name for name in (*EVENT_METRICS, "thermal_peak_c", "receiver_rss_peak_mb",
                                  "receiver_cpu_sustained_pct_one_core", "rss_growth_pct")
                  if metrics[name]["value"] is None] + coverage_missing
    unavailable.extend(named_gaps)
    invalid_telemetry = list(capture.get("invalid_telemetry") or []) + numeric_errors
    if invalid_telemetry:
        unavailable.append("invalid_telemetry")
    if origin == "live":
        if progress.started_ns is None:
            unavailable.append("run_evidence:active_projection_progress")
        for name in ("early_exit", "receiver_exit_code", "startup_ms", "video_units",
                     "audio_chunks", "display_survived", "display_exit_code", "display_connected"):
            value = run_status[name]
            if (value is None
                    or (name in ("receiver_exit_code", "display_exit_code") and type(value) is not int)
                    or (name in ("video_units", "audio_chunks") and value <= 0)):
                unavailable.append("run_evidence:" + name)
        if "observed_duration_seconds" not in capture:
            unavailable.append("run_evidence:observed_duration_seconds")
        if signed_contract:
            # v3 soak stages qualify the moving-map workload (#137), and the
            # capture must prove it ran: stimulus started and enough completed
            # drags over the active window. Missing or insufficient evidence is
            # BLOCKED (the required workload was not measured), never a PASS;
            # a stimulus whose display control input stalled or closed is
            # already a FAIL (display_control_stalled / display_control_closed).
            gap = workload_gap(capture.get("workload"), window)
            if gap is not None:
                unavailable.append("run_evidence:" + gap)
            # The phone restore after the stage must be shown complete (media
            # player stopped and verified, USB restored): a stage that leaves the
            # player running is never a PASS, and a non-PASS stops the chain
            # before the next stage. Named BLOCKED reasons (cleanup:*).
            unavailable.extend(cleanup_gaps(capture.get("workload")))
            # A wireless stage must show the phone's USB in plain mtp (not AOA)
            # before, throughout, and after: otherwise it may have projected over the cable.
            gap = wireless_link_gap(capture, window=window)
            if gap is not None:
                unavailable.append("run_evidence:" + gap)
            if capture.get("mode") == "wireless":
                if not transport.valid_interface(capture.get("ap_interface")):
                    unavailable.append("run_evidence:ap_interface")
                raw_ch = capture.get("ap_channel")
                if type(raw_ch) is not int or raw_ch not in transport.AP_CHANNELS:
                    unavailable.append("run_evidence:ap_channel")
            # Rate-limited media telemetry (#163) loses A/V evidence: a named
            # gap, so a coverage miss is not read as a product failure alone.
            if capture.get("mode") == "wireless" and capture.get("media_telemetry_dropped"):
                unavailable.append("run_evidence:media_telemetry_dropped")
            # A build on the target during the stage contends for CPU and memory:
            # the stage measured something else than the quiet host it claims.
            # Interference, not a product FAIL: it BLOCKS a stage that would
            # otherwise pass (a measured budget miss still FAILs, as for every
            # BLOCKED reason). A capture without the watch is not proven quiet.
            if run_status["concurrent_builds"] is None:
                unavailable.append("run_evidence:concurrent_build_watch")
            elif run_status["concurrent_builds"]:
                unavailable.append("interference:concurrent_build")

    provenance_source = provenance_override if provenance_override is not None else capture.get("provenance")
    provenance_source, provenance_numeric_errors = aa_perf_schema.finite_numbers(provenance_source)
    invalid_telemetry.extend(provenance_numeric_errors)
    provenance = _normalise_provenance(provenance_source)
    if not provenance["target_hardware_state"] and "target_hardware_state" in capture:
        provenance["target_hardware_state"] = capture["target_hardware_state"]
    provenance_gaps = []
    if origin == "live":
        for name in ("source_digest", "build_artifact_digest", "configuration_digest"):
            if not _digest(provenance[name]):
                provenance_gaps.append(name)
        services = provenance["service_definitions"]
        if not services or any(not s.get("name") or not _digest(s.get("digest")) for s in services):
            provenance_gaps.append("service_definitions")
        deps = provenance["dependency_versions"]
        if not deps or any(not name or not version for name, version in deps.items()):
            provenance_gaps.append("dependency_versions")
    unavailable.extend("provenance:" + name for name in provenance_gaps)
    if provenance_numeric_errors:
        unavailable.append("invalid_telemetry")

    # A setup the caller asked for, or the capture names, must be proven, live or
    # replayed. A default stage asks for none and its capture names none.
    if requested_setup is not None or "video_setup" in capture:
        gap = video_setup.gap(capture.get("video_setup"), requested_setup
                              or video_setup.normalized(capture["video_setup"])["name"])
        if gap is not None:
            unavailable.append("run_evidence:video_setup_" + gap)

    blocked_on: str | None = None
    if violations:
        verdict = "FAIL"
    elif unavailable:
        verdict = "BLOCKED"
        blocked_on = "unavailable_metric:" + ",".join(sorted(unavailable))
    else:
        verdict = "PASS"

    if blocked_on_override is not None:
        # A forced BLOCKED verdict must never hide a measured budget miss
        # (misleading_success_output): only a capture without violations may
        # be reported as BLOCKED.
        if violations:
            raise ContractError(
                "cannot force BLOCKED over measured budget violations: "
                + ", ".join(v["metric"] for v in violations)
            )
        verdict = "BLOCKED"
        blocked_on = blocked_on_override

    # A run the build guard admitted only through its debugging override measured
    # something other than the qualified build, so it is never a PASS: the values
    # stay visible, the qualification verdict does not.
    build = _build_record(capture)
    unoptimized_run = (build["allow_unoptimized_build"]
                       or (build["build_type"] is not None
                           and not is_optimized(build["build_type"])))
    if unoptimized_run:
        build["non_qualifying"] = NOT_QUALIFYING_UNOPTIMIZED
        if verdict == "PASS":
            verdict = "BLOCKED"
            blocked_on = NOT_QUALIFYING_UNOPTIMIZED

    notes = [
        "decode timing is recorded informationally; the p95 <=33 ms budget is WITHDRAWN "
        "by task-9 owner sign-off and is NOT asserted by this tool",
        "helper RSS is null: the wired path does not require the helper before todo 34",
        "provenance equivalence is provisional; post-package equivalence is todo 43",
    ]
    for gap in progress.interferences:
        if gap["reason"] == "display_log_blocked":
            notes.append(
                f"the display could not write its log for the last {gap['gap_seconds']:.1f} s while the "
                "receiver kept sending: host interference, not a media stall. Whether the display "
                "kept painting is unknown, so the run still fails")
            continue
        notes.append(
            f"collector sampling gap of {gap['gap_seconds']:.1f} s ending at t={gap['t_ns'] / 1e9:.1f} s "
            "is host interference, not a receiver verdict; gaps over 10 s fail coverage:sampling, "
            "see run_status.interference")
    if not samples:
        notes.append("capture contained no samples; gated metrics are unavailable")
    if unoptimized_run:
        notes.append(
            f"{NOT_QUALIFYING_UNOPTIMIZED}: the build guard was overridden, so the measured "
            "values are informational and this run is not a qualification result; "
            "re-run against an optimized build")
    result = {
        "schema": RESULT_FOR_CAPTURE[capture["schema"]],
        "task": TASK,
        "generated_at_utc": now,
        "mode": capture["mode"],
        "duration_requested": duration_requested,
        "duration_seconds": duration_seconds,
        "measurement_origin": origin,
        "qualification_status": ("INCOMPLETE" if verdict != "PASS" else
                                 "COMPLETE_LIVE" if origin == "live" else "OFFLINE_ONLY"),
        "named_gaps": named_gaps,
        "provenance_gaps": provenance_gaps,
        "invalid_telemetry": invalid_telemetry,
        "run_status": run_status,
        "verdict": verdict,
        "blocked_on": blocked_on,
        "crashes": crashes if crashes is not None else 0,
        "budgets": dict(budgets),
        "metrics": metrics,
        "measurement_coverage": coverage_to_json(reduced.measurement_coverage),
        "thermal_state": thermal_state,
        "violations": violations,
        "provenance": provenance,
        "notes": notes,
        "build": build,
    }
    if "video_setup" in capture:
        result["video_setup"] = video_setup.normalized(capture["video_setup"])
    if signed_contract:
        result["av_contract"] = av_block
        result["workload"] = _workload_record(capture.get("workload"), window)
        if capture["mode"] == "wireless":
            result["link"] = _result_link(capture.get("link"), window=window)
            raw_iface = capture.get("ap_interface")
            raw_ch = capture.get("ap_channel")
            result["ap_interface"] = raw_iface if transport.valid_interface(raw_iface) else None
            result["ap_channel"] = (
                raw_ch if (type(raw_ch) is int and raw_ch in transport.AP_CHANNELS) else None
            )
            # Harness-measured (launch to the active diagnostic), not the wired
            # receiver's own startup clock: never compare the two.
            result["startup_basis"] = "harness_launch_to_active"
    if version4:
        result["av_same_content"] = same_block
    if capture_path is not None:
        result["capture"] = {"path": capture_path, "sha256": capture_sha256}

    # Never emit an off-schema document: validate the core report first.
    schema_doc = aa_perf_schema.load_schema(aa_perf_schema.schema_for(result["schema"]))
    errors = aa_perf_schema.validate(result, schema_doc)
    if errors:
        raise ContractError("internal: produced document is off-schema: " + "; ".join(errors))

    # Optional report-only pacing evidence (#283): attach only if the resulting
    # document still validates; otherwise replace with available=false, reason=invalid
    # (or omit if the loaded schema does not define the optional property).
    if signed_contract and has_video_pacing:
        try:
            candidate = _normalize_video_pacing(raw_video_pacing, schema_doc)
            result["video_pacing"] = candidate
            if aa_perf_schema.validate(result, schema_doc):
                fallback = {"available": False, "reason": "invalid"}
                result["video_pacing"] = fallback
                if aa_perf_schema.validate(result, schema_doc):
                    result.pop("video_pacing", None)
        except Exception:
            result["video_pacing"] = {"available": False, "reason": "invalid"}
            try:
                if aa_perf_schema.validate(result, schema_doc):
                    result.pop("video_pacing", None)
            except Exception:
                result.pop("video_pacing", None)
    return result


def _pacing_tree_safe(raw: object, *, max_depth: int = 4, max_nodes: int = 128) -> bool:
    """Iterative depth/size/type/encoding check so malformed pacing never recurses deeply."""
    if not isinstance(raw, dict):
        return False
    stack: list[tuple[object, int]] = [(raw, 0)]
    nodes = 0
    while stack:
        node, depth = stack.pop()
        nodes += 1
        if depth > max_depth or nodes > max_nodes:
            return False
        if node is None or isinstance(node, bool):
            continue
        if isinstance(node, int):
            continue
        if isinstance(node, float):
            if not math.isfinite(node):
                return False
            continue
        if isinstance(node, str):
            try:
                node.encode("utf-8")
            except UnicodeEncodeError:
                return False
            continue
        if isinstance(node, dict):
            for key, value in node.items():
                if not isinstance(key, str):
                    return False
                try:
                    key.encode("utf-8")
                except UnicodeEncodeError:
                    return False
                stack.append((value, depth + 1))
            continue
        if isinstance(node, list):
            for item in node:
                stack.append((item, depth + 1))
            continue
        return False
    return True


def _normalize_video_pacing(raw: object, schema_doc: dict | None = None) -> dict:
    """Validate report-only pacing evidence (#283); malformed input never fails the report."""
    invalid = {"available": False, "reason": "invalid"}
    try:
        if not _pacing_tree_safe(raw):
            return invalid
        clean, numeric_errors = aa_perf_schema.finite_numbers(raw)
        if numeric_errors or not isinstance(clean, dict):
            return invalid
        v3_schema = schema_doc if isinstance(schema_doc, dict) else aa_perf_schema.load_schema(
            aa_perf_schema.SCHEMA_V3)
        defs = v3_schema.get("$defs")
        if not isinstance(defs, dict) or "video_pacing" not in defs:
            return invalid
        pacing_schema = {"$ref": "#/$defs/video_pacing", "$defs": defs}
        if aa_perf_schema.validate(clean, pacing_schema):
            return invalid
        return clean
    except Exception:
        return invalid


def _signed_av(capture: dict, window: Window | None, *,
               invalid: bool) -> tuple[dict, dict, list[tuple[int, float]] | None]:
    """The v3 signed A/V contract over the replayed active window.

    Pairs and audio intervals come from the capture's ``av_series`` (ns relative
    to the monotonic origin, frozen at the measurement cutoff). Invalid A/V
    telemetry, a missing series or no active window leave every A/V metric
    unavailable (BLOCKED, as v2); measured coverage below the floor, including
    no audio at all, is a FAIL.
    """
    series = capture.get("av_series")
    stats = pairs = None
    if not invalid and window is not None and isinstance(series, dict):
        times, skews = series.get("pair_t_ns"), series.get("pair_skew_ns")
        intervals = series.get("audio_intervals_ns")
        integer_list = lambda v: isinstance(v, list) and all(  # noqa: E731
            isinstance(x, int) and not isinstance(x, bool) for x in v)
        if (integer_list(times) and integer_list(skews) and len(times) == len(skews)
                and isinstance(intervals, list)
                and all(isinstance(i, list) and len(i) == 2 and integer_list(i) for i in intervals)):
            pairs = [(t, skew / 1e6) for t, skew in zip(times, skews)]
            stats = av_contract.evaluate(pairs, [tuple(i) for i in intervals],
                                         window.start_ns, window.end_ns, max_clause="soak_rate")
        else:
            raise ContractError("capture.av_series must hold integer pair_t_ns/pair_skew_ns of equal "
                                "length and [start, end] audio_intervals_ns")
    value = (lambda key: stats[key] if stats is not None else None)
    worst = value("worst_window_mean_ms")
    coverage = value("coverage")
    metrics = {
        "av_window_mean_abs_ms": _metric(
            abs(worst) if worst is not None else None, "ms",
            budget_max=BUDGETS["av_window_mean_abs_ms_max"], gated=True,
            note="largest |mean signed skew| over every full 5 s window of the active window"),
        "av_p99_abs_ms": _metric(value("abs_p99_ms"), "ms", budget_max=BUDGETS["av_p99_abs_ms_max"],
                                 gated=True, note="nearest-rank p99 of |signed skew|"),
        "av_max_abs_ms": _metric(value("abs_max_ms"), "ms",
                                 note="max |signed skew| in the active window; informational "
                                      "(the soak judges the excursion rate and the hard cap)"),
        "av_excursions": _metric(
            value("excursions"), "pairs", budget_max=value("excursion_allowance"), gated=True,
            note=f"pairs with |signed skew| > {BUDGETS['av_excursion_ms']:g} ms; allowance "
                 f"floor(active s / {av_contract.AV_SOAK_EXCURSION_PERIOD_S})"),
        "av_hard_cap_pairs": _metric(
            value("over_hard_cap"), "pairs", budget_max=0, gated=True,
            note=f"pairs with |signed skew| > {BUDGETS['av_hard_cap_ms']:g} ms (hard cap)"),
        "av_coverage_pct": _metric(
            coverage * 100 if coverage is not None else None, "%",
            budget_min=BUDGETS["av_coverage_pct_min"], op="ge", gated=True,
            note="valid audio slots' scheduled union over the active window"),
    }
    block = {"limits": dict(av_contract.SOAK_LIMITS), "valid": stats is not None,
             **({key: stats[key] for key in stats} if stats is not None else {"passed": None})}
    return block, metrics, pairs


def _same_content(raw: object, window: Window | None, pairs: list[tuple[int, float]] | None,
                  invalid_telemetry: list[str]) -> tuple[dict, dict]:
    series = raw if isinstance(raw, dict) else {}
    pacing = series.get("pacing")
    unusable, offsets = series.get("unusable"), series.get("offsets")
    limit = BUDGETS_V4["av_same_content_abs_ms_max"]
    block = {"pacing": pacing if pacing in ("phone", "arrival") else None,
             "limits": dict(av_same_content.LIMITS), "passed": None}
    telemetry = set(invalid_telemetry)
    if pacing not in ("phone", "arrival") or telemetry & {"receiver_log_incomplete", "state_log_dropped"}:
        block["reason"] = "pacing_policy_unknown"
    elif pacing == "arrival" and offsets == [] and type(unusable) is int and unusable == 0:
        block["reason"] = av_same_content.NOT_APPLICABLE
        return block, _metric(None, "ms", status="NOT_REQUIRED")
    elif (pacing != "phone" or type(unusable) is not int or unusable != 0
          or not isinstance(offsets, list)
          or any(not isinstance(row, list) or len(row) != 2 or type(row[0]) is not int
                 or (row[1] is not None and not av_same_content.valid_offset(row[1])) for row in offsets)):
        block["reason"] = "role_offset_unusable"
    elif window is None or pairs is None or telemetry & {"media_telemetry_dropped", "display_log_incomplete"}:
        block["reason"] = "av_evidence_unavailable"
    else:
        try:
            stats = av_same_content.evaluate(pairs, offsets, window.start_ns, window.end_ns)
            _, errors = aa_perf_schema.finite_numbers(stats)
        except OverflowError:
            errors = ["same-content skew overflow"]
        if errors:
            block["reason"] = "role_offset_unusable"
        else:
            block.update(stats)
    worst = None
    if block["passed"] is not None:
        worst = max(abs(block["estimate_min_ms"]), abs(block["estimate_max_ms"]))
    return block, _metric(worst, "ms", budget_max=limit, gated=True,
                          note=block.get("reason", "largest |mean signed skew minus mean role offset|"))


def wireless_link_gap(capture: dict, *, window: Window | None = None) -> str | None:
    """Why a wireless capture does not prove a cabled, AP-bound session on the soak phone, or None.

    Wired: None. Wireless: the record must show the phone was USB-cabled
    (``phone_usb_cabled``), the AP session peer matched the phone's own wlan
    IPv4 over USB adb after active and before teardown (``adb_bound``,
    ``adb_bound_after``), ``phone_power`` before and after were recorded, and
    this host's USB bus was readable with the phone present and no AOA device
    before, throughout the measured window, and after the stage (tools/perf/aa_transport.py).
    """
    if capture.get("mode") != "wireless":
        return None
    window_seconds: float | None = None
    window_start_s: float | None = None
    window_end_s: float | None = None
    if window is not None and window.end_ns >= window.start_ns:
        window_start_s = window.start_ns / 1e9
        window_end_s = window.end_ns / 1e9
        window_seconds = (window.end_ns - window.start_ns) / 1e9
    else:
        for key in ("active_projection_seconds", "duration_seconds"):
            val = capture.get(key)
            if isinstance(val, (int, float)) and not isinstance(val, bool) and math.isfinite(val):
                window_seconds = float(val)
                break
        startup = _float_or_none(capture.get("startup_wait_seconds"))
        if startup is not None and startup >= 0 and window_seconds is not None and window_seconds >= 0:
            window_start_s = startup
            window_end_s = startup + window_seconds
    return transport.link_gap(
        capture.get("link"),
        window_seconds=window_seconds,
        window_start_s=window_start_s,
        window_end_s=window_end_s,
    )


def _bool_or_none(value: object) -> bool | None:
    return value if isinstance(value, bool) else None


def _int_or_none(value: object) -> int | None:
    return value if type(value) is int else None


def _float_or_none(value: object) -> float | None:
    if isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value):
        return float(value)
    return None


def _phone_power_reading(value: object) -> dict | None:
    """One battery/charging snapshot in the schema's shape, or None when malformed."""
    if not isinstance(value, dict):
        return None
    return {"usb_powered": _bool_or_none(value.get("usb_powered")),
            "level": _int_or_none(value.get("level")),
            "status": _int_or_none(value.get("status")),
            "temperature_c": _float_or_none(value.get("temperature_c"))}


def _host_evidence(value: object) -> dict | None:
    """One host USB reading in the schema's shape; anything malformed is unreadable."""
    if not isinstance(value, dict):
        return None
    if not isinstance(value.get("readable"), bool):
        return {"readable": False, "phone_attached": None, "aoa_attached": None}
    out: dict = {"readable": value["readable"], "phone_attached": _bool_or_none(value.get("phone_attached")),
                 "aoa_attached": _bool_or_none(value.get("aoa_attached"))}
    t_s = _float_or_none(value.get("t_s"))
    if t_s is not None and t_s >= 0:
        out["t_s"] = t_s
    return out


def _phone_snapshot(value: object) -> dict | None:
    """The phone's own link snapshot in the schema's shape, or None when malformed."""
    if not isinstance(value, dict):
        return None
    functions = value.get("usb_functions")
    if not (isinstance(functions, list) and all(isinstance(f, str) for f in functions)):
        functions = None
    wifi = value.get("wifi") if isinstance(value.get("wifi"), dict) else {}
    return {"usb_functions": functions, "usb_aoa": _bool_or_none(value.get("usb_aoa")),
            "wifi": {"connected": _bool_or_none(wifi.get("connected")),
                     "frequency_mhz": _int_or_none(wifi.get("frequency_mhz")),
                     "channel": _int_or_none(wifi.get("channel")),
                     "rssi_dbm": _int_or_none(wifi.get("rssi_dbm"))},
            "bluetooth_on": _bool_or_none(value.get("bluetooth_on"))}


def _result_link(link: object, *, window: Window | None = None) -> dict:
    """The result's link record: the capture's, without the phone id (privacy).

    Always schema-valid, so a blocked or malformed wireless capture still
    produces a result: a missing record is an unbound link with no evidence, a
    malformed reading is unreadable. The gate is ``wireless_link_gap`` on the
    raw capture, which BLOCKS all of these.
    """
    link = link if isinstance(link, dict) else {}
    host = link.get("host_usb") if isinstance(link.get("host_usb"), dict) else {}
    during = host.get("during") if isinstance(host.get("during"), list) else []
    power = link.get("phone_power") if isinstance(link.get("phone_power"), dict) else {}
    win_start = _float_or_none(host.get("window_start_s"))
    win_end = _float_or_none(host.get("window_end_s"))
    if win_start is not None and win_start < 0:
        win_start = None
    if win_end is not None and win_end < 0:
        win_end = None
    if "window_start_s" not in host and window is not None:
        win_start = round(window.start_ns / 1e9, 3)
    if "window_end_s" not in host and window is not None:
        win_end = round(window.end_ns / 1e9, 3)
    return {"phone_usb_cabled": link.get("phone_usb_cabled") is True,
            "adb_bound": link.get("adb_bound") is True,
            "adb_bound_after": link.get("adb_bound_after") is True,
            "before": _phone_snapshot(link.get("before")), "after": _phone_snapshot(link.get("after")),
            "phone_power": {"before": _phone_power_reading(power.get("before")),
                            "after": _phone_power_reading(power.get("after"))},
            "host_usb": {"before": _host_evidence(host.get("before")),
                         "during": [_host_evidence(e) or {"readable": False, "phone_attached": None,
                                                          "aoa_attached": None} for e in during],
                         "after": _host_evidence(host.get("after")),
                         "window_start_s": win_start,
                         "window_end_s": win_end}}


def workload_gap(raw: object, window: Window | None) -> str | None:
    """Why a v3 workload record does not prove the moving map ran, or None.

    In order: no moving-map record; the stimulus never started; a required
    phone command failed (the harness lost the phone: BLOCKED, not FAIL); fewer
    than MIN_DRAG_RATE_HZ drags per active second; a stretch of the active
    window longer than MAX_DRAG_GAP_S without a drag (or no drag evidence); a
    malformed media relaunch count.
    """
    if not isinstance(raw, dict) or raw.get("kind") != "moving-map":
        return "moving_map_workload"
    drags = raw.get("drags")
    if raw.get("stimulus_started") is not True or not isinstance(drags, int) or isinstance(drags, bool):
        return "moving_map_stimulus"
    if "phone_failure" not in raw or raw["phone_failure"] is not None:
        return "moving_map_phone"
    if window is None or drags < MIN_DRAG_RATE_HZ * (window.end_ns - window.start_ns) / 1e9:
        return "moving_map_drags"
    gap = _drag_gap(raw, window)
    if gap is None or gap > MAX_DRAG_GAP_S:
        return "moving_map_drag_gap"
    relaunches = raw.get("media_relaunches")
    if not isinstance(relaunches, int) or isinstance(relaunches, bool) or relaunches < 0:
        return "moving_map_media"
    return None


def _drag_gap(raw: dict, window: Window | None) -> float | None:
    if window is None:
        return None
    return max_drag_gap_s(raw.get("drag_t_ns"), window.start_ns, window.end_ns)


def _workload_record(raw: object, window: Window | None) -> dict:
    """The result's workload record. For moving-map every evidence field is present;
    a missing or malformed one is recorded as not proven (0 drags, not started,
    an unknown phone failure, no drag gap), and ``workload_gap`` then keeps the
    stage from qualifying."""
    if not isinstance(raw, dict) or raw.get("kind") != "moving-map":
        return {"kind": "none"}
    count = lambda key: (raw[key] if isinstance(raw.get(key), int)  # noqa: E731
                         and not isinstance(raw.get(key), bool) and raw[key] >= 0 else 0)
    failure = raw.get("phone_failure", "not recorded")
    # The phone restore after the stage (media stopped and verified, then USB
    # mode): recorded, and a failure BLOCKS a live stage (cleanup_gaps).
    cleanup = raw.get("cleanup_failures")
    cleanup = ([str(item)[:300] for item in cleanup] if isinstance(cleanup, list)
               else ["cleanup not recorded"])
    return {"kind": "moving-map", "media_relaunches": count("media_relaunches"),
            "drags": count("drags"), "stimulus_started": raw.get("stimulus_started") is True,
            "phone_failure": failure if failure is None else str(failure)[:300],
            "max_drag_gap_s": _drag_gap(raw, window), "cleanup_failures": cleanup}


def _digest(value: str | None) -> bool:
    return isinstance(value, str) and re.fullmatch(r"(?:sha256:)?[0-9a-f]{64}", value) is not None


def _normalise_provenance(raw: object) -> dict:
    if raw is None:
        raw = {}
    if not isinstance(raw, dict):
        raise ContractError("capture.provenance must be an object")
    if raw.get("package_digest") is not None:
        raise ContractError(
            "capture.provenance.package_digest must be null (equivalence is todo 43)"
        )
    if raw.get("equivalence_status") not in (None, "provisional"):
        raise ContractError(
            "capture.provenance.equivalence_status must be 'provisional' (todo 43 owns equivalence)"
        )
    service_definitions = raw.get("service_definitions") or []
    if not isinstance(service_definitions, list):
        raise ContractError("capture.provenance.service_definitions must be an array")
    dependency_versions = raw.get("dependency_versions") or {}
    if not isinstance(dependency_versions, dict):
        raise ContractError("capture.provenance.dependency_versions must be an object")
    target_state = raw.get("target_hardware_state") or {}
    if not isinstance(target_state, dict):
        raise ContractError("capture.provenance.target_hardware_state must be an object")
    return {
        "source_digest": raw.get("source_digest"),
        "build_artifact_digest": raw.get("build_artifact_digest"),
        "configuration_digest": raw.get("configuration_digest"),
        "service_definitions": service_definitions,
        "dependency_versions": dependency_versions,
        "target_hardware_state": target_state,
        "package_digest": None,
        "equivalence_status": "provisional",
    }


def _cli(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--duration-requested", default=None)
    parser.add_argument("--capture-sha256", default=None)
    parser.add_argument("--provenance", type=Path, default=None,
                        help="JSON provenance block computed by the host wrapper")
    parser.add_argument("--now", default=None, help="override generated_at_utc (determinism/tests)")
    parser.add_argument("--blocked-on", default=None,
                         help="force a BLOCKED verdict with this reason (pre-run prerequisites)")
    parser.add_argument("--video-setup", choices=video_setup.SETUPS, default=None,
                        help="the setup the caller asked for: a capture that does not prove it is BLOCKED")
    parser.add_argument("--live", action="store_true")
    parser.add_argument("--thermal-policy", type=thermal_policy_option,
                        help="thermal policy (strict-all-zones)")
    args = parser.parse_args(argv)

    provenance_override: dict | None = None
    if args.provenance is not None:
        try:
            provenance_override = json.loads(args.provenance.read_text(encoding="utf-8"))
        except OSError as exc:
            print(f"error: cannot read provenance {args.provenance}: {exc}", file=sys.stderr)
            return 2
        except json.JSONDecodeError as exc:
            print(f"error: provenance is not valid JSON: {exc}", file=sys.stderr)
            return 2
        if not isinstance(provenance_override, dict):
            print("error: provenance must be a JSON object", file=sys.stderr)
            return 2

    try:
        capture = json.loads(args.capture.read_text(encoding="utf-8"))
    except OSError as exc:
        print(f"error: cannot read capture {args.capture}: {exc}", file=sys.stderr)
        return 2
    except json.JSONDecodeError as exc:
        print(f"error: capture is not valid JSON: {exc}", file=sys.stderr)
        return 2

    now = args.now or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    if args.live and isinstance(capture, dict):
        capture["measurement_origin"] = "live"
    try:
        result = build_result(
            capture,
            duration_requested=args.duration_requested,
            now=now,
            capture_path=str(args.capture),
            capture_sha256=args.capture_sha256,
            provenance_override=provenance_override,
            blocked_on_override=args.blocked_on,
            requested_setup=args.video_setup,
        )
    except (ContractError, CoverageError) as exc:
        print(f"contract violation: {exc}", file=sys.stderr)
        return 4

    try:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(result, indent=2, sort_keys=True, allow_nan=False) + "\n", encoding="utf-8")
    except OSError as exc:
        print(f"error: cannot write {args.out}: {exc}", file=sys.stderr)
        return 2

    verdict = result["verdict"]
    summary = ", ".join(
        f"{name}={'null' if m['value'] is None else m['value']}"
        for name, m in sorted(result["metrics"].items())
        if m["gated"]
    )
    print(f"verdict={verdict} crashes={result['crashes']} gated: {summary}")
    if "video_pacing" in result:
        try:
            print(f"  {video_pacing.format_summary(result['video_pacing'])}")
        except Exception:
            pass
    if result["violations"]:
        for v in result["violations"]:
            print(f"  violation: {v['detail']}", file=sys.stderr)
    if result["blocked_on"]:
        print(f"  blocked_on: {result['blocked_on']}", file=sys.stderr)
    return {"PASS": 0, "FAIL": 1, "BLOCKED": 3}[verdict]


if __name__ == "__main__":
    sys.exit(_cli(sys.argv[1:]))
