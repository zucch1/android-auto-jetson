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

# Human summary of every probe JSON in a directory (run-probe.sh summary.txt).
summarize_evidence() { # json_dir
    python3 -I - "$1" <<'PY'
import json, pathlib, sys
for path in sorted(pathlib.Path(sys.argv[1]).glob('*.json')):
    try:
        data = json.loads(path.read_text())
    except ValueError as error:
        print(f'\n{path.name}: unreadable ({error})')
        continue
    capture = data.get('capture', {})
    print(f"\n== {path.stem} ==")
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
    decode = data.get('decode', {})
    print(f"decode: {decode}")
    if decode.get('insufficient_evidence'):
        print(f"INSUFFICIENT EVIDENCE: {decode.get('pictures')} of {decode.get('pictures_requested')} requested pictures")
    passing = [c for c in data.get('checked', []) if c.get('pixel_pass')]
    for candidate in passing:
        print(f"PASS modifier={candidate['modifier']} pitch={candidate['pitch']} frames={candidate['frames_compared']} "
              f"psnr_min={candidate.get('psnr_min_db')} edge_min={candidate.get('edge_min_db')} "
              f"flipped_max={candidate.get('flipped_max_db')}")
    if not passing:
        print('no candidate passed the pixel gate on the checked frames')
    reopen = data.get('reopen')
    if reopen:
        print(f"reopen (§8 measured first): restart_pass={reopen.get('restart_pass')} "
              f"restarted_without_reqbufs={reopen['restarted_without_reqbufs']} "
              f"source_changes_after_restart={reopen['source_changes_after_restart']} "
              f"pictures={reopen['pictures']}/{reopen['aus_queued']} "
              f"last_seen={reopen.get('last_seen')} timed_out={reopen.get('timed_out')} "
              f"drains_clean={reopen.get('drains_clean')} error_buffers={reopen.get('error_buffers')} "
              f"stop_failed={reopen.get('stop_failed')} "
              f"first_error_buffers={decode.get('error_buffers')} first_stop_failed={decode.get('stop_failed')} "
              f"identities_after_restart_match={reopen.get('identities_after_restart_match')} "
              f"reexport_returned_held_fd={reopen.get('reexport_returned_held_fd')} "
              f"unrecorded_buffer={reopen['output_from_unrecorded_buffer']} "
              f"pixel_pass={[c['pixel_pass'] for c in reopen['checked']]}")
PY
}
