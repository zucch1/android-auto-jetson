# SPDX-License-Identifier: GPL-3.0-or-later
"""Semantic checks of native task30/31/32 results, not their PASS labels alone."""
from __future__ import annotations

import math
import sys
from pathlib import Path
from typing import Final

from common import DIGEST, Document, EvidenceError, load, require

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'perf'))
import aa_perf_schema
from aa_measurement_coverage import (
    RETIRED_THERMAL_POLICY_ERROR, CoverageError, coverage_gaps, has_retired_thermal_policy, parse_coverage,
)
from aa_moving_map import MAX_DRAG_GAP_S, MIN_DRAG_RATE_HZ
from aa_projection_collect import max_wireless_startup_timeout_seconds
import aa_av_contract
import aa_av_same_content
import aa_audio_gate

RECOVERY: Final = {
    'usb_unplug_replug': ('dip+frames+pump+input',),
    'receiver_restart': ('process_dip+active+frames+pump+input',),
    'consumer_restart': ('process_dip+frames+pump+input',),
    # A session that keeps running while the phone's screen is off needs no recovery.
    'phone_lock_unlock': ('dip+frames+pump+input', 'phone_slept+frames+pump+input'),
    'phone_aa_restart': ('dip+frames+pump+input',),
    # A second device, or the approved phone with a list that does not name it.
    'unknown_phone': ('attributed_rejection', 'attributed_rejection+approved_control'),
}
# The owner's limit for these is 10 s, not 5 s (2026-12-25).
RESTARTS: Final = frozenset({'receiver_restart', 'consumer_restart', 'phone_aa_restart'})
# Historical v2 results keep the contract they were measured under.
GATES: Final = {
    'receiver_rss_peak_mb': (250, 'MB'),
    'receiver_cpu_sustained_pct_one_core': (50, '% of one core'),
    'rss_growth_pct': (10, '%'),
    'av_sync_ms': (50, 'ms'),
    'audio_latency_ms': (200, 'ms'),
}
# v3 (#137): the signed A/V contract replaces av_sync_ms <= 50 ms; coverage is
# a floor (op ge) and av_sync_ms is informational. Its maximum is the soak rate
# rule (owner decision 2026-11-17): av_excursions within the stage's allowance
# and av_hard_cap_pairs == 0; av_max_abs_ms is informational.
GATES_V3: Final = {
    'receiver_rss_peak_mb': (250, 'MB'),
    'receiver_cpu_sustained_pct_one_core': (50, '% of one core'),
    'rss_growth_pct': (10, '%'),
    'audio_latency_ms': (200, 'ms'),
    'av_window_mean_abs_ms': (40, 'ms'),
    'av_p99_abs_ms': (50, 'ms'),
}
AV_COVERAGE_MIN_PCT: Final = 90
AV_CONTRACT_METRICS: Final = {'av_p99_abs_ms': 'abs_p99_ms', 'av_max_abs_ms': 'abs_max_ms',
                               'av_excursions': 'excursions', 'av_hard_cap_pairs': 'over_hard_cap'}
RECORDED: Final = ('receiver_rss_mean_mb', 'receiver_cpu_peak_pct_one_core',
                   'frame_drops', 'decode_p50_ms', 'decode_p95_ms', 'decode_fps',
                   'decode_frames', 'ipc_throughput_mbps', 'ipc_p95_added_latency_ms',
                   'thermal_peak_c')


def provenance(doc: Document) -> None:
    doc.equal('package_digest', None)
    doc.equal('equivalence_status', 'provisional')
    for name in ('source_digest', 'build_artifact_digest', 'configuration_digest'):
        require(DIGEST.fullmatch(doc.text(name)) is not None, 'INVALID_PROVENANCE_DIGEST')
    services = doc.array('service_definitions')
    require(bool(services), 'MISSING_SERVICES')
    for raw in services:
        service = Document.parse(raw)
        service.text('name')
        require(DIGEST.fullmatch(service.text('digest')) is not None, 'INVALID_SERVICE_DIGEST')
    dependencies = doc.child('dependency_versions')
    require(bool(dependencies.values), 'MISSING_DEPENDENCIES')
    for name in dependencies.values:
        require(bool(name.strip()), 'EMPTY_DEPENDENCY_NAME')
        dependencies.text(name)
    require(bool(doc.child('target_hardware_state').values), 'MISSING_HARDWARE_STATE')


