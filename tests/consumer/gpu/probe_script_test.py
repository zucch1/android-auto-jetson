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
            record = {'aus_total': 70, 'aus_queued': 70, 'pictures': 69, 'pictures_expected': 70,
                      'pictures_requested': 60, 'drain_complete': False, 'drain_completed_by': None,
                      'last_seen': False, 'outputs_outstanding': 0, 'error_buffers': 0, 'timed_out': True,
                      'completion_basis': 'none', 'completion_notes': [], 'pictures_after_eos_event': None,
                      'drain_attempts': [{'method': 'decoder_cmd_stop', 'request_errno': 0, 'pictures_before': 69,
                                          'pictures_after': 0, 'last_seen': False, 'eos_events': 0, 'waited_ms': 3000}],
                      'marker_buffers': [{'flags': '0x0000000000100000', 'bytesused': 0, 'after_drain_request': True}]}
            record.update(changes)
            return record

        def candidate(modifier, pitch, import_class):
            return {'modifier': modifier, 'pitch': pitch, 'pixel_pass': True, 'import_class': import_class,
                    'frames_compared': 60, 'psnr_min_db': 73.7, 'edge_min_db': 67.9, 'flipped_max_db': 4.9}

        evidence = base / 'json'
        evidence.mkdir()
        header = {'egl': {'vendor': 'V', 'version': '1.5', 'modifiers': []}, 'capture': {'buffers': []}}
        reason = 'pictures missing: 69 of 70 expected from the clip'
        (evidence / 'h264-1920x1080.json').write_text(json.dumps(dict(
            header, decode=decode(),
            result={'outcome': 'incomplete', 'exit_code': 3, 'failure_reasons': [], 'incomplete_reasons': [reason]},
            pitch_sensitivity=[
                {'modifier': '0xa', 'pitch_ignored_for_modifier': True, 'pitches_compared': [1920, 2048],
                 'pitches_import_failed': [], 'frames_compared': 3},
                {'modifier': '0xc', 'pitch_ignored_for_modifier': None, 'pitches_compared': [1920],
                 'pitches_import_failed': [2048], 'frames_compared': 3}],
            checked=[candidate('0xa', 1920, 0), candidate('0xa', 2048, 0), candidate('0xb', 1920, 0)],
            reopen=dict(decode(completion_basis='all_expected_pictures_then_idle_without_last',
                               completion_notes=['completed WITHOUT V4L2_BUF_FLAG_LAST: why'],
                               pictures_after_eos_event=0), ran=True, restart_pass=False, restarted_without_reqbufs=True,
                        source_changes_after_restart=0, identities_after_restart_match=False,
                        reexport_returned_held_fd=True, output_from_unrecorded_buffer=False,
                        restart_fail_reasons=['per-index allocation identities changed'],
                        checked=[dict(candidate('0xd', 1920, 0), flipped_max_db=56.2)]))))
        (evidence / 'h265-800x480.json').write_text(json.dumps(dict(
            header, decode=decode(), checked=[],
            result={'outcome': 'incomplete', 'exit_code': 3, 'failure_reasons': [],
                    'incomplete_reasons': ['reopen not run: the first decode delivered 69 of 70 expected pictures']},
            reopen={'ran': False, 'skip_reason': 'the first decode delivered 69 of 70 expected pictures'})))
        summary = bash('summarize_evidence "$1"', str(evidence))
        check(summary.returncode == 0, f'summarize_evidence failed: {summary.stderr}')
        for needle in ('identities_after_restart_match=False', 'reexport_returned_held_fd=True',
                       'restart_pass=False', f'INSUFFICIENT EVIDENCE: {reason}', 'result: incomplete (exit 3)',
                       'drain INCOMPLETE: no LAST', 'drain request decoder_cmd_stop: errno 0',
                       'pitch_ignored_for_modifier=0xa: pitches 1920,2048 gave bit-identical pixels',
                       'pitch_effect_untested_for_modifier=0xc: only pitch 1920 imported; import failed at 2048',
                       'completion basis all_expected_pictures_then_idle_without_last (NOT by V4L2_BUF_FLAG_LAST',
                       'NOTE: completed WITHOUT V4L2_BUF_FLAG_LAST: why', 'pictures dequeued after V4L2_EVENT_EOS: 0',
                       'PASS: 3 candidate(s), 1 distinct import result(s)', 'not independent passes',
                       'modifiers bit-identical: 0xa, 0xb', 'restart not passed: per-index allocation identities',
                       'reopen (§8 measured first): not run: the first decode delivered 69 of 70 expected pictures'):
            check(needle in summary.stdout, f'summary lacks {needle!r}: {summary.stdout!r}')
        check(summary.stdout.count('orientation not shown by this content') == 1,
              f'only the symmetric content is called out: {summary.stdout!r}')
        check('69 of 60' not in summary.stdout, f'summary words a surplus as a shortfall: {summary.stdout!r}')

        # Exit statuses read as words, with the probe's own last message.
        meanings = bash('for s in 0 1 2 3 139; do exit_meaning $s; done')
        check(meanings.stdout.splitlines() == ['evidence complete', 'decoder failure', 'setup error',
                                               'evidence incomplete', 'probe crashed or was killed'],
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
