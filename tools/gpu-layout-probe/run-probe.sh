#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Collect route A layout evidence on the Jetson for #85 allowlist entries
# (docs/gpu-video.md §3 rule 2, §8 "measured first", §15). Evidence only:
# nothing here approves an entry or changes the product. The owner approves
# entries from the summary and JSON this writes.
#
# Run on the Jetson from a checkout, in the desktop session (EGL needs the X
# server, E1/E11), with nothing else using the decoder:
#   DISPLAY=:0 tools/gpu-layout-probe/run-probe.sh [--out DIR] [--codecs "h264 h265"]
#       [--sizes "1280x720 1920x1080 800x480 2560x1440"] [--frames N] [--device DEV]
#       [--clip CODEC:WIDTHxHEIGHT:PATH]...
#
# Per codec and size it encodes two short asymmetric clips in software (same
# size, different parameter sets), decodes reference I420 in software, and
# runs gpu-layout-probe: layout record, modifier x pitch sweep with PSNR,
# and the §8 restart-without-REQBUFS experiment. Needs gst-launch-1.0 with
# videotestsrc, an H.264 software encoder (x264enc or openh264enc) and decoder
# (avdec_h264 or openh264dec); H.265 rows need x265enc and avdec_h265 or
# libde265dec, else they are recorded as skipped.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out="$PWD/gpu-layout-evidence-$(date +%Y%m%dT%H%M%S%z)"
codecs="h264 h265"
sizes="1280x720 1920x1080 800x480 2560x1440"
frames=60
device=/dev/v4l2-nvdec
user_clips=()
while [ $# -gt 0 ]; do
    case "$1" in
        --out) out=$2; shift 2 ;;
        --codecs) codecs=$2; shift 2 ;;
        --sizes) sizes=$2; shift 2 ;;
        --frames) frames=$2; shift 2 ;;
        --device) device=$2; shift 2 ;;
        --clip) user_clips+=("$2"); shift 2 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done

: "${DISPLAY:=:0}"
export DISPLAY
mkdir -p "$out/clips" "$out/json" "$out/logs"
summary="$out/summary.txt"
log() { printf '%s\n' "$*" | tee -a "$summary" >&2; }
have_element() { gst-inspect-1.0 "$1" >/dev/null 2>&1; }

command -v gst-launch-1.0 >/dev/null || { echo "gst-launch-1.0 is required" >&2; exit 2; }
[ -e "$device" ] || { echo "decoder device $device not found" >&2; exit 2; }

log "gpu-layout-probe evidence run $(date '+%Y-%m-%d %H:%M:%S %Z')"
log "output: $out"

# ---- platform fingerprint (the same fields PlatformFingerprint records) ----------
packages="nvidia-l4t-core nvidia-l4t-kernel nvidia-l4t-multimedia nvidia-l4t-multimedia-openrm nvidia-l4t-3d-core nvidia-l4t-gstreamer libv4l-0 libegl1"
{
    echo "nv_tegra_release: $(head -n1 /etc/nv_tegra_release 2>/dev/null || echo missing)"
    echo "kernel_release: $(uname -r)"
    for package in $packages; do
        version=$(dpkg-query -W -f='${Status}\t${Version}' "$package" 2>/dev/null | awk -F'\t' '$1=="install ok installed"{print $2}')
        echo "package: $package=${version:-absent}"
    done
    echo "libv4l2: $(readlink -f "$(ldconfig -p | awk '/libv4l2\.so\.0 /{print $NF; exit}')" 2>/dev/null || echo unresolved)"
    echo "gstreamer: $(gst-launch-1.0 --version | head -n1)"
    echo "tree: $(git -C "$here" rev-parse HEAD 2>/dev/null || echo unknown) $(git -C "$here" status --porcelain 2>/dev/null | wc -l | tr -d ' ') local changes"
    echo "display: $DISPLAY"
} > "$out/platform.txt"
cat "$out/platform.txt" >> "$summary"

"$here/build-probe.sh" "$out/bin" > "$out/logs/build.log" 2>&1 || { cat "$out/logs/build.log" >&2; exit 2; }
probe="$out/bin/gpu-layout-probe"
sha256sum "$probe" >> "$out/platform.txt"

encoder_for() { # codec quantizer
    case "$1" in
        h264)
            if have_element x264enc; then
                echo "x264enc pass=quant quantizer=$2 speed-preset=ultrafast tune=zerolatency bframes=0 key-int-max=60 ! h264parse"
            elif have_element openh264enc; then
                echo "openh264enc complexity=low gop-size=60 bitrate=$(( 200000 * (60 - $2) )) ! h264parse"
            fi ;;
        h265)
            if have_element x265enc; then
                echo "x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=bframes=0:qp=$2 ! h265parse"
            fi ;;
    esac
}
decoder_for() {
    case "$1" in
        h264) for element in avdec_h264 openh264dec; do have_element "$element" && { echo "h264parse ! $element"; return; }; done ;;
        h265) for element in avdec_h265 libde265dec; do have_element "$element" && { echo "h265parse ! $element"; return; }; done ;;
    esac
}