def projection(doc: Document) -> None:
    doc.equal('task', '30. Qualify wired end-to-end projection')
    doc.equal('phase', 'B (live device)')
    doc.equal('status', 'PASS')
    doc.equal('blocked_on', '')
    obs = doc.child('observables')
    for name in ('projection_reached', 'video_present', 'audio_present', 'input_evidence'):
        obs.equal(name, True)
    require(0 <= obs.number('startup_budget_ms') <= 15000, 'PROJECTION_STARTUP_BUDGET')


def recovery(doc: Document) -> None:
    doc.equal('task', '31. Implement wired reconnect and recovery matrix')
    doc.equal('phase', 'B (live device)')
    doc.equal('status', 'PASS')
    doc.equal('blocked_on', '')
    doc.equal('subset', False)
    doc.equal('only', None)
    budget = doc.integer('budget_ms')
    restart_budget = doc.integer('restart_budget_ms')
    require(0 < budget <= 5000 and 0 < restart_budget <= 10000, 'RECOVERY_BUDGET')
    seen: set[str] = set()
    for raw in doc.array('scenarios'):
        row = Document.parse(raw)
        name = row.text('name')
        require(name not in seen, 'DUPLICATE_SCENARIO')
        seen.add(name)
        if name == 'malformed_input':
            row.equal('status', 'N/A')
            row.equal('detail', 'host_covered_by_ctest_wired_recovery_no_shell_injector')
            continue
        require(name in RECOVERY, 'UNKNOWN_SCENARIO')
        row.equal('status', 'PASS')
        require(row.text('evidence') in RECOVERY[name], 'RECOVERY_EVIDENCE')
        limit = restart_budget if name in RESTARTS else budget
        require(0 <= row.number('recovery_ms') < limit, 'RECOVERY_DEADLINE')
        require(row.number('elapsed_ms') >= row.number('recovery_ms'), 'RECOVERY_ELAPSED')
        if name != 'unknown_phone':
            require(row.integer('retries') >= 0, 'RECOVERY_RETRIES')
            require(row.integer('frames_painted_baseline') >= 0, 'RECOVERY_FRAME_BASELINE')
    require(seen == set(RECOVERY) | {'malformed_input'}, 'INCOMPLETE_RECOVERY_MATRIX')


def load_performance(path: Path) -> Document:
    """Exclude stages retired by the soak chain, before judging the measurements."""
    require(not any(tag in path.name for tag in ('.interrupted.', '.disqualified.')),
            'RETIRED_RESULT')
    doc = load(path)
    require('interrupted' not in doc.values, 'RETIRED_RESULT')
    return doc


def check_performance_runs(short: Document, long: Document, manifest: Document) -> None:
    require(short.text('generated_at_utc') != long.text('generated_at_utc'),
            'PERF_RUNS_MUST_BE_DISTINCT')
    expected_provenance = manifest.child('provenance').values
    for result in (short, long):
        require(result.child('provenance').values == expected_provenance, 'PROVENANCE_MISMATCH')


