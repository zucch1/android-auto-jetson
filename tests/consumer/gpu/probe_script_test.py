#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression tests for tools/gpu-layout-probe/probe-lib.sh (#85 PR 4a review).

- package_version must answer "absent" for an uninstalled package under
  `set -euo pipefail` instead of aborting the run.
- parameter_sets_differ must tell identical from different H.264/H.265
  parameter sets, and the real software-encoder variants "a" and "b" must
  differ where an encoder is installed.
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
LIB = ROOT / 'tools' / 'gpu-layout-probe' / 'probe-lib.sh'
failures: list[str] = []


def bash(script: str, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(['bash', '-c', f'set -euo pipefail\n. "{LIB}"\n{script}', 'probe-lib-test', *args],
                          capture_output=True, text=True, timeout=120)


def check(condition: bool, what: str) -> None:
    if not condition:
        failures.append(what)


def nal(header: bytes, payload: bytes) -> bytes:
    return b'\x00\x00\x00\x01' + header + payload


def main() -> int:
    if shutil.which('dpkg-query'):
        result = bash('v=$(package_version aa-no-such-package-85); echo "version=$v"; echo after')
        check(result.returncode == 0, f'package_version aborted the script: rc={result.returncode} {result.stderr}')
        check('version=absent' in result.stdout and 'after' in result.stdout,
              f'uninstalled package not reported absent: {result.stdout!r}')
        # #297 F3: also called directly, where errexit applies (inside $(...)
        # it does not), so an aborting lookup fails this check.
        direct = bash('package_version aa-no-such-package-85\necho after')
        check(direct.returncode == 0 and direct.stdout.split() == ['absent', 'after'],
              f'direct package_version call aborted: rc={direct.returncode} {direct.stdout!r}')
        installed = bash('package_version bash')
        check(installed.returncode == 0 and installed.stdout.strip() not in ('', 'absent'),
              f'installed package not found: {installed.stdout!r}')
    else:
        print('SKIP package_version: no dpkg-query')

    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        idr = nal(b'\x65', b'\x88\x84\x00')
        h264_a = nal(b'\x67', b'\x42\x00\x1f') + nal(b'\x68', b'\xce\x38\x80') + idr
        h264_b = nal(b'\x67', b'\x64\x00\x28') + nal(b'\x68', b'\xee\x3c\x80') + idr
        hevc_idr = nal(b'\x26\x01', b'\xaf')
        h265_a = nal(b'\x40\x01', b'\x0c') + nal(b'\x42\x01', b'\x01') + nal(b'\x44\x01', b'\xc1') + hevc_idr
        h265_b = nal(b'\x40\x01', b'\x0c') + nal(b'\x42\x01', b'\x01') + nal(b'\x44\x01', b'\xc3') + hevc_idr
        files = {name: base / name for name in ('a.h264', 'b.h264', 'a.h265', 'b.h265', 'none.h264')}
        files['a.h264'].write_bytes(h264_a)
        files['b.h264'].write_bytes(h264_b)
        files['a.h265'].write_bytes(h265_a)
        files['b.h265'].write_bytes(h265_b)
        files['none.h264'].write_bytes(idr)
        cases = [('h264', 'a.h264', 'a.h264', 1), ('h264', 'a.h264', 'b.h264', 0),
                 ('h265', 'a.h265', 'a.h265', 1), ('h265', 'a.h265', 'b.h265', 0),
                 ('h264', 'a.h264', 'none.h264', 2)]
        for codec, first, second, expected in cases:
            result = bash('parameter_sets_differ "$@"', codec, str(files[first]), str(files[second]))
            check(result.returncode == expected,
                  f'parameter_sets_differ {codec} {first} {second}: rc={result.returncode}, want {expected}')

        # #297 F6: the summary shows the restart identity results. Reasons come
        # from the probe, so "69 of 60 requested" can never read as a shortfall.
        def decode(**changes):
            record = {'drain_method': 'empty_output_buffer', 'aus_total': 70, 'aus_queued': 70, 'pictures': 69,
                      'pictures_expected': 70, 'expected_source': 'clip_generation', 'pictures_generated': 70,
                      'pictures_in_reference': 70, 'pictures_splitter': 70, 'identities_missing': 1,
                      'identities_repeated': 0, 'identities_unknown': 0, 'pictures_requested': 60,
                      'drain_complete': False, 'drain_completed_by': None, 'last_seen': False,
                      'outputs_outstanding': 0, 'error_buffers': 0, 'output_error_buffers': 2,
                      'drain_refused': False, 'timed_out': True,
                      'quiet_ms': 0,
                      'qualifying_idle_ms': 3000, 'io_failures': ['VIDIOC_DQBUF(CAPTURE) failed: errno 5'],
                      'completion_basis': 'none', 'completion_notes': [], 'pictures_after_eos_event': None,
                      'drain_attempts': [{'method': 'decoder_cmd_stop', 'request_errno': 0,
                                          'capture_streaming_at_request': True, 'pictures_before': 69,
                                          'pictures_after': 0, 'outputs_outstanding_before': 4, 'last_seen': False,
                                          'eos_events': 0, 'waited_ms': 3000}],
                      'marker_buffers': [{'flags': '0x0000000000100000', 'bytesused': 0, 'after_drain_request': True}]}
            record.update(changes)
            return record

        def candidate(modifier, pitch, matching_class):
            return {'modifier': modifier, 'pitch': pitch, 'pixel_pass': True, 'matching_class': matching_class,
                    'frames_compared': 60, 'sampled_frames': 60, 'sampled_indices': 7, 'indices_total': 7,
                    'psnr_min_db': 73.7, 'edge_min_db': 67.9, 'flipped_max_db': 4.9}

        def finding(modifier, kind, compared, failed=(), reason=None):
            return {'modifier': modifier, 'finding': kind, 'pitches_compared': list(compared),
                    'pitches_import_failed': list(failed), 'frames_compared': 12, 'indices_covered': 7,
                    'indices_total': 7, 'untested_reason': reason}

        evidence = base / 'json'
        evidence.mkdir()
        header = {'probe_version': 2, 'egl': {'vendor': 'V', 'version': '1.5', 'modifiers': []},
                  'capture': {'buffers': []}}
        # Version-1 evidence left in a reused output directory (its pitch
        # records have no 'finding') is skipped with one line, not a crash.
        (evidence / 'a-old.json').write_text(json.dumps({
            'probe_version': 1, 'egl': header['egl'], 'capture': {'buffers': []}, 'decode': {'pictures': 69},
            'pitch_sensitivity': [{'modifier': '0xa', 'pitch_ignored_for_modifier': True,
                                   'pitches_compared': [1920], 'pitches_import_failed': [], 'frames_compared': 3}]}))
        reason = 'pictures missing: 69 of 70 expected from the clip'
        fingerprint = 'l4t=R39.2.2;module=;decoder_library=/lib/test.so;decoder_library_digest=fnv1a64:0000000000000000:1'
        trial = dict(decode(drain_method='decoder_cmd_stop'), method='decoder_cmd_stop', failure_reasons=[],
                     incomplete_reasons=['drain incomplete: trial reason'])
        (evidence / 'h264-1920x1080.json').write_text(json.dumps(dict(
            header, platform_fingerprint=fingerprint, trials=[trial], decode=decode(),
            result={'outcome': 'incomplete', 'exit_code': 3, 'failure_reasons': [], 'incomplete_reasons': [reason]},
            pitch_sensitivity=[
                finding('0xa', 'matching_sampled_pixels', [1920, 2048]),
                finding('0xb', 'matching_sampled_pixels', [1920, 2048]),
                finding('0xc', 'untested', [1920], [2048], 'fewer than two pitches imported every sampled frame'),
                finding('0xe', 'pixels_differ', [1920, 2048])],
            checked=[candidate('0xa', 1920, 0), candidate('0xa', 2048, 0), candidate('0xb', 1920, 0),
                     candidate('0xf', 1920, None)],
            reopen=dict(decode(completion_basis='all_expected_pictures_then_idle_without_last',
                               completion_notes=['completed WITHOUT V4L2_BUF_FLAG_LAST: why'],
                               pictures_after_eos_event=0, error_buffers=1), ran=True,
                        restart_pass=False, restarted_without_reqbufs=True, source_changes_after_restart=0,
                        identities_after_restart_match=False, reexport_returned_held_fd=True,
                        output_from_unrecorded_buffer=False, drains_clean=False, pixels_checked=True,
                        identity_planes_checked=14,
                        restart_fail_reasons=['per-index, per-plane allocation identities changed'],
                        checked=[dict(candidate('0xd', 1920, 0), flipped_max_db=56.2)]))))
        (evidence / 'h265-800x480.json').write_text(json.dumps(dict(
            header, platform_fingerprint=None, decode=decode(), checked=[],
            result={'outcome': 'incomplete', 'exit_code': 3, 'failure_reasons': [],
                    'incomplete_reasons': ['reopen not run: why not']},
            reopen={'ran': False, 'skip_reason': 'why not'})))
        summary = bash('summarize_evidence "$1"', str(evidence))
        check(summary.returncode == 0, f'summarize_evidence failed: {summary.stderr}')
        for needle in ('identities_after_restart_match=False', 'reexport_returned_held_fd=True',
                       f'platform_fingerprint: {fingerprint}', 'platform_fingerprint: unavailable',
                       'restart_pass=False', f'INSUFFICIENT EVIDENCE: {reason}', 'result: incomplete (exit 3)',
                       'drain trial 1 (decoder_cmd_stop, fresh handle, no pixel work)', 'trial: drain incomplete',
                       'measured decode (empty_output_buffer)', 'drain INCOMPLETE: no LAST',
                       'drain request decoder_cmd_stop: errno 0, CAPTURE streaming True',
                       'picture timestamps: missing 1', 'I/O failure: VIDIOC_DQBUF(CAPTURE)',
                       'pitch: matching sampled pixels over 12 frames / 7 of 7 CAPTURE indices (not layout equivalence), '
                       'pitches 1920,2048: 0xa,0xb',
                       'pitch: effect untested (fewer than two pitches imported every sampled frame), pitches 1920; '
                       'import failed at 2048: 0xc', 'pitch: sampled pixels differ, pitches 1920,2048: 0xe',
                       'PASS: 4 candidate(s), 2 group(s)', 'counted as one result, not as layout equivalence',
                       'modifiers with matching sampled pixels over 60 frames / 7 of 7 CAPTURE indices: 0xa, 0xb',
                       'sample too small to compare', 'drains_clean=False', 'error_buffers=1', 'first_drain_refused=False',
                       'identity_planes_checked=14',
                       'completion basis all_expected_pictures_then_idle_without_last (NOT by V4L2_BUF_FLAG_LAST',
                       'NOTE: completed WITHOUT V4L2_BUF_FLAG_LAST: why', 'pictures dequeued after V4L2_EVENT_EOS: 0',
                       'restart not passed: per-index, per-plane allocation identities',
                       'reopen (§8 measured first): not run: why not', 'error buffers CAPTURE 1 OUTPUT 2',
                       'output_error_buffers=2', 'first_output_error_buffers=2',
                       'a-old.json: skipped, unsupported evidence format (probe_version 1; this summary reads 2)',
                       '== h265-800x480 =='):
            check(needle in summary.stdout, f'summary lacks {needle!r}: {summary.stdout!r}')
        check(summary.stdout.count('orientation not shown by this content') == 1,
              f'only the symmetric content is called out: {summary.stdout!r}')
        check('69 of 60' not in summary.stdout and 'bit-identical' not in summary.stdout,
              f'summary overstates: {summary.stdout!r}')

        # Exit statuses read as words, with the probe's own last message.
        meanings = bash('for s in 0 1 2 3 4 139; do exit_meaning $s; done')
        check(meanings.stdout.splitlines() == ['evidence complete', 'decoder or restart failure', 'setup error',
                                               'evidence incomplete', 'decoded only, no pixel evidence',
                                               'probe crashed or was killed'],
              f'exit meanings: {meanings.stdout!r}')
        log_file = base / 'probe.log'
        log_file.write_text('library noise\ngpu-layout-probe: result: incomplete: why\nmore noise\n')
        reason_line = bash('probe_reason "$1"', str(log_file))
        check(reason_line.stdout.strip() == 'gpu-layout-probe: result: incomplete: why',
              f'probe_reason: {reason_line.stdout!r}')
        log_file.write_text('')
        empty = bash('probe_reason "$1"', str(log_file))
        check(empty.returncode == 0 and empty.stdout.strip() == 'no message', f'probe_reason empty: {empty.stdout!r}')

        if shutil.which('gst-launch-1.0'):
            for codec in ('h264', 'h265'):
                clip_a, clip_b = base / f'real-a.{codec}', base / f'real-b.{codec}'
                made = bash(f'make_clip {codec} 320 240 smpte a 4 "$1" && make_clip {codec} 320 240 smpte75 b 4 "$2"',
                            str(clip_a), str(clip_b))
                if made.returncode != 0:
                    print(f'SKIP real {codec} variants: no software encoder')
                    continue
                result = bash('parameter_sets_differ "$@"', codec, str(clip_a), str(clip_b))
                check(result.returncode == 0, f'real {codec} variants a and b share parameter sets')
        else:
            print('SKIP real encoder variants: no gst-launch-1.0')

    for failure in failures:
        print(f'FAIL: {failure}', file=sys.stderr)
    if not failures:
        print('probe-lib tests: PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
