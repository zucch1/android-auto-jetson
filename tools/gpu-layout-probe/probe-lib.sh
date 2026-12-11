#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Helpers of run-probe.sh, sourced by it and by tests/consumer/gpu/probe_script_test.py.
# Every function is safe under `set -euo pipefail`.

have_element() { gst-inspect-1.0 "$1" >/dev/null 2>&1; }

# Installed version of a Debian package, or "absent". A package that is not
# installed (or unknown to dpkg) is a normal answer, never an error.
package_version() {
    local status
    status=$(dpkg-query -W -f='${Status}\t${Version}\n' "$1" 2>/dev/null || true)
    awk -F'\t' '$1 == "install ok installed" { print $2; found = 1 } END { if (!found) print "absent" }' <<< "$status"
}

# Pipeline fragment of a software encoder. Variant "a" and "b" must give the
# same coded size and DPB shape but different parameter sets (§8: a real IDR
# with other parameter sets); parameter_sets_differ checks that they do.
encoder_for() { # codec variant
    case "$1:$2" in
        h264:a)
            if have_element x264enc; then
                echo "x264enc pass=quant quantizer=22 speed-preset=ultrafast tune=zerolatency bframes=0 key-int-max=60 ! video/x-h264,profile=main ! h264parse"
            elif have_element openh264enc; then
                echo "openh264enc complexity=low gop-size=60 bitrate=8000000 ! h264parse"
            fi ;;
        h264:b)
            if have_element x264enc; then
                echo "x264enc pass=quant quantizer=34 speed-preset=ultrafast tune=zerolatency bframes=0 key-int-max=60 ! video/x-h264,profile=high ! h264parse"
            elif have_element openh264enc; then
                echo "openh264enc complexity=high gop-size=30 bitrate=2000000 qp-min=20 ! h264parse"
            fi ;;
        h265:a)
            have_element x265enc && echo "x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=bframes=0:qp=22 ! h265parse" ;;
        h265:b)
            have_element x265enc && echo "x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=bframes=0:qp=34:sao=0:cbqpoffs=2 ! h265parse" ;;
    esac
    return 0
}

decoder_for() { # codec
    local element
    case "$1" in
        h264) for element in avdec_h264 openh264dec; do have_element "$element" && { echo "h264parse ! $element"; return 0; }; done ;;
        h265) for element in avdec_h265 libde265dec; do have_element "$element" && { echo "h265parse ! $element"; return 0; }; done ;;
    esac
    return 0
}

make_clip() { # codec width height pattern variant frames path
    local encoder
    encoder=$(encoder_for "$1" "$5")
    [ -n "$encoder" ] || return 1
    # shellcheck disable=SC2086 # the encoder string is a pipeline fragment
    gst-launch-1.0 -q videotestsrc num-buffers="$6" pattern="$4" horizontal-speed=4 \
        ! "video/x-raw,format=I420,width=$2,height=$3,framerate=60/1,colorimetry=bt709" \
        ! $encoder ! "video/x-$1,stream-format=byte-stream,alignment=au" ! filesink location="$7" \
        > /dev/null 2>&1
}

make_reference() { # codec clip path
    local decoder
    decoder=$(decoder_for "$1")
    [ -n "$decoder" ] || return 1
    # shellcheck disable=SC2086
    gst-launch-1.0 -q filesrc location="$2" ! $decoder ! videoconvert ! video/x-raw,format=I420 \
        ! filesink location="$3" > /dev/null 2>&1
}