def performance(doc: Document, seconds: int, *, mode: str = 'wired') -> None:
    doc.equal('task', '32. Measure wired performance and two-hour soak')
    require('capture' not in doc.values, 'RAW_CAPTURE_REFERENCE')
    version = doc.text('schema')
    require(version in aa_perf_schema.SCHEMAS, 'PERF_SCHEMA_VERSION')
    require(not has_retired_thermal_policy(doc.values), RETIRED_THERMAL_POLICY_ERROR)
    schema = aa_perf_schema.load_schema(aa_perf_schema.schema_for(version))
    require(not aa_perf_schema.validate(doc.values, schema), 'PERF_SCHEMA')
    signed_contract = version != 'aa-projection-perf/2'
    doc.equal('mode', mode)
    require(mode == 'wired' or signed_contract, 'WIRELESS_PERF_SCHEMA_VERSION')
    doc.equal('measurement_origin', 'live')
    doc.equal('qualification_status', 'COMPLETE_LIVE')
    doc.equal('verdict', 'PASS')
    doc.equal('blocked_on', None)
    for name in ('named_gaps', 'provenance_gaps', 'invalid_telemetry', 'violations'):
        doc.equal(name, [])
    doc.equal('crashes', 0)
    require(doc.number('duration_seconds') >= seconds, 'INCOMPLETE_PERF_DURATION')
    run = doc.child('run_status')
    for name in ('display_survived', 'display_connected', 'receiver_stopped_by_collector'):
        run.equal(name, True)
    run.equal('early_exit', False)
    run.equal('receiver_exit_code', 0)
    run.equal('display_exit_code', 0)
    run.equal('projection_failure', None)
    run.equal('terminal_errors', [])
    active = run.number('active_projection_seconds')
    require(seconds <= active <= doc.number('duration_seconds'), 'INCOMPLETE_ACTIVE_WINDOW')
    try:
        coverage = parse_coverage(doc.get('measurement_coverage'))
        gaps = coverage_gaps(coverage, active)
    except CoverageError as error:
        raise EvidenceError('INVALID_PERF_COVERAGE') from error
    require(not gaps, 'INCOMPLETE_PERF_COVERAGE')
    startup_limit = max_wireless_startup_timeout_seconds(seconds) if mode == 'wireless' else 60
    require(0 <= run.number('startup_wait_seconds') <= startup_limit, 'PERF_STARTUP_GRACE')
    require(run.integer('startup_ms') >= 0, 'PERF_STARTUP')
    for name in ('video_units', 'audio_chunks'):
        require(run.integer(name) > 0, 'MISSING_MEDIA_PROGRESS')
    metrics = doc.child('metrics')
    for name, (ceiling, unit) in (GATES_V3 if signed_contract else GATES).items():
        if name == 'audio_latency_ms' and signed_contract:
            # Per transport (owner decision 2026-12-12, #186): wired 200 ms, wireless 300 ms.
            ceiling = aa_audio_gate.latency_limit_ms(mode)
        metric = metrics.child(name)
        value = metric.number('value')
        require(value < ceiling if name == 'rss_growth_pct' else 0 <= value <= ceiling,
                'PERF_BUDGET:' + name)
        require(metric.number('budget_max') == ceiling, 'PERF_METRIC_BUDGET')
        metric.equal('gated', True)
        metric.equal('status', 'PASS')
        metric.equal('unit', unit)
        if name == 'rss_growth_pct':
            metric.equal('op', 'lt')
        else:
            require(metric.values.get('op', 'le') == 'le', 'PERF_METRIC_OPERATOR')
    if signed_contract:
        signed_av(doc, metrics)
        if mode in aa_audio_gate.STRICT_PLAYOUT_MODES:
            audio_playout(metrics, seconds)
    if version == 'aa-projection-perf/4':
        same_content_av(doc, metrics, active)
    helper = metrics.child('helper_rss_mb')
    helper.equal('value', None)
    helper.equal('status', 'NOT_REQUIRED')
    helper.equal('gated', False)
    for name in RECORDED:
        metrics.child(name).number('value')
    thermal = doc.child('thermal_state')
    peak = thermal.number('peak_c')
    require(bool(thermal.array('zones')), 'MISSING_THERMAL_ZONES')
    require(metrics.child('thermal_peak_c').number('value') == peak,
            'PERF_THERMAL_PEAK')
    zone_peaks = [Document.parse(zone).number('temp_c') for zone in thermal.array('zones')
                  if Document.parse(zone).get('temp_c') is not None]
    require(max(zone_peaks) == peak, 'PERF_THERMAL_ZONES')
    require(metrics.child('decode_frames').number('value') == coverage.decode.count,
            'PERF_DECODE_COUNT')
    for name, stream, scale in (('decode_fps', coverage.decode, 1e9),
                                ('ipc_throughput_mbps', coverage.ipc_consumption, 8000)):
        if stream.begin_ns is None or stream.last_ns is None:
            raise EvidenceError('PERF_RATE_BOUNDS')
        duration = stream.last_ns - stream.begin_ns
        require(duration > 0, 'PERF_RATE_DURATION')
        numerator = stream.count if name == 'decode_fps' else stream.bytes
        require(math.isclose(metrics.child(name).number('value'), numerator * scale / duration,
                             rel_tol=1e-12, abs_tol=1e-12), 'PERF_RATE:' + name)
    provenance(doc.child('provenance'))


