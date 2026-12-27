#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Task-32 wired projection performance + soak measurement CLI.
#
#   aa-projection-perf.sh --mode wired --duration 30m --build-dir BUILD --out result.json
#   aa-projection-perf.sh --mode wired --duration 2h  --build-dir BUILD --out soak.json
#   aa-projection-perf.sh --mode wired --capture capture.json --out result.json
#   Thermal policy: strict-all-zones
#   Optional X session: --display-env DISPLAY[,XAUTHORITY] (default :1)
#   aa-projection-perf.sh --readiness-only [--out readiness.json]
#   Every live stage needs --drive-smoke RESULT (or AA_DRIVE_SMOKE) and
#   --phone-serial SERIAL (or AA_PHONE_SERIAL): a passing
#   tools/wired-qa/aa_drive_smoke.py result from that same phone, attached on
#   --port, for the same binaries and video setup (#137).
#   Optional --video-setup NAME (default: default), as in that smoke.
#   Every live stage drives the moving-map workload and needs --media-uri URI
#   and --media-component PKG/ACTIVITY (the player the cleanup stops and
#   verifies; optional --media-type, --geo-uri): media for the whole stage,
#   Google Maps dragged once a second (tools/perf/aa_moving_map.py).
#   Wireless diagnostics: --diagnostic-timing, --audio-max-unacked N,
#   --video-max-unacked N (1..8). Live runs save <result-stem>-receiver.log.
#
# --mode wireless (live stages only) launches aa-wireless-receiver (default
# /opt/aa/aa-wireless-receiver) for --phone-id N, approved in --store
# DIR/approved-phones.json (required). The phone stays USB-cabled in MTP+adb
# (never AOA; checked on the target's USB bus), and adb runs over USB
# (`adb -s --phone-serial`) without ever switching USB mode. After admission the
# collector verifies the receiver's sole AP session peer matches one of the
# phone's own wlan IPv4 addresses. The drive smoke must be a wireless one
# for the same --phone-id (aa_drive_smoke.py check --transport wireless). Pass
# --ap-interface IFACE (required) and --ap-channel N (when ap.conf names a
# channel other than 36): the helper's ap.conf is root-only and never read. The
# result's mode is wireless. See tools/perf/aa_transport.py.
#
# This tool measures CPU/RSS, thermal state, frame drops, decode/IPC timing,
# A/V sync and audio latency during wired projection on the qualified Jetson,
# then evaluates CONTRACTUAL budgets (receiver RSS <=250 MB, CPU <=50% of one
# core, A/V sync <=50 ms, audio latency <=200 ms, RSS growth <10%, zero crashes;
# helper RSS is recorded null). A budget miss FAILS the tool (exit 1); an
# unavailable gated metric BLOCKS it (exit 3) -- a green run without measured
# values is never a pass (misleading_success_output). Budgets are fixed in
# tools/perf/aa-projection-perf.schema.json and never weakened here.
#
# A live stage is refused (BLOCKED unoptimized_build) unless --build-dir names
# the build that produced the launched binaries and its CMakeCache.txt records
# an optimized CMAKE_BUILD_TYPE (Release/RelWithDebInfo/MinSizeRel); an
# unoptimized pixel conversion on the GUI thread fails the A/V gate by itself.
# Every run records that build type, the build directory and whether
# --allow-unoptimized-build was used; a run that override admits is reported
# NOT_QUALIFYING: unoptimized_build and is never a PASS.
#
# The launched binaries must come from that build: a binary inside the build
# directory is accepted, a copy deployed elsewhere only when it is byte-identical
# to a binary that build produced; anything else is BLOCKED build_dir_mismatch.
# A cross build names the build tree on the host that built it: the host verifies
# its local CMakeCache.txt and derives each binary from the tree, and the target
# records that verification as host-side. The guard's own lines are kept in the
# run output whether the stage starts or is refused.
#
# Exit codes: 0 PASS, 1 FAIL (budget violation), 2 usage error,
#             3 BLOCKED (prerequisite or metric unavailable), 4 internal error.
#
# Live runs require the approved phone on the qualified port, the display
# connected (for the audio-sync/audio-latency budgets to be meaningful) and an
# installed receiver/display binary. Every ssh is wrapped in `timeout`.
#
# Environment overrides: AA_PERF_HOST (default jetson.local), AA_PERF_PORT
# (default 1-2.1), AA_BUILD_DIR (default for --build-dir), AA_DISPLAY and
# AA_XAUTHORITY (default for --display-env; the caller's DISPLAY/XAUTHORITY are
# honoured after those, and :1 is only the fallback).

set -euo pipefail

TOOL_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PY="${PYTHON:-python3}"
REPORTER="$TOOL_DIR/aa_perf_report.py"

MODE=""
DURATION=""
DURATION_SET=0
HOST="${AA_PERF_HOST:-jetson.local}"
PORT="${AA_PERF_PORT:-1-2.1}"
RECEIVER=""
PHONE_ID=""
AP_INTERFACE=""
AP_CHANNEL=""
STARTUP_TIMEOUT_SECONDS=""
STARTUP_TIMEOUT_SET=0
DISPLAY_BIN="/opt/aa/aa-dummy-display"
STORE=""
OUT=""
CAPTURE=""
CAPTURE_OUT=""
PROVENANCE=""
INTERVAL=5
NOW=""
READINESS_ONLY=0
BUILD_DIR="${AA_BUILD_DIR:-}"
ALLOW_UNOPTIMIZED=0
DISPLAY_ENV="${AA_DISPLAY_ENV:-}"
DRIVE_SMOKE="${AA_DRIVE_SMOKE:-}"
PHONE_SERIAL="${AA_PHONE_SERIAL:-}"
MEDIA_URI="${AA_MEDIA_URI:-}"
MEDIA_TYPE="${AA_MEDIA_TYPE:-}"
MEDIA_COMPONENT="${AA_MEDIA_COMPONENT:-}"
GEO_URI="${AA_GEO_URI:-}"
VIDEO_PACING=0
FORWARD_GRAPHICS_ENV=0
VIDEO_SETUP=default
video_setup_args=()  # what the reporter must find proven; empty for the default setup
DIAGNOSTIC_TIMING=0
AUDIO_MAX_UNACKED=""
VIDEO_MAX_UNACKED=""

SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 -o ServerAliveCountMax=3)

usage() {
    sed -n '6,22p' "$0"
    exit 2
}

# Strict duration parse: <int>[smh]? (no unit = seconds). Never aborts on a bad
# value -- callers turn a non-zero return into a usage error (exit 2).
duration_seconds() {
    local value="$1"
    if [[ ! "$value" =~ ^([0-9]+)([smh]?)$ ]]; then
        return 1
    fi
    local number="${BASH_REMATCH[1]}"
    case "${BASH_REMATCH[2]}" in
        "" | s) printf '%s' "$number" ;;
        m) printf '%s' "$((number * 60))" ;;
        h) printf '%s' "$((number * 3600))" ;;
    esac
}

