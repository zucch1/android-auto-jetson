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
#       [--drain auto|LIST of cmd-stop,empty-output] [--idle-ms N] [--clip CODEC:WIDTHxHEIGHT:PATH]...
# Each drain method but the last is first tried alone on a fresh handle; the
# first with an accepted request, a clean drain and every expected picture back
# exactly once is the one measured, else the last. An --idle-ms below 3000 makes
# the run diagnostic.
#
# Each row's probe exit status (this script itself only fails on setup errors):
#   0 evidence complete
#   1 decoder or restart failure: an ERROR buffer on either queue, an I/O
#     failure, wrong, repeated or extra pictures, no pixel pass, or after the
#     restart a SOURCE_CHANGE or moved or unrecorded allocations
#   2 setup error
#   3 evidence incomplete or diagnostic: anything missing or unfinished in
#     the platform fingerprint or either decode. A picture lost after the
#     restart is 3 (restart_pass=false),
#     as a picture lost before it is; 1 wins when both apply.
#   4 decoded only: no pixel check, so no layout evidence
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
drain=auto
idle_ms=3000
user_clips=()
while [ $# -gt 0 ]; do
    case "$1" in
        --out) out=$2; shift 2 ;;
        --codecs) codecs=$2; shift 2 ;;
        --sizes) sizes=$2; shift 2 ;;
        --frames) frames=$2; shift 2 ;;
        --device) device=$2; shift 2 ;;
        --drain) drain=$2; shift 2 ;;
        --idle-ms) idle_ms=$2; shift 2 ;;
        --clip) user_clips+=("$2"); shift 2 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done

: "${DISPLAY:=:0}"
export DISPLAY
mkdir -p "$out/clips" "$out/json" "$out/logs"
summary="$out/summary.txt"
log() { printf '%s\n' "$*" | tee -a "$summary" >&2; }
# shellcheck source=tools/gpu-layout-probe/probe-lib.sh
. "$here/probe-lib.sh"

command -v gst-launch-1.0 >/dev/null || { echo "gst-launch-1.0 is required" >&2; exit 2; }
[ -e "$device" ] || { echo "decoder device $device not found" >&2; exit 2; }

log "gpu-layout-probe evidence run $(date '+%Y-%m-%d %H:%M:%S %Z')"
log "output: $out"

# ---- host diagnostics (the probe records the product fingerprint in each row's JSON) ----
packages="nvidia-l4t-core nvidia-l4t-kernel nvidia-l4t-multimedia nvidia-l4t-multimedia-openrm nvidia-l4t-3d-core nvidia-l4t-gstreamer libv4l-0 libegl1"
{
    echo "nv_tegra_release: $(head -n1 /etc/nv_tegra_release 2>/dev/null || echo missing)"
    echo "kernel_release: $(uname -r)"
    for package in $packages; do
        echo "package: $package=$(package_version "$package")"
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
# Record source digests even in a checkout without git metadata.
(cd "$here" && sha256sum -- *.cpp *.hpp *.sh) >> "$out/platform.txt"
(cd "$here/../.." && sha256sum -- src/consumer/gpu/{PlatformProbe,LayoutAllowlist,FrameDescriptor}.cpp) >> "$out/platform.txt"

run_probe() { # name codec clip reference second second_reference generated_pictures
    local json="$out/json/$1.json" status=0
    local args=(--device "$device" --codec "$2" --clip "$3" --check-frames "$frames" --drain "$drain" --idle-ms "$idle_ms" --out "$json")
    [ -n "$4" ] && args+=(--reference "$4")
    [ -n "$5" ] && args+=(--second-clip "$5")
    [ -n "$6" ] && args+=(--second-reference "$6")
    # The generated clips' picture count, independent of the probe's splitter;
    # for user clips the software decode's frame count stands in.
    if [ -n "$7" ]; then
        args+=(--expected-pictures "$7")
        [ -n "$5" ] && args+=(--second-expected-pictures "$7")
    fi
    "$probe" "${args[@]}" > "$out/logs/$1.log" 2>&1 || status=$?
    log "probe $1: exit $status, $(exit_meaning "$status") ($json)"
    log "    $(probe_reason "$out/logs/$1.log")"
}

for codec in $codecs; do
    for size in $sizes; do
        width=${size%x*}
        height=${size#*x}
        name="$codec-$size"
        a="$out/clips/$name-a.$codec"
        b="$out/clips/$name-b.$codec"
        if ! make_clip "$codec" "$width" "$height" smpte a $(( frames + 10 )) "$a" \
                || ! make_clip "$codec" "$width" "$height" smpte75 b $(( frames + 10 )) "$b"; then
            log "skip $name: no software $codec encoder (x264enc/openh264enc, x265enc)"
            continue
        fi
        differ=0
        parameter_sets_differ "$codec" "$a" "$b" || differ=$?
        if [ "$differ" -ne 0 ]; then
            # §8 needs a real IDR with OTHER parameter sets: without them the
            # restart experiment would prove nothing, so it is not run.
            log "$name: clips a and b have identical (or no) parameter sets; restart experiment not run"
            rm -f "$b"
            b=""
        fi
        ref_a="$a.i420"
        ref_b="$b.i420"
        [ -n "$b" ] || ref_b=""
        if ! make_reference "$codec" "$a" "$ref_a" || { [ -n "$b" ] && ! make_reference "$codec" "$b" "$ref_b"; }; then
            log "no software $codec decoder: $name runs without a pixel reference"
            ref_a=""
            ref_b=""
        fi
        run_probe "$name" "$codec" "$a" "$ref_a" "$b" "$ref_b" $(( frames + 10 ))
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
    run_probe "$name" "$codec" "$path" "$ref" "" "" ""
    if [ -n "$ref" ]; then
        sha256sum "$ref" >> "$out/references-sha256.txt"
        rm -f "$ref"
    fi
done
(cd "$out/clips" && sha256sum ./* > ../clips-sha256.txt 2>/dev/null) || true

# ---- summary ----------------------------------------------------------------------
summarize_evidence "$out/json" >> "$summary"
log ""
log "Evidence in $out (summary.txt, platform.txt, json/, logs/, clips-sha256.txt)."
log "Nothing here approves an allowlist entry; the owner decides from this evidence."