def audio_playout(metrics: Document, seconds: int) -> None:
    """Wireless audio gate (#186): no lost audio, underruns within the pro-rata allowance.

    The aggregate is cross-checked against every exported loss component: each
    must be present, known and zero, so a result whose components show a loss
    cannot qualify on a zero aggregate.
    """
    for name, _ in aa_audio_gate.LOSS_COMPONENTS:
        require(metrics.child(name).integer('value') == 0, 'PERF_AUDIO_LOSS:' + name)
    # The exported loss amounts must agree: no lost chunks, frames or ms either.
    for name in ('audio_stall_dropped_chunks', 'audio_catch_up_frames', 'audio_catch_up_ms'):
        require(metrics.child(name).number('value') == 0, 'PERF_AUDIO_LOSS:' + name)
    lost = metrics.child('audio_loss_sources')
    lost.equal('gated', True)
    lost.equal('status', 'PASS')
    lost.equal('unit', 'sources')
    require(lost.number('budget_max') == aa_audio_gate.AUDIO_LOSS_SOURCES_MAX, 'PERF_METRIC_BUDGET')
    require(lost.integer('value') == 0, 'PERF_BUDGET:audio_loss_sources')
    allowance = aa_audio_gate.underrun_allowance(seconds)
    underruns = metrics.child('audio_playout_underruns')
    underruns.equal('gated', True)
    underruns.equal('status', 'PASS')
    underruns.equal('unit', 'events')
    require(underruns.number('budget_max') == allowance, 'PERF_METRIC_BUDGET')
    require(0 <= underruns.integer('value') <= allowance, 'PERF_BUDGET:audio_playout_underruns')


def excursion_pairs(contract: Document, active: float) -> None:
    """Check every exported over-90 ms pair against the native soak summary."""
    pairs = contract.array('excursion_pairs')
    contract.equal('excursion_pairs_truncated', False)
    contract.equal('excursions', len(pairs))
    require(len(pairs) <= contract.integer('pairs'), 'AV_EXCURSION_COUNT')
    maximum = contract.number('abs_max_ms')
    require(0 <= contract.number('abs_p99_ms') <= maximum, 'AV_MAX_P99')
    magnitudes: list[float] = []
    previous = -1.0
    for raw in pairs:
        pair = Document.parse(raw)
        offset = pair.number('offset_s')
        require(0 <= offset < active and offset >= previous, 'AV_EXCURSION_TIMING')
        previous = offset
        magnitude = abs(pair.number('skew_ms'))
        require(aa_av_contract.AV_SOAK_EXCURSION_MS < magnitude <=
                aa_av_contract.AV_SOAK_HARD_CAP_MS, 'AV_EXCURSION_MAGNITUDE')
        magnitudes.append(magnitude)
    if magnitudes:
        require(maximum == max(magnitudes), 'AV_EXCURSION_MAX')
    else:
        require(maximum <= aa_av_contract.AV_SOAK_EXCURSION_MS, 'AV_EXCURSION_MISSING')


def same_content_av(doc: Document, metrics: Document, active: float) -> None:
    block = doc.child('av_same_content')
    metric = metrics.child('av_same_content')
    metric.equal('unit', 'ms')
    require(metric.values.get('op', 'le') == 'le', 'PERF_METRIC_OPERATOR')
    if block.get('pacing') == 'arrival':
        block.keys({'pacing', 'limits', 'passed', 'reason'})
        block.equal('reason', aa_av_same_content.NOT_APPLICABLE)
        block.equal('passed', None)
        metric.equal('status', 'NOT_REQUIRED')
        metric.equal('gated', False)
        metric.equal('value', None)
        metric.equal('budget_max', None)
        return

    block.equal('pacing', 'phone')
    block.equal('passed', True)
    require('reason' not in block.values, 'PERF_AV_SAME_CONTENT_REASON')
    block.equal('failing_windows', [])
    windows = math.floor(active / aa_av_same_content.WINDOW_S)
    grace = aa_av_same_content.STARTUP_GRACE_S // aa_av_same_content.WINDOW_S
    expected = windows - grace
    coverage = block.number('window_coverage')
    judged = block.integer('judged_windows')
    scored = round(coverage * expected)
    block.equal('windows', windows)
    require(expected > 0 and aa_av_same_content.WINDOW_COVERAGE_MIN <= coverage <= 1
            and math.isclose(coverage * expected, scored, rel_tol=0, abs_tol=1e-9)
            and scored <= judged <= scored + grace
            and judged + block.integer('withheld_windows') <= windows, 'PERF_AV_SAME_CONTENT_COVERAGE')
    low, high = block.number('estimate_min_ms'), block.number('estimate_max_ms')
    limit = aa_av_same_content.SAME_CONTENT_MAX_ABS_MS
    require(-limit <= low <= high <= limit, 'PERF_BUDGET:av_same_content')
    require(block.number('role_offset_min_ms') <= block.number('role_offset_max_ms'),
            'PERF_AV_SAME_CONTENT_OFFSET_RANGE')
    metric.equal('status', 'PASS')
    metric.equal('gated', True)
    require(metric.number('value') == max(abs(low), abs(high)), 'PERF_AV_SAME_CONTENT_METRIC')
    require(metric.number('budget_max') == limit, 'PERF_METRIC_BUDGET')