require_value() {
    if (($# < 2)); then
        echo "usage error: $1 requires a value" >&2
        usage
    fi
}

while (($# > 0)); do
    case "$1" in
        --mode) require_value "$@"; MODE="$2"; shift 2 ;;
        --duration) require_value "$@"; DURATION="$2"; DURATION_SET=1; shift 2 ;;
        --host) require_value "$@"; HOST="$2"; shift 2 ;;
        --port) require_value "$@"; PORT="$2"; shift 2 ;;
        --receiver) require_value "$@"; RECEIVER="$2"; shift 2 ;;
        --display) require_value "$@"; DISPLAY_BIN="$2"; shift 2 ;;
        --store) require_value "$@"; STORE="$2"; shift 2 ;;
        --out) require_value "$@"; OUT="$2"; shift 2 ;;
        --capture) require_value "$@"; CAPTURE="$2"; shift 2 ;;
        --capture-out) require_value "$@"; CAPTURE_OUT="$2"; shift 2 ;;
        --provenance) require_value "$@"; PROVENANCE="$2"; shift 2 ;;
        --interval) require_value "$@"; INTERVAL="$2"; shift 2 ;;
        --thermal-policy)
            require_value "$@"
            case "$2" in
                strict-all-zones) shift 2 ;;
                orin-nano-cv-unavailable/1)
                    echo "usage error: thermal policy $2 is retired (#404). New runs use strict-all-zones." >&2
                    exit 2 ;;
                *) echo "usage error: unknown --thermal-policy (expected strict-all-zones)" >&2; exit 2 ;;
            esac ;;
        --build-dir) require_value "$@"; BUILD_DIR="$2"; shift 2 ;;
        --display-env) require_value "$@"; DISPLAY_ENV="$2"; shift 2 ;;
        --drive-smoke) require_value "$@"; DRIVE_SMOKE="$2"; shift 2 ;;
        --phone-serial) require_value "$@"; PHONE_SERIAL="$2"; shift 2 ;;
        --phone-id) require_value "$@"; PHONE_ID="$2"; shift 2 ;;
        --ap-interface) require_value "$@"; AP_INTERFACE="$2"; shift 2 ;;
        --ap-channel) require_value "$@"; AP_CHANNEL="$2"; shift 2 ;;
        --startup-timeout-seconds) require_value "$@"; STARTUP_TIMEOUT_SECONDS="$2"; STARTUP_TIMEOUT_SET=1; shift 2 ;;
        --media-uri) require_value "$@"; MEDIA_URI="$2"; shift 2 ;;
        --media-type) require_value "$@"; MEDIA_TYPE="$2"; shift 2 ;;
        --media-component) require_value "$@"; MEDIA_COMPONENT="$2"; shift 2 ;;
        --geo-uri) require_value "$@"; GEO_URI="$2"; shift 2 ;;
        --allow-unoptimized-build) ALLOW_UNOPTIMIZED=1; shift ;;
        --video-pacing) VIDEO_PACING=1; shift ;;
        --forward-graphics-env) FORWARD_GRAPHICS_ENV=1; shift ;;
        --video-setup)
            require_value "$@"
            # Use the same allowlist as the collector before interpolating into ssh.
            if ! "$PY" -B "$TOOL_DIR/aa_video_setup.py" "$2"; then
                echo "usage error: unknown --video-setup" >&2
                exit 2
            fi
            VIDEO_SETUP="$2"; video_setup_args=()
            if [[ "$2" != default ]]; then video_setup_args=(--video-setup "$2"); fi
            shift 2 ;;
        --diagnostic-timing) DIAGNOSTIC_TIMING=1; shift ;;
        --audio-max-unacked|--video-max-unacked)
            require_value "$@"
            if [[ ! "$2" =~ ^[1-8]$ ]]; then
                echo "usage error: $1 needs a credit window in 1..8" >&2
                exit 2
            fi
            if [[ "$1" == --audio-max-unacked ]]; then AUDIO_MAX_UNACKED="$2"; else VIDEO_MAX_UNACKED="$2"; fi
            shift 2 ;;
        --now) require_value "$@"; NOW="$2"; shift 2 ;;
        --readiness-only) READINESS_ONLY=1; shift ;;
        -h | --help) usage ;;
        *) echo "usage error: unknown argument: $1" >&2; usage ;;
    esac
done

if ((DIAGNOSTIC_TIMING)) || [[ -n "$AUDIO_MAX_UNACKED$VIDEO_MAX_UNACKED" ]]; then
    if [[ "$MODE" != wireless || -n "$CAPTURE" ]] || ((READINESS_ONLY)); then
        echo "usage error: timing diagnostics and credit windows require a live wireless stage" >&2
        exit 2
    fi
fi

# X session for every remote command: --display-env wins, then the tool's own
# AA_DISPLAY/AA_XAUTHORITY, then the caller's DISPLAY/XAUTHORITY, and :1 is only
# the fallback. The qualified display is the display of the owner's session, so
# the script must never silently overrule a caller that names one. Both values
# are embedded in a remote shell command, so they are restricted to characters
# that need no quoting.
check_display_value() {
    local label="$1" value="$2"
    if [[ ! "$value" =~ ^[A-Za-z0-9:/._,@+-]+$ ]]; then
        echo "usage error: ${label} '${value}' is not a plain DISPLAY/XAUTHORITY value" >&2
        exit 2
    fi
}
if [[ -n "$DISPLAY_ENV" ]]; then
    DISPLAY_TARGET="${DISPLAY_ENV%%,*}"
    if [[ "$DISPLAY_ENV" == *,* ]]; then
        XAUTHORITY_TARGET="${DISPLAY_ENV#*,}"
    else
        XAUTHORITY_TARGET="${AA_XAUTHORITY:-${XAUTHORITY:-}}"
    fi
else
    DISPLAY_TARGET="${AA_DISPLAY:-${DISPLAY:-}}"
    XAUTHORITY_TARGET="${AA_XAUTHORITY:-${XAUTHORITY:-}}"
fi
DISPLAY_TARGET="${DISPLAY_TARGET:-:1}"
check_display_value "--display-env DISPLAY" "$DISPLAY_TARGET"
if [[ -n "$XAUTHORITY_TARGET" ]]; then
    check_display_value "--display-env XAUTHORITY" "$XAUTHORITY_TARGET"
fi

