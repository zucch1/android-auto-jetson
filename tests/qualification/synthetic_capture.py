# SPDX-License-Identifier: GPL-3.0-or-later
"""Explicit live-shaped v2/v3/v4 evidence, invented entirely for contract tests."""
from __future__ import annotations

from common import JSON


def capture(seconds: int, provenance: dict[str, JSON]) -> dict[str, JSON]:
    """Create every active sample/block; never promote an offline result."""
    samples: list[JSON] = []
    blocks: list[JSON] = []
    start = 1_000_000_000
    for index in range(seconds // 5 + 1):
        stamp = start + index * 5_000_000_000
        samples.append({
            't_ns': stamp, 'receiver_rss_mb': 120.0,
            'receiver_cpu_ticks': index * 100,
            'thermal_zones': [{'zone': 'thermal_zone0:CPU', 'temp_c': 43.0}],
            'projection_active': True,
            **{key: index + 1 for key in ('video_units', 'audio_chunks',
                'video_presentations', 'audio_writes', 'av_pairs')},
        })
        if index:
            streams: dict[str, JSON] = {}
            for name, latency, size in (('ipc_consumption', 5_000_000_000, 4096),
                                        ('ipc_matches', 1_000_000, 0),
                                        ('decode', 100_000_000, 0)):
                streams[name] = {
                    'count': 1, 'first_ns': stamp, 'last_ns': stamp,
                    'max_internal_gap_ns': 0, 'begin_ns': stamp - latency, 'bytes': size,
                }
            blocks.append({'start_ns': stamp - 5_000_000_000, 'end_ns': stamp, **streams})
    retained = min(4096, seconds // 5)
    return {
        'schema': 'aa-projection-perf-capture/2', 'mode': 'wired',
        'measurement_origin': 'live', 'duration_seconds': seconds,
        'observed_duration_seconds': seconds + 1, 'active_projection_seconds': seconds,
        'monotonic_origin_ns': 100_000_000_000, 'cpu_ticks_per_second': 100,
        'crashes': 0, 'early_exit': False, 'receiver_exit_code': 0,
        'receiver_stopped_by_collector': True, 'display_survived': True,
        'display_exit_code': 0, 'display_connected': True, 'terminal_errors': [], 'invalid_telemetry': [],
        'samples': samples, 'video_evidence': {
            'blocks': blocks, 'ipc_latency_ns': [1_000_000] * retained,
            'decode_latency_ns': [100_000_000] * retained,
        },
        'events': {'startup_ms': 900, 'video_units': seconds // 5 + 1,
                   'audio_chunks': seconds // 5 + 1, 'frame_drops': 0,
                   'av_sync_ms': 12.0, 'audio_latency_ms': 84.0,
                   'audio_scheduling_skew_ms': 1.0, 'helper_rss_mb': None},
        'provenance': provenance,
    }


def capture_v3(seconds: int, provenance: dict[str, JSON], *,
               pair_interval_ns: int = 33_333_333) -> dict[str, JSON]:
    """The v2 evidence as a v3 moving-map capture with signed pairs and full audio."""
    raw = capture(seconds, provenance)
    raw['schema'] = 'aa-projection-perf-capture/3'
    end = 1_000_000_000 + seconds * 1_000_000_000
    times = list(range(0, end + 1, pair_interval_ns))
    raw['av_series'] = {'pair_t_ns': times, 'pair_skew_ns': [12_000_000] * len(times),
                        'audio_intervals_ns': [[0, end + 1_000_000_000]]}
    drags = list(range(500_000_000, end + 5_000_000_000, 1_500_000_000))
    raw['workload'] = {'kind': 'moving-map', 'media_relaunches': 0, 'drags': len(drags),
                       'stimulus_started': True, 'phone_failure': None, 'drag_t_ns': drags,
                       'cleanup_failures': []}
    raw['concurrent_builds'] = []
    # The audio loss and underrun counters the wireless audio gate reads (#186).
    raw['events'].update({
        'audio_stall_dropouts': 0, 'audio_stall_dropped_chunks': 0, 'audio_stall_unrecovered': 0,
        'audio_catch_up_events': 0, 'audio_catch_up_frames': 0, 'audio_catch_up_ms': 0.0,
        # Clean wireless gate evidence (aa_audio_gate.Evidence): nothing lost, all known.
        'audio_gate': {'proven': {key: (84.0 if key == 'audio_latency_ms' else 0) for key in (
            'audio_stall_dropouts', 'audio_stall_unrecovered', 'audio_catch_up_events',
            'audio_playout_overflows', 'audio_stop_discards', 'audio_trimmed_frames',
            'audio_playout_underruns', 'audio_latency_ms')}, 'uncertain': []}})
    return raw


def capture_v4(seconds: int, provenance: dict[str, JSON], *,
               pair_interval_ns: int = 100_000_000) -> dict[str, JSON]:
    raw = capture_v3(seconds, provenance, pair_interval_ns=pair_interval_ns)
    raw['schema'] = 'aa-projection-perf-capture/4'
    raw['av_same_content_series'] = {'pacing': 'phone', 'unusable': 0,
                                    'offsets': [[t * 1_000_000_000, 12] for t in range(seconds + 2)]}
    return raw