# Exit 0 when the two Annex-B clips' first parameter sets (H.264 SPS/PPS,
# H.265 VPS/SPS/PPS) differ, 1 when they are identical, 2 when either clip
# has none.
parameter_sets_differ() { # codec clip_a clip_b
    python3 -I - "$@" <<'PY'
import sys

def parameter_sets(path, codec):
    data = open(path, 'rb').read()
    starts = []
    i = 0
    while True:
        i = data.find(b'\x00\x00\x01', i)
        if i < 0:
            break
        starts.append(i + 3)
        i += 3
    found = {}
    for n, start in enumerate(starts):
        end = starts[n + 1] - 3 if n + 1 < len(starts) else len(data)
        nal = data[start:end].rstrip(b'\x00')
        if not nal:
            continue
        kind = nal[0] & 0x1f if codec == 'h264' else (nal[0] >> 1) & 0x3f
        wanted = (7, 8) if codec == 'h264' else (32, 33, 34)
        if kind in wanted and kind not in found:
            found[kind] = nal
    return found

codec, a, b = sys.argv[1:4]
first, second = parameter_sets(a, codec), parameter_sets(b, codec)
if not first or not second:
    sys.exit(2)
sys.exit(0 if first != second else 1)
PY
}

# What a probe exit status means (probe.cpp kExit*; 2 is a setup error).
exit_meaning() { # status
    case "$1" in
        0) echo "evidence complete" ;;
        1) echo "decoder or restart failure" ;;
        2) echo "setup error" ;;
        3) echo "evidence incomplete" ;;
        4) echo "decoded only, no pixel evidence" ;;
        *) echo "probe crashed or was killed" ;;
    esac
}

# The probe's own last message (its "result:" line, or why it gave up).
probe_reason() { # log
    local line
    line=$(grep '^gpu-layout-probe: ' "$1" 2>/dev/null | tail -n1 || true)
    [ -n "$line" ] || line=$(tail -n1 "$1" 2>/dev/null || true)
    printf '%s\n' "${line:-no message}"
}