def signed_av(doc: Document, metrics: Document) -> None:
    """v3: coverage floor, the passed contract block, and the moving-map workload."""
    coverage = metrics.child('av_coverage_pct')
    require(AV_COVERAGE_MIN_PCT <= coverage.number('value') <= 100, 'PERF_BUDGET:av_coverage_pct')
    require(coverage.number('budget_min') == AV_COVERAGE_MIN_PCT, 'PERF_METRIC_BUDGET')
    coverage.equal('op', 'ge')
    coverage.equal('gated', True)
    coverage.equal('status', 'PASS')
    coverage.equal('unit', '%')
    sync = metrics.child('av_sync_ms')
    sync.equal('gated', False)
    sync.number('value')
    contract = doc.child('av_contract')
    contract.equal('valid', True)
    contract.equal('passed', True)
    contract.equal('max_clause', 'soak_rate')
    limits = contract.child('limits')
    for name, limit in aa_av_contract.SOAK_LIMITS.items():
        limits.equal(name, limit)
    clauses = contract.child('clauses')
    for name in ('coverage', 'window_mean', 'p99_abs', 'excursions', 'hard_cap'):
        clauses.equal(name, True)
    # The maximum (owner decision 2026-11-17): at most floor(active s / 1800)
    # pairs over 90 ms, none over 150 ms; max |skew| itself is informational.
    active_s = doc.child('run_status').number('active_projection_seconds')
    allowance = math.floor(active_s / aa_av_contract.AV_SOAK_EXCURSION_PERIOD_S)
    require(contract.integer('excursion_allowance') == allowance, 'PERF_AV_EXCURSION_ALLOWANCE')
    excursions = metrics.child('av_excursions')
    excursions.equal('gated', True)
    excursions.equal('status', 'PASS')
    excursions.equal('unit', 'pairs')
    require(excursions.number('budget_max') == allowance, 'PERF_METRIC_BUDGET')
    require(0 <= excursions.number('value') <= allowance, 'PERF_BUDGET:av_excursions')
    excursion_pairs(contract, active_s)
    cap = metrics.child('av_hard_cap_pairs')
    cap.equal('gated', True)
    cap.equal('status', 'PASS')
    cap.equal('value', 0)
    require(cap.number('budget_max') == 0, 'PERF_METRIC_BUDGET')
    require(contract.number('abs_max_ms') <= aa_av_contract.AV_SOAK_HARD_CAP_MS, 'PERF_AV_HARD_CAP')
    metrics.child('av_max_abs_ms').equal('gated', False)
    require(contract.integer('pairs') > 0, 'PERF_AV_PAIRS')
    require(math.isclose(contract.number('coverage') * 100, coverage.number('value'),
                         rel_tol=1e-12, abs_tol=1e-9), 'PERF_AV_COVERAGE')
    for name, key in AV_CONTRACT_METRICS.items():
        require(metrics.child(name).number('value') == contract.number(key), 'PERF_AV_CONTRACT:' + name)
    require(metrics.child('av_window_mean_abs_ms').number('value')
            == abs(contract.number('worst_window_mean_ms')), 'PERF_AV_CONTRACT:av_window_mean_abs_ms')
    # The moving-map stimulus must have run for the whole stage (#137): started,
    # no failed phone command, at least MIN_DRAG_RATE_HZ completed drags per
    # active second and no stretch over MAX_DRAG_GAP_S without one.
    workload = doc.child('workload')
    workload.equal('kind', 'moving-map')
    workload.equal('stimulus_started', True)
    workload.equal('phone_failure', None)
    run_status = doc.child('run_status')
    active = run_status.number('active_projection_seconds')
    require(workload.integer('drags') >= MIN_DRAG_RATE_HZ * active, 'PERF_WORKLOAD_DRAGS')
    require(0 <= workload.number('max_drag_gap_s') <= MAX_DRAG_GAP_S, 'PERF_WORKLOAD_DRAG_GAP')
    require(workload.integer('media_relaunches') >= 0, 'PERF_WORKLOAD')
    # The phone was restored: the media player stopped and verified, USB reset.
    require(workload.get('cleanup_failures') == [], 'PERF_CLEANUP')
    # The stage ran on a quiet host: the target saw no build during it.
    require(run_status.get('concurrent_builds') == [], 'PERF_CONCURRENT_BUILD')