# Build guard arguments, forwarded verbatim into the on-target collector so the
# refusal happens before the receiver or display is launched there.
build_args=()
if [[ -n "$BUILD_DIR" ]]; then
    if [[ "$BUILD_DIR" == *"'"* ]]; then
        echo "usage error: --build-dir must not contain a single quote" >&2
        exit 2
    fi
    build_args+=(--build-dir "$BUILD_DIR")
fi
if ((ALLOW_UNOPTIMIZED)); then
    build_args+=(--allow-unoptimized-build)
fi
build_args_remote=""
if ((${#build_args[@]})); then
    printf -v build_args_remote ' %q' "${build_args[@]}"
fi

if ((!READINESS_ONLY)) && [[ "$MODE" != "wired" && "$MODE" != "wireless" ]]; then
    echo "usage error: --mode must be 'wired' or 'wireless' (got '${MODE:-<unset>}')" >&2
    exit 2
fi
if [[ "$MODE" == "wireless" ]] && ((!READINESS_ONLY)); then
    if [[ -n "$CAPTURE" ]]; then
        # Live stages only: a replay is judged by the mode its capture records.
        echo "usage error: --mode wireless is for live stages; replay a capture with --mode wired" >&2
        exit 2
    elif [[ ! "$PHONE_ID" =~ ^[1-9][0-9]*$ || "$(basename -- "${STORE:-x}")" != "approved-phones.json" ]]; then
        echo "usage error: --mode wireless needs --phone-id N and --store DIR/approved-phones.json" >&2
        exit 2
    elif [[ ! "$AP_INTERFACE" =~ ^[A-Za-z0-9_][A-Za-z0-9_.-]{0,14}$ ]]; then
        # The helper's ap.conf is root-only (0600) and beside the AP credentials:
        # the operator names the interface; the harness never reads that file.
        echo "usage error: --mode wireless needs --ap-interface IFACE (the helper's AP interface)" >&2
        exit 2
    elif [[ -n "$AP_CHANNEL" && ! "$AP_CHANNEL" =~ ^(36|40|44|48)$ ]]; then
        echo "usage error: --ap-channel must be 36, 40, 44 or 48 (the channel ap.conf names)" >&2
        exit 2
    fi
fi
if [[ "$MODE" == "wireless" ]]; then
    RECEIVER="${RECEIVER:-/opt/aa/aa-wireless-receiver}"
fi
RECEIVER="${RECEIVER:-/opt/aa/aa-wired-receiver}"
WIRELESS_STARTUP_FLOOR_S=""
if [[ "$MODE" == "wireless" ]] && ((!READINESS_ONLY)) && [[ -z "$CAPTURE" ]]; then
    WIRELESS_STARTUP_FLOOR_S="$("$PY" -B -c "import sys; sys.path.insert(0, sys.argv[1]); import aa_transport; print(aa_transport.WIRELESS_STARTUP_BUDGET_S)" "$TOOL_DIR")"
fi
if ((STARTUP_TIMEOUT_SET)); then
    if ((READINESS_ONLY)) || [[ -n "$CAPTURE" ]]; then
        echo "usage error: --startup-timeout-seconds is only valid in live measurement modes" >&2
        exit 2
    fi
    if [[ ! "$STARTUP_TIMEOUT_SECONDS" =~ ^[1-9][0-9]*$ ]] || ((${#STARTUP_TIMEOUT_SECONDS} > 6)); then
        echo "usage error: --startup-timeout-seconds must be a positive integer within receiver lifetime" >&2
        exit 2
    fi
    if [[ "$MODE" == "wireless" ]] && ((STARTUP_TIMEOUT_SECONDS < WIRELESS_STARTUP_FLOOR_S)); then
        echo "usage error: --startup-timeout-seconds for --mode wireless must be >= ${WIRELESS_STARTUP_FLOOR_S} (derived floor)" >&2
        exit 2
    fi
    if [[ "$MODE" != "wireless" ]] && ((STARTUP_TIMEOUT_SECONDS > 60)); then
        echo "usage error: --startup-timeout-seconds for --mode wired must be in [1, 60]" >&2
        exit 2
    fi
fi
if [[ ! "$INTERVAL" =~ ^[0-9]+([.][0-9]+)?$ ]] || [[ "$INTERVAL" == "0" || "$INTERVAL" == "0.0" ]]; then
    echo "usage error: --interval must be a positive number" >&2
    exit 2
fi

BUFFER="$(mktemp -d "${TMPDIR:-/tmp}/aa-perf.XXXXXX")"
trap 'rm -rf "${BUFFER:?}"' EXIT

# User-session environment for every remote command: batch ssh carries no
# session, so `busctl --user` fails ("Failed to get credentials") and Qt
# consumers abort without DISPLAY. The export prologue (rather than a bare
# VAR= prefix) keeps compound remote commands working, and $(id -u) must
# expand on the target, never locally.
REMOTE_ENV='export DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus";'
REMOTE_ENV+=" export DISPLAY=${DISPLAY_TARGET};"
if [[ -n "$XAUTHORITY_TARGET" ]]; then
    REMOTE_ENV+=" export XAUTHORITY=${XAUTHORITY_TARGET};"
fi
# Forward graphics variables (QT_*, QSG_*, __GL*, LIBGL*) only when explicitly
# requested (e.g. by aa_live_matrix.py, which records them with the run).
if ((FORWARD_GRAPHICS_ENV)); then
    while IFS= read -r gfx_var; do
        [[ "$gfx_var" =~ ^(QT_|QSG_|__GL|LIBGL)[A-Za-z0-9_]*$ ]] || continue
        printf -v gfx_val '%q' "${!gfx_var}"
        REMOTE_ENV+=" export ${gfx_var}=${gfx_val};"
    done < <(compgen -e)
fi

remote() { timeout 30 ssh "${SSH_OPTS[@]}" "$HOST" "${REMOTE_ENV} $*"; }

# Bounded remote command with an explicit timeout (live collection is long).
remote_long() {
    local seconds="$1"
    shift
    timeout "$seconds" ssh "${SSH_OPTS[@]}" "$HOST" "${REMOTE_ENV} $*"
}

ready_reason=""
check_readiness() {
    if ! remote "true" >/dev/null 2>&1; then
        ready_reason="ssh_unreachable"
        return 1
    fi
    if ! remote "test -x '$RECEIVER'" >/dev/null 2>&1; then
        ready_reason="receiver_binary_absent"
        return 1
    fi
    local display_status
    display_status="$(remote "for c in /sys/class/drm/card*-*/status; do [ -f \"\$c\" ] && cat \"\$c\"; done; if command -v xrandr >/dev/null 2>&1; then if xrandr --query 2>/dev/null | grep -Eq '^[^[:space:]]+[[:space:]]+connected([[:space:]]|$)'; then printf 'connected\\n'; fi; fi" 2>/dev/null || true)"
    if ! grep -Fxq 'connected' <<<"$display_status"; then
        ready_reason="display_disconnected"
        return 1
    fi
    local audio_sink
    audio_sink="$(remote "sink=''; if command -v pactl >/dev/null 2>&1; then sink=\$(pactl list short sinks 2>/dev/null) || sink=''; fi; if [ -n \"\$sink\" ]; then printf '%s\\n' \"\$sink\"; elif command -v pw-cli >/dev/null 2>&1; then nodes=\$(pw-cli ls Node 2>/dev/null) || nodes=''; printf '%s\\n' \"\$nodes\" | grep -E '^[[:space:]]*media[.]class[[:space:]]*=[[:space:]]*\"?Audio/Sink\"?[[:space:]]*$'; fi" 2>/dev/null || true)"
    if [[ -z "$audio_sink" ]]; then
        ready_reason="no_audio_sink"
        return 1
    fi
    return 0
}

write_readiness() {
    local ready="$1" reason="$2"
    if [[ -z "$OUT" ]]; then
        return 0
    fi
    "$PY" -B - "$OUT" "$ready" "$reason" <<'PY'
import json, sys
out, ready, reason = sys.argv[1:4]
doc = {
    "schema": "aa-projection-perf-readiness/1",
    "ready": ready == "true",
    "blocked_on": reason or None,
}
with open(out, "w", encoding="utf-8") as handle:
    json.dump(doc, handle, indent=2, sort_keys=True)
    handle.write("\n")
PY
}

# Emit a schema-valid BLOCKED result via the reporter (no samples -> every
# gated metric is UNAVAILABLE) and return the reporter's exit code. The build
# provenance known at that point is recorded too (arguments: reason,
# build type, build directory, override used), so a blocked run still says which
# build it was about and whether the qualification override was in play.
blocked_result() {
    local reason="$1"
    local capture="$BUFFER/blocked-capture.json"
    AA_BLOCK_MODE="$MODE" AA_BLOCK_BUILD_TYPE="${2:-}" AA_BLOCK_BUILD_DIR="${3:-}" \
        AA_BLOCK_ALLOW_UNOPTIMIZED="${4:-0}" AA_BLOCK_AP_INTERFACE="$AP_INTERFACE" \
        AA_BLOCK_AP_CHANNEL="${AP_CHANNEL:-36}" "$PY" -B - "$capture" <<'PY'
import json, os, sys
build_type = os.environ.get("AA_BLOCK_BUILD_TYPE") or None
build_dir = os.environ.get("AA_BLOCK_BUILD_DIR") or None
mode = os.environ.get("AA_BLOCK_MODE") or "wired"
doc = {
    "schema": "aa-projection-perf-capture/4",
    "av_series": {"pair_t_ns": [], "pair_skew_ns": [], "audio_intervals_ns": []},
    "workload": {"kind": "none"},
    "monotonic_origin_ns": 0,
    "cpu_ticks_per_second": 1,
    "video_evidence": {"blocks": [], "ipc_latency_ns": [], "decode_latency_ns": []},
    "mode": mode,
    "duration_seconds": 0,
    "crashes": 0,
    "samples": [],
    "events": {"helper_rss_mb": None},
    "build": {
        "build_type": build_type,
        "build_dir": build_dir,
        "allow_unoptimized_build": os.environ.get("AA_BLOCK_ALLOW_UNOPTIMIZED") == "1",
        "verified_on": "none",
    },
}
if mode == "wireless":
    doc["ap_interface"] = os.environ.get("AA_BLOCK_AP_INTERFACE") or None
    ch = os.environ.get("AA_BLOCK_AP_CHANNEL") or "36"
    doc["ap_channel"] = int(ch) if ch.isdigit() else None
with open(sys.argv[1], "w", encoding="utf-8") as handle:
    json.dump(doc, handle)
PY
    "$PY" -B "$REPORTER" --live --capture "$capture" --out "$OUT" \
        --duration-requested "${DURATION:-}" --now "${NOW:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}" \
        --blocked-on "$reason" >/dev/null 2>&1 || true
    return 3
}

# Each result is validated against its own version's schema (a v2 capture
# replays to a v2 result; live stages produce v4).
validate_result() {
    "$PY" -B "$TOOL_DIR/aa_perf_schema.py" validate-auto "$OUT" >/dev/null
}

# ---- readiness-only --------------------------------------------------------
if ((READINESS_ONLY)); then
    if check_readiness; then
        write_readiness true ""
        echo "READY: ${HOST} prerequisites met (mode=${MODE:-wired}, port=${PORT})"
        exit 0
    fi
    write_readiness false "$ready_reason"
    echo "BLOCKED: ${ready_reason}" >&2
    exit 3
fi

# ---- resolve duration ------------------------------------------------------
duration_secs=""
if ((DURATION_SET)); then
    if ! duration_secs="$(duration_seconds "$DURATION")"; then
        echo "usage error: invalid --duration '${DURATION}' (expected e.g. 30m, 2h, 90s)" >&2
        exit 2
    fi
fi

if [[ -z "$OUT" ]]; then
    echo "usage error: --out is required" >&2
    exit 2
fi

# ---- capture mode (deterministic test seam; no live measurement) -----------
if [[ -n "$CAPTURE" ]]; then
    if [[ ! -f "$CAPTURE" ]]; then
        echo "usage error: --capture file not found: $CAPTURE" >&2
        exit 2
    fi
    capture_sha="$(sha256sum "$CAPTURE" | cut -d' ' -f1)"
    set +e
    "$PY" -B "$REPORTER" --capture "$CAPTURE" --out "$OUT" \
        --duration-requested "${DURATION:-}" --capture-sha256 "$capture_sha" \
        --now "${NOW:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}" "${video_setup_args[@]}"
    rc=$?
    set -e
    if [[ "$rc" == "4" ]]; then
        echo "internal error: reporter rejected the capture (contract violation)" >&2
        exit 4
    fi
    if [[ "$rc" == "2" ]]; then
        exit 2
    fi
    if ! validate_result; then
        echo "internal error: result document failed schema validation" >&2
        exit 4
    fi
    exit "$rc"
fi

# ---- live run --------------------------------------------------------------
if [[ -z "$duration_secs" ]]; then
    echo "usage error: --duration is required for a live run" >&2
    exit 2
fi
if [[ "$MODE" == "wireless" ]]; then
    if ! wireless_bound_msg="$("$PY" -B -c "
import sys
sys.path.insert(0, sys.argv[1])
import aa_projection_collect as collect
override = int(sys.argv[2]) if sys.argv[2] else None
collect.startup_timeout_seconds('wireless', override, duration_seconds=int(sys.argv[3]))
" "$TOOL_DIR" "$STARTUP_TIMEOUT_SECONDS" "$duration_secs" 2>&1)"; then
        echo "usage error: ${wireless_bound_msg##*ValueError: }" >&2
        exit 2
    fi
fi
# The soak workload (#137): every live stage drags a moving map with media
# playing for the whole stage. The values reach the remote collector inside
# single quotes, so they may not contain one.
if [[ -z "$MEDIA_URI" ]]; then
    echo "usage error: --media-uri is required for a live stage (moving-map workload)" >&2
    exit 2
fi
# The player must be known to be stopped after the stage (its package is the
# component's PKG part): without it the restore cannot be verified.
if [[ ! "$MEDIA_COMPONENT" =~ ^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z0-9_]+)+/[A-Za-z0-9_.$]+$ ]]; then
    echo "usage error: --media-component PKG/ACTIVITY is required for a live stage, so the" \
         "media player can be stopped and verified after it (got '${MEDIA_COMPONENT}')" >&2
    exit 2
fi
for value in "$MEDIA_URI" "$MEDIA_TYPE" "$MEDIA_COMPONENT" "$GEO_URI"; do
    if [[ "$value" == *"'"* ]]; then
        echo "usage error: --media-uri/--media-type/--media-component/--geo-uri must not contain a single quote" >&2
        exit 2
    fi
done

RECEIVER_LOG_OUT="${OUT%.json}-receiver.log"
if [[ -n "${SOAK_STATE_DIR:-}" ]]; then
    RECEIVER_LOG_OUT="$SOAK_STATE_DIR/receiver.log"
fi
# Retire the previous receiver sidecar even if preflight blocks this run.
if ! rm -f -- "$RECEIVER_LOG_OUT"; then
    echo "receiver log export: could not retire ${RECEIVER_LOG_OUT}" >&2
    exit 4
fi

if ! check_readiness; then
    echo "BLOCKED: ${ready_reason}" >&2
    blocked_result "$ready_reason" "" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi

# ---- build provenance (which build produced the binaries that will run) -----
# A build directory on the target is re-verified there, together with the
# binaries this run actually launches. A build directory only this host can see
# is the cross-build case: the host checks its own CMakeCache.txt and derives
# each launched binary from that tree before anything is launched remotely, and
# the target records that the check was host-side.
build_type_known=""
if [[ -n "$BUILD_DIR" ]]; then
    if remote "test -f '${BUILD_DIR}/CMakeCache.txt'" >/dev/null 2>&1; then
        : # target-side verification: the collector re-reads this cache
    elif [[ -f "$BUILD_DIR/CMakeCache.txt" ]]; then
        guard_args=(--build-dir "$BUILD_DIR" --json --expect "receiver=$(basename "$RECEIVER")")
        if [[ -n "$DISPLAY_BIN" ]]; then
            guard_args+=(--expect "display=$(basename "$DISPLAY_BIN")")
        fi
        if ((ALLOW_UNOPTIMIZED)); then
            guard_args+=(--allow-unoptimized-build)
        fi
        if ! "$PY" -B "$TOOL_DIR/aa_build_guard.py" "${guard_args[@]}" \
                >"$BUFFER/build-check.json" 2>"$BUFFER/build-guard.err"; then
            if grep -q '^error: build_dir_mismatch:' "$BUFFER/build-guard.err"; then
                echo "BLOCKED: build_dir_mismatch" >&2
                sed -n '1,20p' "$BUFFER/build-guard.err" >&2 || true
                blocked_result "build_dir_mismatch" "" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
                exit 3
            fi
            echo "BLOCKED: unoptimized_build" >&2
            sed -n '1,20p' "$BUFFER/build-guard.err" >&2 || true
            blocked_result "unoptimized_build" "" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
            exit 3
        fi
        sed -n '1,20p' "$BUFFER/build-guard.err" >&2
        build_type_known="$("$PY" -c 'import json, sys; print(json.load(open(sys.argv[1]))["build_type"] or "")' \
            "$BUFFER/build-check.json")"
        if [[ -z "$build_type_known" ]]; then
            echo "internal error: the build guard produced no build type" >&2
            exit 4
        fi
        build_args_remote=" --build-dir '${BUILD_DIR}' --build-dir-verified-locally '${build_type_known}'"
        if ((ALLOW_UNOPTIMIZED)); then
            build_args_remote+=" --allow-unoptimized-build"
        fi
    fi
fi

# ---- drive smoke gate (#137) ---------------------------------------------
# No soak stage starts without a passing moving-map drive smoke on the same
# build: both launched binaries are hashed where they run and must match the
# smoke's. A binary that cannot be hashed (or no display at all) blocks the
# stage. Freshness (aa_drive_smoke.py RECORD_MAX_AGE_S) uses the real clock:
# --now only dates the result document and is never forwarded to the gate.
# The soak stages launch the receiver and display with default decode and
# presentation flags, so only a default-configuration smoke is accepted.
remote_sha256() {
    local path="$1" line=""
    [[ -n "$path" ]] || return 0
    line="$(remote "sha256sum -- '${path}'" 2>/dev/null)" || return 0
    awk 'NR == 1 {print $1}' <<<"$line"
}
receiver_sha="$(remote_sha256 "$RECEIVER")"
display_sha="$(remote_sha256 "$DISPLAY_BIN")"
# The smoke must come from the soak's own phone: --phone-serial must be attached
# (adb state "device") on --port of the target, or it is passed on empty and the
# gate blocks with drive_smoke_phone_unverified.
verified_serial=""
if [[ "$PHONE_SERIAL" =~ ^[A-Za-z0-9._:-]+$ ]]; then
    devices="$(remote "adb devices -l" 2>/dev/null || true)"
    if [[ "$MODE" == "wireless" ]]; then
        # Wireless uses adb over USB (no fixed --port required); the collector
        # also checks host USB sysfs (no AOA) and matches the AP session peer
        # to the phone's own wlan IPv4 address.
        if awk -v serial="$PHONE_SERIAL" '$1 == serial && $2 == "device" { found = 1 }
                END { exit found ? 0 : 1 }' <<<"$devices"; then
            verified_serial="$PHONE_SERIAL"
        fi
    else
        if awk -v serial="$PHONE_SERIAL" -v port="usb:${PORT}" '
                $1 == serial && $2 == "device" { for (i = 3; i <= NF; i++) if ($i == port) found = 1 }
                END { exit found ? 0 : 1 }' <<<"$devices"; then
            verified_serial="$PHONE_SERIAL"
        fi
    fi
fi
smoke_ap_args=()
if [[ "$MODE" == "wireless" ]]; then
    smoke_ap_args=(--ap-interface "$AP_INTERFACE" --ap-channel "${AP_CHANNEL:-36}")
fi
if ! smoke_reason="$("$PY" -B "$TOOL_DIR/../wired-qa/aa_drive_smoke.py" check \
        --record "${DRIVE_SMOKE:-/nonexistent}" \
        --receiver-sha256 "$receiver_sha" --display-sha256 "$display_sha" \
        --phone-serial "$verified_serial" --transport "$MODE" ${PHONE_ID:+--phone-id "$PHONE_ID"} \
        --video-setup "$VIDEO_SETUP" \
        "${smoke_ap_args[@]}")"; then
    smoke_reason="${smoke_reason:-drive_smoke_missing}"
    blocked_result "$smoke_reason" "$build_type_known" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi

# ---- RAM for the live logs (#90) -------------------------------------------
# The receiver and the display write their logs to the target's RAM during the
# stage. On the target's disk, a disk stall of a few seconds blocked the
# display's log writer, and the collector took the silent log for a media stall
# in a healthy run. A two-hour stage writes about 0.6 GB; the bound allows more
# than twice that rate. A tmpfs page is memory, so both limits must hold it.
LIVE_LOG_ROOT="/dev/shm"
LIVE_LOG_RESERVE_KIB=262144
LIVE_LOG_KIB_PER_S=200
live_log_need_kib=$((LIVE_LOG_RESERVE_KIB + duration_secs * LIVE_LOG_KIB_PER_S))
live_log_type="" live_log_free_kib="" live_log_available_kib=""
read -r live_log_type live_log_free_kib live_log_available_kib < <(remote \
    "echo \$(stat -f -c %T ${LIVE_LOG_ROOT}) \$(df -Pk ${LIVE_LOG_ROOT} | awk 'NR==2 {print \$4}')" \
    "\$(awk '/^MemAvailable:/ {print \$2}' /proc/meminfo)" 2>/dev/null) || true
if [[ "$live_log_type" != tmpfs || ! "$live_log_free_kib" =~ ^[0-9]+$ \
        || ! "$live_log_available_kib" =~ ^[0-9]+$ ]] \
        || ((live_log_free_kib < live_log_need_kib || live_log_available_kib < live_log_need_kib)); then
    echo "BLOCKED: live_log_ram_unavailable: ${HOST}:${LIVE_LOG_ROOT} must be a tmpfs with" \
         "${live_log_need_kib} KiB free (type '${live_log_type}', free '${live_log_free_kib}' KiB," \
         "memory available '${live_log_available_kib}' KiB); look for old aa-perf-run-*-logs there" >&2
    blocked_result "live_log_ram_unavailable" "$build_type_known" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi

# Provenance: computed locally where possible, bounded remote hashes otherwise.
prov_file="$BUFFER/provenance.json"
if [[ -n "$PROVENANCE" ]]; then
    cp "$PROVENANCE" "$prov_file"
fi

# Collect a capture on the target via a bounded ssh (collector piped on stdin).
capture_file="$BUFFER/capture.json"
"$PY" -B - "$TOOL_DIR" >"$BUFFER/collector.py" <<'PY'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
collector = (root / "aa_projection_collect.py").read_text()
print("import sys, types")
for name in ("aa_measurement_coverage", "aa_video_measurements", "aa_build_guard", "aa_moving_map",
             "aa_log_integrity", "aa_transport", "aa_video_pacing", "aa_video_setup", "aa_audio_gate",
             "aa_av_contract", "aa_av_same_content"):
    source = (root / (name + ".py")).read_text()
    print("module = types.ModuleType(" + repr(name) + ")")
    print("sys.modules[module.__name__] = module")
    print("exec(" + repr(source) + ", module.__dict__)")
print("exec(compile(" + repr(collector) + ", 'aa_projection_collect.py', 'exec'))")
PY
# The collector's ssh is bounded by three explicit budgets (#137):
# - startup: ssh connect (10 s), the phone setup (four adb commands bounded at
#   20 s each plus 7 s of waits, ~87 s) and the receiver/display startup
#   (the collector's own 60 s bound): ~157 s, so 180 s;
# - measurement: the requested window plus the collector's sampling overshoot
#   (one interval, <= 5 s) and its log grace for a frozen collector (5 s),
#   so duration + 30 s;
# - cleanup: the stimulus join (<= 47 s), the display and receiver
#   terminations (5 s + KILL each, ~20 s) and the phone restore
#   (aa_moving_map.RESTORE_BUDGET_S = 90 s, media stop and USB switch
#   included): ~157 s, so 240 s.
# Whatever ends the collector (a normal exit, a refusal, this timeout, a
# dropped link), remote_stop then confirms the target: it stops a collector
# that is still running and relays its cleanup report (aa_remote_stop.sh).
COLLECTOR_STARTUP_BUDGET_S=180
COLLECTOR_MEASUREMENT_SLACK_S=30
COLLECTOR_CLEANUP_BUDGET_S=240
collector_timeout=$((COLLECTOR_STARTUP_BUDGET_S + duration_secs + COLLECTOR_MEASUREMENT_SLACK_S
                     + COLLECTOR_CLEANUP_BUDGET_S))
if [[ "$MODE" == "wireless" ]]; then
    effective_startup="${STARTUP_TIMEOUT_SECONDS:-$WIRELESS_STARTUP_FLOOR_S}"
    ((effective_startup > 60)) && collector_timeout=$((collector_timeout + effective_startup - 60 + 20))
fi
blocked_type=""
# A stop (TERM/INT, e.g. from tools/perf/aa_soak_chain.py) must reach the
# collector on the target: ending this side's ssh client does not signal a
# non-PTY remote command. The collector records its run in RUN_FILE on the
# target; on a stop, a separate ssh runs aa_remote_stop.sh, which TERMs it and
# waits for its acknowledgement (the run file removed after cleanup and phone
# restore), else KILLs the recorded processes and restores the phone itself.
run_id="$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')"
RUN_FILE="/tmp/aa-perf-run-${run_id}"
REMOTE_STATE="${LIVE_LOG_ROOT}/aa-perf-run-${run_id}-logs"
RUN_LOGS_OUT="${SOAK_STATE_DIR:-${OUT%.json}-${run_id}-logs}"
REMOTE_STOP_ACK_S="${AA_REMOTE_STOP_ACK_S:-30}"
# The stop's ssh is bounded strictly above the script's own worst case
# (aa_remote_stop.sh --worst-case: appearance + acknowledgement + group waits +
# restore budget + report), by the ssh connect timeout (10 s) plus 5 s.
REMOTE_STOP_SSH_MARGIN_S=15
RUN_LOG_SSH_TIMEOUT_S=300
# The ssh calls are hard-bounded: TERM at their limit, KILL this much later.
SSH_KILL_GRACE_S=5
remote_stop_line="" remote_stop_rc=0
# remote_stop APPEAR_SECONDS: run aa_remote_stop.sh on the target. Its one-line
# outcome goes to stderr and remote_stop_line; remote_stop_rc is nonzero when it
# could not confirm the target clean (a failure it reported, or no answer).
remote_stop() {
    local out="$BUFFER/remote-stop.out"
    local worst
    remote_stop_rc=0
    worst="$(bash "$TOOL_DIR/aa_remote_stop.sh" --worst-case "$REMOTE_STOP_ACK_S" "$1")"
    timeout -k "$SSH_KILL_GRACE_S" $((worst + REMOTE_STOP_SSH_MARGIN_S)) ssh "${SSH_OPTS[@]}" "$HOST" \
        "bash -s -- '${RUN_FILE}' ${REMOTE_STOP_ACK_S} $1 '${MODE}'" <"$TOOL_DIR/aa_remote_stop.sh" \
        >"$out" 2>&1 || remote_stop_rc=$?
    remote_stop_line="$(grep -m1 '^remote-stop: ' "$out" || echo "remote-stop: no answer (rc ${remote_stop_rc})")"
    [[ "$remote_stop_line" == "remote-stop: no answer"* ]] && remote_stop_rc=$((remote_stop_rc ? remote_stop_rc : 1))
    echo "$remote_stop_line" >&2
    ((remote_stop_rc == 0)) || echo "remote cleanup: the remote stop reported a failure (rc ${remote_stop_rc})" >&2
}
# report_logs_in_ram: the target's logs could not be exported or safely removed,
# so they stay where they are. A surviving process may still be writing them, and
# a copy to the target's disk could hang on the stall the RAM avoids (#90).
report_logs_in_ram() {
    echo "WARNING: logs left at ${HOST}:${REMOTE_STATE} hold the target's RAM until removed or a" \
         "reboot (a full stage of this length usually writes about $((duration_secs / 12 + 1)) MB)." \
         "Once the receiver and display have stopped, save them with:" \
         "scp -rp '${HOST}:${REMOTE_STATE}' . ; then free the RAM with:" \
         "ssh '${HOST}' rm -rf -- '${REMOTE_STATE}'" >&2
}
# Frame every file in the collector's flat state directory on one SSH stream.
# Refuse unexpected entry types so nothing unexported can be retired.
save_run_logs() {
    local temporary rc=0 retire="true" sidecar=""
    if ! mkdir -p -- "$(dirname -- "$RUN_LOGS_OUT")" ||
       ! temporary="$(mktemp -d -- "${RUN_LOGS_OUT}.XXXXXX")"; then
        echo "run log export failed. Target logs preserved at ${HOST}:${REMOTE_STATE}" >&2
        report_logs_in_ram
        return
    fi
    if [[ -z "${SOAK_STATE_DIR:-}" ]]; then
        sidecar="$RECEIVER_LOG_OUT"
    fi
    if ((remote_stop_rc == 0)) && [[ "$remote_stop_line" != "remote-stop: no-run" ]]; then
        retire="rm -rf -- '${REMOTE_STATE}'"
    fi
    timeout -k "$SSH_KILL_GRACE_S" "$RUN_LOG_SSH_TIMEOUT_S" \
        "$PY" -B "$TOOL_DIR/aa_export_run_logs.py" "$temporary" "$RUN_LOGS_OUT" "$sidecar" \
        ssh -T "${SSH_OPTS[@]}" "$HOST" \
        "test -d '${REMOTE_STATE}' || exit 44
         export LC_ALL=C
         for log in '${REMOTE_STATE}'/* '${REMOTE_STATE}'/.[!.]* '${REMOTE_STATE}'/..?*; do
             [ -e \"\$log\" ] || [ -L \"\$log\" ] || continue
             [ -f \"\$log\" ] && [ ! -L \"\$log\" ] || exit 1
             name=\${log##*/}
             case \"\$name\" in *[!a-zA-Z0-9_.-]*) exit 1;; esac
             size=\$(stat -c %s -- \"\$log\") || exit 1
             printf '%s %s\n' \"\$name\" \"\$size\" && head -c \"\$size\" -- \"\$log\" && printf '\n' || exit 1
         done
         printf 'end\n' || exit 1
         IFS= read -r ack && [ \"\$ack\" = saved ] || exit 1
         ${retire}" || rc=$?
    if [[ ! -d "$temporary" ]]; then
        echo "run logs: ${RUN_LOGS_OUT}" >&2
    fi
    if ((rc == 44)); then
        echo "receiver log export missing: ${HOST}:${REMOTE_STATE}/receiver.log" >&2
        echo "target log directory: ${HOST}:${REMOTE_STATE}" >&2
    elif ((rc != 0)); then
        if [[ ! -d "$temporary" ]]; then
            echo "target log removal unconfirmed (rc ${rc}): ${HOST}:${REMOTE_STATE}" >&2
        else
            echo "run log export failed (rc ${rc}). Target logs preserved at ${HOST}:${REMOTE_STATE}" >&2
        fi
    elif [[ "$retire" == true ]]; then
        echo "target logs preserved at ${HOST}:${REMOTE_STATE} (stop unconfirmed)" >&2
    fi
    if ((rc != 0)) || [[ "$retire" == true ]]; then
        report_logs_in_ram
    fi
    rm -rf -- "$temporary"
}
stop_signal=""
trap 'stop_signal=${stop_signal:-TERM}' TERM
trap 'stop_signal=${stop_signal:-INT}' INT
# Monotonic seconds (wall-clock steps never move /proc/uptime).
monotonic_s() { local up _rest; read -r up _rest </proc/uptime; printf '%s\n' "${up%%.*}"; }
collector_started_s="$(monotonic_s)"
video_pacing_remote=""
if ((VIDEO_PACING)); then
    video_pacing_remote=" --video-pacing"
fi
diagnostic_timing_remote=""
if ((DIAGNOSTIC_TIMING)); then
    diagnostic_timing_remote=" --diagnostic-timing"
fi
timeout -k "$SSH_KILL_GRACE_S" "$collector_timeout" ssh "${SSH_OPTS[@]}" "$HOST" "${REMOTE_ENV} python3 - --receiver '${RECEIVER}' --port '${PORT}' \
        --duration-seconds ${duration_secs} --interval ${INTERVAL} \
        ${DISPLAY_BIN:+--display '${DISPLAY_BIN}'} ${STORE:+--store '${STORE}'}${build_args_remote} \
        ${verified_serial:+--phone-serial '${verified_serial}'} \
        --workload moving-map --media-uri '${MEDIA_URI}' ${MEDIA_TYPE:+--media-type '${MEDIA_TYPE}'} \
        ${MEDIA_COMPONENT:+--media-component '${MEDIA_COMPONENT}'} ${GEO_URI:+--geo-uri '${GEO_URI}'} \
        --transport '${MODE}' ${PHONE_ID:+--phone-id '${PHONE_ID}'} --video-setup '${VIDEO_SETUP}' \
        ${AP_INTERFACE:+--ap-interface '${AP_INTERFACE}'} ${AP_CHANNEL:+--ap-channel '${AP_CHANNEL}'} \
        ${STARTUP_TIMEOUT_SECONDS:+--startup-timeout-seconds '${STARTUP_TIMEOUT_SECONDS}'} \
        --run-file '${RUN_FILE}' --state-dir '${REMOTE_STATE}'${video_pacing_remote}${diagnostic_timing_remote} \
        ${AUDIO_MAX_UNACKED:+--audio-max-unacked ${AUDIO_MAX_UNACKED}} \
        ${VIDEO_MAX_UNACKED:+--video-max-unacked ${VIDEO_MAX_UNACKED}}" \
        <"$BUFFER/collector.py" >"$capture_file" 2>"$BUFFER/collector.err" &
collector_job=$!
collector_rc=0
while :; do
    set +e
    wait "$collector_job"
    collector_rc=$?
    set -e
    [[ -n "$stop_signal" ]] && break
    kill -0 "$collector_job" 2>/dev/null || break
done
if [[ -n "$stop_signal" ]]; then
    echo "stopping: ${stop_signal}; stopping the collector on ${HOST}" >&2
    remote_stop 15  # the collector may still be starting
    # The remote command has ended (or was killed): drop the local client.
    kill -TERM "$collector_job" 2>/dev/null || true
    wait "$collector_job" 2>/dev/null || true
else
    # GNU timeout exits 137, not 124, when its KILL grace expires because the ssh
    # client ignored TERM. That is still the ssh bound expiring: classify it as one.
    if ((collector_rc == 137 && $(monotonic_s) - collector_started_s >= collector_timeout)); then
        collector_rc=124
    fi
    # The collector has ended, however it ended. A timeout (124) or a dropped link
    # can leave it, its receiver/display and the phone running on the target:
    # confirm the target either way (a finished run only has its report relayed).
    if ((collector_rc == 124)); then
        echo "collector: the ssh bound of ${collector_timeout} s expired; stopping the collector on ${HOST}" >&2
    fi
    remote_stop 0
fi
# The SSH timeouts run in their own process groups. The launcher keeps its
# signal traps so a stop during either bounded cleanup step is still honored.
save_run_logs
trap 'exit 143' TERM
trap 'exit 130' INT
if [[ -n "$stop_signal" ]]; then
    [[ "$stop_signal" == INT ]] && exit 130
    exit 143
fi
# A stage whose target cleanup is not confirmed is never a PASS.
cleanup_suffix=""
((remote_stop_rc == 0)) || cleanup_suffix=",remote_cleanup_unconfirmed"
if ((collector_rc == 124)); then
    echo "BLOCKED: collector_timeout" >&2
    sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
    blocked_result "collector_timeout${cleanup_suffix}" "" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi
if ((collector_rc != 0)); then
    # The on-target collector refuses to start a stage from an unoptimized build
    # or from binaries another build produced; report each as its own BLOCKED
    # reason, never a generic failure.
    blocked_type="$(sed -n 's/.*CMAKE_BUILD_TYPE=\([A-Za-z0-9_+.-]*\).*/\1/p' "$BUFFER/collector.err" | head -1)"
    if grep -q '^error: build_dir_mismatch:' "$BUFFER/collector.err"; then
        echo "BLOCKED: build_dir_mismatch" >&2
        sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
        blocked_result "build_dir_mismatch${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
        exit 3
    fi
    # The receiver saw another phone than the gate verified, at the first link
    # or a reconnect (the identity is bound where the port is used, #137).
    if grep -q '^error: phone_identity_mismatch:' "$BUFFER/collector.err"; then
        echo "BLOCKED: phone_identity_mismatch" >&2
        sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
        blocked_result "phone_identity_mismatch${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
        exit 3
    fi
    # A required phone command (USB reset, wake, media or Maps launch) failed
    # before the stage started: the harness never set up the moving map, so
    # nothing was measured (#137).
    if grep -q '^error: phone_setup_failed:' "$BUFFER/collector.err"; then
        echo "BLOCKED: phone_setup_failed" >&2
        sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
        blocked_result "phone_setup_failed${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
        exit 3
    fi
    if grep -q '^error: unoptimized_build:' "$BUFFER/collector.err"; then
        echo "BLOCKED: unoptimized_build" >&2
        sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
        blocked_result "unoptimized_build${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
        exit 3
    fi
    echo "BLOCKED: collector_failed" >&2
    sed -n '1,20p' "$BUFFER/collector.err" >&2 || true
    blocked_result "collector_failed${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi
# The collector writes the build record it verified to stderr; keep those lines
# in the run output even when the stage started, so an override can never be
# silent in a green-looking log.
if [[ -s "$BUFFER/collector.err" ]]; then
    sed -n '1,40p' "$BUFFER/collector.err" >&2 || true
fi
if [[ ! -s "$capture_file" ]]; then
    echo "BLOCKED: collector_produced_no_capture" >&2
    blocked_result "collector_produced_no_capture${cleanup_suffix}" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi
if ((remote_stop_rc != 0)) && [[ "$remote_stop_line" != *"finished with cleanup failures"* ]]; then
    # The collector exited 0 with a capture, but the target could not be
    # confirmed clean (a run still recorded, no answer): BLOCKED. A finished
    # run's own cleanup failures are in its capture, and the reporter BLOCKS
    # them by name (cleanup:*).
    echo "BLOCKED: remote_cleanup_unconfirmed (${remote_stop_line})" >&2
    blocked_result "remote_cleanup_unconfirmed" "$blocked_type" "$BUILD_DIR" "$ALLOW_UNOPTIMIZED"
    exit 3
fi
if [[ -n "$CAPTURE_OUT" ]]; then
    cp "$capture_file" "$CAPTURE_OUT"
fi
capture_sha="$(sha256sum "$capture_file" | cut -d' ' -f1)"

report_args=(--live --capture "$capture_file" --out "$OUT" --duration-requested "$DURATION"
    --capture-sha256 "$capture_sha" --now "${NOW:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}"
    "${video_setup_args[@]}")
if [[ -s "$prov_file" ]]; then
    report_args+=(--provenance "$prov_file")
fi
set +e
"$PY" -B "$REPORTER" "${report_args[@]}"
rc=$?
set -e
if [[ "$rc" == "4" ]]; then
    echo "internal error: reporter rejected the capture (contract violation)" >&2
    exit 4
fi
if [[ "$rc" == "2" ]]; then
    exit 2
fi
if ! validate_result; then
    echo "internal error: result document failed schema validation" >&2
    exit 4
fi
exit "$rc"