# Human summary of every probe JSON in a directory (run-probe.sh summary.txt).
summarize_evidence() { # json_dir
    python3 -I - "$1" <<'PY'
import json, pathlib, sys

def print_decode(label, decode):
    if 'pictures_expected' not in decode:
        print(f'{label}: {decode}')
        return
    drained = (f"LAST from {decode['drain_completed_by']}" if decode.get('drain_completed_by')
               else ('LAST seen' if decode.get('last_seen') else 'no LAST'))
    drained += f", completion basis {decode.get('completion_basis', 'not recorded')}"
    print(f"{label}: pictures {decode['pictures']} (expected {decode['pictures_expected']} from "
          f"{decode.get('expected_source', 'not recorded')}, requested {decode['pictures_requested']}); "
          f"access units {decode['aus_queued']}/{decode['aus_total']}; "
          f"drain {'complete' if decode['drain_complete'] else 'INCOMPLETE'}: {drained}, "
          f"OUTPUT outstanding {decode['outputs_outstanding']}, error buffers CAPTURE {decode['error_buffers']} "
          f"OUTPUT {decode.get('output_error_buffers')}, "
          f"timed_out={decode['timed_out']}")
    print(f"  picture timestamps: missing {decode.get('identities_missing')}, repeated "
          f"{decode.get('identities_repeated')}, unknown {decode.get('identities_unknown')}; counts: generation "
          f"{decode.get('pictures_generated')}, software decode {decode.get('pictures_in_reference')}, splitter "
          f"{decode.get('pictures_splitter')}; quiet period {decode.get('quiet_ms')} ms "
          f"(qualifying {decode.get('qualifying_idle_ms')} ms)")
    for failure in decode.get('io_failures', []):
        print(f'  I/O failure: {failure}')
    for attempt in decode.get('drain_attempts', []):
        print(f"  drain request {attempt['method']}: errno {attempt['request_errno']}, CAPTURE streaming "
              f"{attempt.get('capture_streaming_at_request')}, pictures before/after "
              f"{attempt['pictures_before']}/{attempt['pictures_after']}, OUTPUT outstanding at request "
              f"{attempt.get('outputs_outstanding_before')}, LAST={attempt['last_seen']}, "
              f"EOS events {attempt['eos_events']}, waited {attempt['waited_ms']} ms")
    if decode.get('pictures_after_eos_event') is not None:
        print(f"  pictures dequeued after V4L2_EVENT_EOS: {decode['pictures_after_eos_event']}")
    for note in decode.get('completion_notes', []):
        print(f'  NOTE: {note}')
    for marker in decode.get('marker_buffers', []):
        print(f"  CAPTURE marker buffer: flags {marker['flags']} bytesused {marker['bytesused']} "
              f"after_drain_request={marker['after_drain_request']}")

def sample_text(entry, frames_key, indices_key):
    return f"{entry.get(frames_key)} frames / {entry.get(indices_key)} of {entry.get('indices_total')} CAPTURE indices"

def print_pitch(findings):
    # One line per distinct finding, listing the modifiers it holds for.
    lines = {}
    for finding in findings:
        compared = ','.join(map(str, finding['pitches_compared'])) or 'none'
        failed = ','.join(map(str, finding['pitches_import_failed']))
        suffix = f'; import failed at {failed}' if failed else ''
        if finding['finding'] == 'matching_sampled_pixels':
            text = (f"pitch: matching sampled pixels over {sample_text(finding, 'frames_compared', 'indices_covered')} "
                    f"(not layout equivalence), pitches {compared}{suffix}")
        elif finding['finding'] == 'pixels_differ':
            text = f'pitch: sampled pixels differ, pitches {compared}{suffix}'
        elif finding['pitches_compared']:
            text = f"pitch: effect untested ({finding.get('untested_reason')}), pitches {compared}{suffix}"
        else:
            continue
        lines.setdefault(text, []).append(finding['modifier'] or 'no-modifier')
    for text, modifiers in lines.items():
        print(f"{text}: {','.join(modifiers)}")

def print_passes(label, checked, threshold):
    passing = [c for c in checked if c.get('pixel_pass')]
    if not passing:
        print(f'{label}no candidate passed the pixel gate on the checked frames')
        return
    classes = {}
    for position, candidate in enumerate(passing):
        key = candidate.get('matching_class')
        classes.setdefault(('alone', position) if key is None else ('class', key), []).append(candidate)
    print(f'{label}PASS: {len(passing)} candidate(s), {len(classes)} group(s) of sampled-pixel results')
    for number, (key, members) in enumerate(classes.items(), 1):
        first = members[0]
        print(f"{label}PASS group {number}: frames={first['frames_compared']} psnr_min={first.get('psnr_min_db')} "
              f"edge_min={first.get('edge_min_db')} flipped_max={first.get('flipped_max_db')}")
        for member in members:
            print(f"    modifier={member['modifier']} pitch={member['pitch']}")
        flipped = first.get('flipped_max_db')
        if flipped is not None and float(flipped) >= threshold:
            print('    orientation not shown by this content: the vertically flipped comparison also reaches '
                  f'the {threshold} dB gate')
        if key[0] == 'alone':
            print('    sample too small to compare this candidate with others')
        elif len(members) > 1:
            sample = sample_text(first, 'sampled_frames', 'sampled_indices')
            print(f'    these {len(members)} candidates: matching sampled pixels over {sample}; '
                  'counted as one result, not as layout equivalence')
            modifiers = sorted({str(m['modifier']) for m in members})
            if len(modifiers) > 1:
                print(f"    modifiers with matching sampled pixels over {sample}: {', '.join(modifiers)}")

for path in sorted(pathlib.Path(sys.argv[1]).glob('*.json')):
    try:
        data = json.loads(path.read_text())
    except ValueError as error:
        print(f'\n{path.name}: unreadable ({error})')
        continue
    version = data.get('probe_version') if isinstance(data, dict) else None
    if version != 2:
        print(f'\n{path.name}: skipped, unsupported evidence format (probe_version {version}; this summary reads 2)')
        continue
    capture = data.get('capture', {})
    print(f"\n== {path.stem} ==")
    print(f"platform_fingerprint: {data.get('platform_fingerprint') or 'unavailable'}")
    print(f"egl: {data['egl']['vendor']} {data['egl']['version']}; listed modifiers: "
          + ', '.join(m['modifier'] for m in data['egl']['modifiers']))
    print(f"capture: {capture.get('pixelformat')} {capture.get('width')}x{capture.get('height')} "
          f"planes={capture.get('num_planes')} bytesperline={capture.get('bytesperline')} "
          f"visible={capture.get('visible')} min_buffers={capture.get('min_buffers_for_capture')} "
          f"granted={capture.get('granted')}")
    buffers = capture.get('buffers', [])
    sizes = sorted({p['allocation_size'] for b in buffers for p in b['planes']})
    inodes_per_buffer = sorted({len({p['inode'] for p in b['planes']}) for b in buffers})
    print(f"allocation sizes: {sizes}; distinct inodes per buffer: {inodes_per_buffer}; "
          f"plane1 offset: {capture.get('plane1_offset')}; row alignments by pitch: {capture.get('plane1_row_alignments')}")
    for number, trial in enumerate(data.get('trials', []), 1):
        print_decode(f"drain trial {number} ({trial['method']}, fresh handle, no pixel work)", trial)
        for reason in trial.get('failure_reasons', []) + trial.get('incomplete_reasons', []):
            print(f'  trial: {reason}')
    decode = data.get('decode', {})
    print_decode(f"measured decode ({decode.get('drain_method', 'method not recorded')})", decode)
    result = data.get('result')
    if result:
        print(f"result: {result['outcome']} (exit {result['exit_code']})")
        for reason in result['failure_reasons']:
            print(f"FAILURE: {reason}")
        for reason in result['incomplete_reasons']:
            print(f"INSUFFICIENT EVIDENCE: {reason}")
    print_pitch(data.get('pitch_sensitivity', []))
    threshold = data.get('pixel_threshold_db', 50.0)
    print_passes('', data.get('checked', []), threshold)
    reopen = data.get('reopen')
    if not reopen:
        print('reopen (§8 measured first): not run: no second clip was given')
    elif not reopen.get('ran', True):
        print(f"reopen (§8 measured first): not run: {reopen.get('skip_reason') or 'the restart itself failed (see FAILURE)'}")
    else:
        basis = reopen.get('completion_basis', 'not recorded')
        caveat = (' (NOT by V4L2_BUF_FLAG_LAST, which design §8 step 2 names)'
                  if basis.endswith('without_last') else '')
        print(f"reopen (§8 measured first): restart_pass={reopen.get('restart_pass')} completion basis {basis}{caveat} "
              f"restarted_without_reqbufs={reopen['restarted_without_reqbufs']} "
              f"drains_clean={reopen.get('drains_clean')} pixels_checked={reopen.get('pixels_checked')} "
              f"error_buffers={reopen.get('error_buffers')} output_error_buffers={reopen.get('output_error_buffers')} "
              f"drain_refused={reopen.get('drain_refused')} "
              f"first_output_error_buffers={decode.get('output_error_buffers')} "
              f"first_error_buffers={decode.get('error_buffers')} first_drain_refused={decode.get('drain_refused')} "
              f"identity_planes_checked={reopen.get('identity_planes_checked')} "
              f"source_changes_after_restart={reopen['source_changes_after_restart']} "
              f"identities_after_restart_match={reopen.get('identities_after_restart_match')} "
              f"reexport_returned_held_fd={reopen.get('reexport_returned_held_fd')} "
              f"unrecorded_buffer={reopen['output_from_unrecorded_buffer']}")
        print_decode('reopen decode', reopen)
        for reason in reopen.get('restart_fail_reasons', []):
            print(f"restart not passed: {reason}")
        print_passes('reopen ', reopen.get('checked', []), threshold)
PY
}