make_clip() { # codec width height pattern quantizer path
    local encoder
    encoder=$(encoder_for "$1" "$5")
    [ -n "$encoder" ] || return 1
    # shellcheck disable=SC2086 # the encoder string is a pipeline fragment
    gst-launch-1.0 -q videotestsrc num-buffers=$(( frames + 10 )) pattern="$4" horizontal-speed=4 \
        ! "video/x-raw,format=I420,width=$2,height=$3,framerate=60/1,colorimetry=bt709" \
        ! $encoder ! "video/x-$1,stream-format=byte-stream,alignment=au" ! filesink location="$6" \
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

run_probe() { # name codec clip reference second second_reference
    local json="$out/json/$1.json" status=0
    local args=(--device "$device" --codec "$2" --clip "$3" --check-frames "$frames" --out "$json")
    [ -n "$4" ] && args+=(--reference "$4")
    [ -n "$5" ] && args+=(--second-clip "$5")
    [ -n "$6" ] && args+=(--second-reference "$6")
    "$probe" "${args[@]}" > "$out/logs/$1.log" 2>&1 || status=$?
    log "probe $1: exit $status ($json)"
}

for codec in $codecs; do
    for size in $sizes; do
        width=${size%x*}
        height=${size#*x}
        name="$codec-$size"
        a="$out/clips/$name-a.$codec"
        b="$out/clips/$name-b.$codec"
        if ! make_clip "$codec" "$width" "$height" smpte 22 "$a" || ! make_clip "$codec" "$width" "$height" smpte75 34 "$b"; then
            log "skip $name: no software $codec encoder (x264enc/openh264enc, x265enc)"
            continue
        fi
        ref_a="$a.i420"
        ref_b="$b.i420"
        if ! make_reference "$codec" "$a" "$ref_a" || ! make_reference "$codec" "$b" "$ref_b"; then
            log "no software $codec decoder: $name runs without a pixel reference"
            ref_a=""
            ref_b=""
        fi
        run_probe "$name" "$codec" "$a" "$ref_a" "$b" "$ref_b"
        # References are large (hundreds of MB at 1440p): keep their digests, not the bytes.
        for reference in $ref_a $ref_b; do
            sha256sum "$reference" >> "$out/references-sha256.txt"
            rm -f "$reference"
        done
    done
done
for entry in "${user_clips[@]}"; do
    codec=${entry%%:*}
    rest=${entry#*:}
    path=${rest#*:}
    name="user-$codec-$(basename "$path")"
    ref="$out/clips/$name.i420"
    make_reference "$codec" "$path" "$ref" || ref=""
    run_probe "$name" "$codec" "$path" "$ref" "" ""
    if [ -n "$ref" ]; then
        sha256sum "$ref" >> "$out/references-sha256.txt"
        rm -f "$ref"
    fi
done
(cd "$out/clips" && sha256sum ./* > ../clips-sha256.txt 2>/dev/null) || true

# ---- summary ----------------------------------------------------------------------
python3 -I - "$out/json" >> "$summary" <<'PY'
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
    passing = [c for c in data.get('checked', []) if c.get('pixel_pass')]
    for candidate in passing:
        print(f"PASS modifier={candidate['modifier']} pitch={candidate['pitch']} frames={candidate['frames_compared']} "
              f"psnr_min={candidate.get('psnr_min_db')} edge_min={candidate.get('edge_min_db')} "
              f"flipped_max={candidate.get('flipped_max_db')}")
    if not passing:
        print('no candidate passed the pixel gate on the checked frames')
    reopen = data.get('reopen')
    if reopen:
        print(f"reopen (§8 measured first): restarted_without_reqbufs={reopen['restarted_without_reqbufs']} "
              f"source_changes_after_restart={reopen['source_changes_after_restart']} "
              f"pictures={reopen['pictures']}/{reopen['aus_queued']} "
              f"unrecorded_buffer={reopen['output_from_unrecorded_buffer']} "
              f"pixel_pass={[c['pixel_pass'] for c in reopen['checked']]}")
PY
log ""
log "Evidence in $out (summary.txt, platform.txt, json/, logs/, clips-sha256.txt)."
log "Nothing here approves an allowlist entry; the owner decides from this evidence."
