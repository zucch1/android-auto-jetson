#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# allow: SIZE_OK - sourced CLI scenario state machine; two-file fix scope precludes extraction.
#
# Task 31 phase-B wired reconnect/recovery live-QA harness (READY TO RUN). This
# is the live companion to the host-side logic matrix (`ctest -R wired_recovery`):
# it drives the REAL approved phone + on-target wired receiver through the plan's
# recovery scenarios and records per-scenario observed evidence, recovery time
# and retry counts.
#
# It is deliberately NOT run in phase A: the Jetson display is DP-1 DISCONNECTED,
# the on-target receiver binary is not yet installable (aa_protocol_adapter is
# native-only; task-41 scope), and the task-29 udev policy was ROLLED BACK after
# its own QA round (reinstall as prerequisite 1 before a run). No live recovery
# claim is made until an invocation writes a PASS record.
#
# Fail-closed by construction: every ssh runs under `timeout`; a missing
# prerequisite writes a BLOCKED result and exits non-zero; exit 0 requires every
# selected scenario to OBSERVE its evidence (state/flow dip, real rejection,
# painted frames, a successful audio pump, "ok":"true" input) inside its budget:
# 5 s, or 10 s for the three restarts (owner decision, 2026-12-25), where most of
# the time is the phone re-enumerating and starting Android Auto. A green smoke without observed evidence is never a pass - a
# GetState=projecting string alone is NON-PASS by gate (P2-G).
#
# Scenarios:
#   usb_unplug_replug  sysfs unbind/bind the phone's USB device on the port
#                      (bounded and reversible; the phone stays functional)
#   receiver_restart   bounce the on-target receiver process
#   consumer_restart   bounce the dummy consumer (display) process
#   phone_lock_unlock  ADB keyevent lock + wake/unlock
#   phone_aa_restart   ADB force-stop Android Auto (phone-side restart)
#   unknown_phone      a device that is not on the approved list must fail closed
#                      with an OBSERVED admission rejection. Uses a second device
#                      when one is attached; otherwise the approved phone itself,
#                      with a copy of the list that names another serial, and then
#                      the real list as the control (needs --store)
#   malformed_input    host-covered by the logic matrix; reported N/A with reason
#                      (no portable way to inject a malformed AAP frame from shell)
#
# Prerequisites (once per target):
#   1. task-29 udev policy installed: sudo -n bash tools/usb-policy/install.sh
#   2. approved phone on the qualified port (default 1-2.1) + trust store loaded
#   3. display connected + PipeWire sink present + aa-dummy-display available
#   4. an on-target aa-wired-receiver binary (see docs/qualification/wired-live-qa.md)
#   5. passwordless sudo for the sysfs unbind/bind step, adb authorized
#
# Usage:
#   run-wired-recovery-qa.sh --readiness-only --out "$CAPTURE_DIR/task-31-readiness.json"
#   run-wired-recovery-qa.sh --receiver /opt/aa/aa-wired-receiver \
#       --display /opt/aa/aa-dummy-display --store /home/zucchi/.local/state/... \
#       [--only usb_unplug_replug,consumer_restart] \
#       --out "$CAPTURE_DIR/task-31-wired-recovery.json"
#
# Environment overrides: HOST (jetson.local), PORT (1-2.1), BUDGET_MS (5000),
# RESTART_BUDGET_MS (10000; receiver_restart, consumer_restart, phone_aa_restart),
# EVIDENCE_WAIT_MS (10000, per-scenario media/rejection evidence window; the
# gate-test seam, kept env-only so the CLI contract stays stable).
# SETTLE_MS (12000): undisturbed projection before each scenario. For about 10 s
# after entering accessory mode Android ignores a brief USB disconnect, so an
# earlier disturbance measures that phone state, not the receiver's recovery.
# A --only run is recorded as a SUBSET in the JSON (`only` + `subset` fields and
# the verdict text) - a subset PASS is never mistakable for a full-matrix PASS.

set -euo pipefail

# Host Python 3 is required. No remote or wall clock can authorize acceptance.
monotonic_ns() {
    local stamp
    stamp="$(python3 -c 'import time; print(time.monotonic_ns())')" || return 1
    [[ "$stamp" =~ ^(0|[1-9][0-9]{0,17})$ ]] || return 1
    printf '%s\n' "$stamp"
}
HARNESS_ENTRY_NS="$(monotonic_ns)" || { echo 'timing_error: host monotonic clock unavailable' >&2; exit 1; }

HOST="${HOST:-jetson.local}"
PORT="${PORT:-1-2.1}"
RECEIVER=""
DISPLAY=""
STORE=""
ADB_SERIAL=""
OUT=""
BUDGET_MS="${BUDGET_MS:-5000}"
RESTART_BUDGET_MS="${RESTART_BUDGET_MS:-10000}"
EVIDENCE_WAIT_MS="${EVIDENCE_WAIT_MS:-10000}"
SETTLE_MS="${SETTLE_MS:-12000}"
READINESS_ONLY=0
ONLY=""
ONLY_SEEN=0
SCENARIOS=(usb_unplug_replug receiver_restart consumer_restart
          phone_lock_unlock phone_aa_restart unknown_phone malformed_input)
SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 -o ServerAliveCountMax=2)
usage() {
    sed -n '2,55p' "$0"
    exit 2
}

while (($# > 0)); do
    case "$1" in
        --host) HOST="$2"; shift 2 ;;
        --port) PORT="$2"; shift 2 ;;
        --receiver) RECEIVER="$2"; shift 2 ;;
        --display) DISPLAY="$2"; shift 2 ;;
        --store) STORE="$2"; shift 2 ;;
        --adb-serial) ADB_SERIAL="$2"; shift 2 ;;
        --out)
            (($# >= 2)) || usage
            OUT="$2"; shift 2 ;;
        --budget-ms) BUDGET_MS="$2"; shift 2 ;;
        --only)
            if (($# < 2)); then
                echo "refusing --only without a value; accepted values: ${SCENARIOS[*]}" >&2
                exit 2
            fi
            ONLY="$2"; ONLY_SEEN=1; shift 2 ;;
        --readiness-only) READINESS_ONLY=1; shift ;;
        -h|--help) usage ;;
        *) echo "unknown argument: $1" >&2; usage ;;
    esac
done

if [[ "${BASH_SOURCE[0]}" == "$0" && -z "$OUT" ]]; then
    echo '--out is required; choose a durable capture directory' >&2
    usage
fi
RESULTS_DIR="$(mktemp -d)"
RESULTS_TSV="${RESULTS_DIR}/results.tsv"
# One shared connection: a login per probe costs about 0.4 s, and a scenario
# makes about ten probes inside its budget.
SSH_OPTS+=(-o ControlMaster=auto -o "ControlPath=${RESULTS_DIR}/ssh" -o ControlPersist=60)
: > "${RESULTS_TSV}"

# Hostile-argument neutralization (gate P3): a leading-dash HOST would be read
# as an ssh OPTION (e.g. -oProxyCommand=...) and a quote-bearing PORT would
# break out of a remote command string. HOST is refused outright when it could
# be an option; every value that enters a remote command string goes through
# shq(); every value that enters the JSON goes through json_escape(); the host
# itself is never written raw (sha256:16 tag only).
if [[ "$HOST" == -* ]]; then
    echo "refusing hostile --host value (leading dash): must not be an ssh option" >&2
    exit 2
fi
for budget in BUDGET_MS:5000 RESTART_BUDGET_MS:10000; do
    budget_name="${budget%:*}"
    if ! [[ "${!budget_name}" =~ ^[0-9]+$ ]]; then
        echo "refusing hostile ${budget_name} value: must be a plain integer" >&2
        exit 2
    fi
    printf -v "$budget_name" '%s' "$(python3 -c 'import sys; n=int(sys.argv[1]); print(n if 1 <= n <= int(sys.argv[2]) else "")' "${!budget_name}" "${budget#*:}")"
    if [[ -z "${!budget_name}" ]]; then
        echo "refusing ${budget_name}: contract requires 1..${budget#*:}" >&2
        exit 2
    fi
done
if ! [[ "$EVIDENCE_WAIT_MS" =~ ^[0-9]+$ ]]; then
    echo "refusing hostile EVIDENCE_WAIT_MS value: must be a plain integer" >&2
    exit 2
fi

if ! [[ "$SETTLE_MS" =~ ^[0-9]{1,5}$ ]]; then
    echo "refusing hostile SETTLE_MS value: must be an integer of at most 5 digits" >&2
    exit 2
fi

# --only selection contract (gate N3): an empty value, an unknown name or a
# malformed list selects ZERO scenarios, and a verdict over zero recorded rows
# reads PASS - a vacuous pass over no evidence. Refuse at parse time with a
# usage error naming the accepted values: fail closed, never a PASS.
if (( ONLY_SEEN )); then
    only_ok=1
    if [[ -z "${ONLY}" ]]; then
        only_ok=0
    elif [[ ! "${ONLY}" =~ ^[a-z_]+(,[a-z_]+)*$ ]]; then
        only_ok=0
    else
        for token in ${ONLY//,/ }; do
            token_known=0
            for scenario in "${SCENARIOS[@]}"; do
                [[ "${token}" == "${scenario}" ]] && token_known=1
            done
            (( token_known )) || only_ok=0
        done
    fi
    if (( ! only_ok )); then
        echo "refusing --only value: expected a comma-separated list of scenario names; accepted values: ${SCENARIOS[*]}" >&2
        exit 2
    fi
fi

# Desktop session on the target: AA_DISPLAY (default :1) and, when set, AA_XAUTHORITY.
for value in "${AA_DISPLAY:=:1}" "${AA_XAUTHORITY:=}"; do
    if [[ ! "$value" =~ ^[A-Za-z0-9_:./-]*$ ]]; then
        echo "refusing AA_DISPLAY/AA_XAUTHORITY: not a plain display or path value" >&2
        exit 2
    fi
done
REMOTE_X_ENV="export DISPLAY=${AA_DISPLAY};${AA_XAUTHORITY:+ export XAUTHORITY=${AA_XAUTHORITY};}"

shq() { printf '%q' "$1"; }

# Bounded remote command (hung_commands class): 30 s hard ceiling per ssh.
# A batch ssh has no desktop session, so every remote command exports the
# session bus + display first: without them `busctl --user` fails with
# "Failed to get credentials: No such device or address" and the Qt display
# consumer aborts with no DISPLAY. $(id -u) must expand on the TARGET (escaped
# here); it is the ssh login user's uid, not this host's.
remote() {
    local limit=30 rc=0 now remaining
    if [[ -n "${STIMULUS_NS:-}" && "${CLEANING:-0}" == 0 && -z "${TERMINAL_NS:-}" ]]; then
        now="$(monotonic_ns)" || { printf timing_error > "$TIMING_FAULT"; return 125; }
        remaining=$(( DEADLINE_NS - now ))
        (( remaining > 0 )) || return 124
        printf -v limit '%d.%09d' "$(( remaining / 1000000000 ))" "$(( remaining % 1000000000 ))"
    fi
    timeout "$limit" ssh "${SSH_OPTS[@]}" -- "$HOST" \
        "export DBUS_SESSION_BUS_ADDRESS=\"unix:path=/run/user/\$(id -u)/bus\"; ${REMOTE_X_ENV} $*" || rc=$?
    if [[ -n "${STIMULUS_NS:-}" && "${CLEANING:-0}" == 0 && -z "${TERMINAL_NS:-}" ]]; then
        now="$(monotonic_ns)" || { printf timing_error > "$TIMING_FAULT"; return 125; }
        (( now < DEADLINE_NS )) || return 124
    fi
    return "$rc"
}

json_escape() { printf '%s' "$1" | tr -d '\000' | sed 's/\\/\\\\/g; s/"/\\"/g'; }

host_tag="$(printf '%s' "$HOST" | sha256sum | cut -c1-16)"
PORT_Q="$(shq "$PORT")"

# Append one scenario record: name, status, recovery_ms (or ""), retries (or ""),
# evidence, detail, frames_painted_baseline (or ""). '|' (not tab) is the field
# separator: tab is IFS whitespace and collapses the empty recovery/retries
# fields, which shifted values into the wrong JSON slots.
FRAMES_BASELINE=""
SCENARIO_NAME=""
SCENARIO_BUDGET_MS="$BUDGET_MS"
STIMULUS_NS=""
DEADLINE_NS=""
TERMINAL_NS=""
TERMINAL_SCENARIO=""
TIMING_FAULT="${RESULTS_DIR}/timing-fault"
RECORDED=0
CLEANING=0

scenario_budget_ms() {
    case "$1" in
        receiver_restart|consumer_restart|phone_aa_restart) echo "$RESTART_BUDGET_MS" ;;
        *) echo "$BUDGET_MS" ;;
    esac
}

reset_scenario() {
    SCENARIO_NAME="$1"
    SCENARIO_BUDGET_MS="$(scenario_budget_ms "$1")"
    # The receiver generations (and attempt) this row's evidence can come from.
    SCENARIO_GEN_LO="$RECEIVER_GENERATION" SCENARIO_ATTEMPT=0
    STIMULUS_NS="" DEADLINE_NS="" TERMINAL_NS="" TERMINAL_SCENARIO=""
    FRAMES_BASELINE="" RECORDED=0
    : > "$TIMING_FAULT"
}

arm_scenario() {
    if [[ -n "$STIMULUS_NS" ]]; then
        printf timing_error_rearmed > "$TIMING_FAULT"
        return 1
    fi
    STIMULUS_NS="$(monotonic_ns)" || { printf timing_error_clock > "$TIMING_FAULT"; return 1; }
    DEADLINE_NS=$(( STIMULUS_NS + SCENARIO_BUDGET_MS * 1000000 ))
}

# Called in the parent only AFTER all scenario-specific terminal predicates.
complete_scenario() {
    TERMINAL_SCENARIO="$SCENARIO_NAME"
    TERMINAL_NS="$(monotonic_ns)" || { printf timing_error_clock > "$TIMING_FAULT"; return 1; }
}

# Not part of any scenario's budget: no stimulus has been sent yet. A session
# that is not projecting is left to the scenario, which records the failure.
settle_session() {
    [[ "$1" == malformed_input || "$1" == unknown_phone ]] && return 0
    wait_projecting "$BUDGET_MS" || return 0
    sleep "$(printf '%d.%03d' "$((10#$SETTLE_MS / 1000))" "$((10#$SETTLE_MS % 1000))")"
}

run_scenario() {
    local combined_results="$RESULTS_TSV"
    RESULTS_TSV="${RESULTS_DIR}/scenario.tsv"
    : > "$RESULTS_TSV"
    reset_scenario "$1"
    settle_session "$1"
    "scenario_$1"
    if (( RECORDED != 1 )); then
        : > "$RESULTS_TSV"
        RECORDED=0
        record "$1" FAILED "" "" "" scenario_result_count_invalid
    fi
    cat "$RESULTS_TSV" >> "$combined_results"
    RESULTS_TSV="$combined_results"
}

record() {
    local name="$1" status="$2" recovery="" retries="$4" evidence="$5" detail="$6"
    local now elapsed="" delta
    if [[ -n "$STIMULUS_NS" || "$status" == PASS || -s "$TIMING_FAULT" ]]; then
        now="$(monotonic_ns)" || now=""
        if [[ -s "$TIMING_FAULT" || ! "$STIMULUS_NS" =~ ^(0|[1-9][0-9]{0,17})$ ||
              ! "$DEADLINE_NS" =~ ^(0|[1-9][0-9]{0,17})$ ||
              ! "$now" =~ ^(0|[1-9][0-9]{0,17})$ || "$name" != "$SCENARIO_NAME" ]] ||
              (( now < STIMULUS_NS || DEADLINE_NS != STIMULUS_NS + SCENARIO_BUDGET_MS * 1000000 )); then
            status=FAILED detail=timing_error_invalid_context
        else
            elapsed="$(( (now - STIMULUS_NS) / 1000000 ))"
            if [[ -n "$TERMINAL_NS" ]]; then
                if [[ ! "$TERMINAL_NS" =~ ^(0|[1-9][0-9]{0,17})$ || "$TERMINAL_SCENARIO" != "$name" ]] ||
                    (( TERMINAL_NS < STIMULUS_NS || TERMINAL_NS > now )); then
                    status=FAILED detail=timing_error_invalid_terminal
                else
                    delta=$(( TERMINAL_NS - STIMULUS_NS ))
                    # Compare ns BEFORE converting to the reporting unit.
                    if (( delta >= SCENARIO_BUDGET_MS * 1000000 )); then
                        status=FAILED detail=recovery_exceeded_budget
                    fi
                    recovery="$(printf '%d.%06d' "$(( delta / 1000000 ))" "$(( delta % 1000000 ))")"
                fi
            elif [[ "$status" == PASS ]]; then
                status=FAILED detail=timing_error_missing_terminal
            elif (( now >= DEADLINE_NS )); then
                status=FAILED detail=recovery_exceeded_budget
            fi
        fi
    fi
    printf '%s|%s|%s|%s|%s|%s|%s|%s\n' "$name" "$status" "$recovery" "$retries" "$evidence" "$detail" "${FRAMES_BASELINE}" "$elapsed" >> "${RESULTS_TSV}"
    printf '%s|%s|%s|%s\n' "$name" "${SCENARIO_GEN_LO:-$RECEIVER_GENERATION}" "$RECEIVER_GENERATION" "${SCENARIO_ATTEMPT:-0}" >> "${RESULTS_DIR}/rowgens.tsv"
    RECORDED=$(( RECORDED + 1 ))
    FRAMES_BASELINE=""
}

probe_deadline() {
    local now
    now="$(monotonic_ns)" || { printf timing_error_clock > "$TIMING_FAULT"; return 1; }
    PROBE_DEADLINE_NS=$(( now + $1 * 1000000 ))
    if [[ -n "$STIMULUS_NS" ]] && (( DEADLINE_NS < PROBE_DEADLINE_NS )); then
        PROBE_DEADLINE_NS="$DEADLINE_NS"
    fi
}

before_deadline() {
    local now
    now="$(monotonic_ns)" || { printf timing_error_clock > "$TIMING_FAULT"; return 1; }
    (( now < $1 ))
}

# D-Bus projection state (the same contract the task-30 harness uses).
projecting() {
    local state
    state="$(remote "busctl --user call org.custom.AndroidAutoReceiver /org/custom/AndroidAutoReceiver org.custom.AndroidAutoReceiver1 GetState 2>/dev/null" || true)"
    [[ "${state}" == *projecting* ]]
}

wait_projecting() {
    probe_deadline "$1" || return 1
    local deadline="$PROBE_DEADLINE_NS"
    while before_deadline "$deadline"; do
        if projecting; then
            before_deadline "$deadline"; return $?
        fi
        sleep 0.2
    done
    return 1
}

wait_not_projecting() {
    probe_deadline "$1" || return 1
    local deadline="$PROBE_DEADLINE_NS"
    while before_deadline "$deadline"; do
        if ! projecting; then
            before_deadline "$deadline"; return $?
        fi
        sleep 0.2
    done
    return 1
}

# Per-scenario log boundary "BYTES@NS": the receiver-log size and the TARGET's
# CLOCK_MONOTONIC (the receiver's emit_ns clock), read in one remote call, the
# clock first. A record after the byte offset counts as evidence only when its
# own emit_ns is not older than NS (#90 review 4): a stale record that stdout
# backpressure released after the offset can never pass as fresh evidence.
log_offset() {
    local out size ns
    out="$(remote "n=\$(python3 -c 'import time; print(time.monotonic_ns())') && s=\$(wc -c < /dev/shm/aa-wired-receiver.log 2>/dev/null) && echo boundary \$n \$s")" || return 1
    [[ "$out" =~ ^boundary\ (0|[1-9][0-9]{0,17})\ +(0|[1-9][0-9]{0,17})[[:blank:]]*$ ]] || return 1
    ns="${BASH_REMATCH[1]}" size="${BASH_REMATCH[2]}"
    printf '%s@%s\n' "$size" "$ns"
}

# The target's CLOCK_MONOTONIC alone (a boundary for a log that starts empty).
target_now_ns() {
    local out
    out="$(remote "python3 -c 'import time; print(time.monotonic_ns())'")" || return 1
    [[ "$out" =~ ^[[:blank:]]*(0|[1-9][0-9]{0,17})[[:blank:]]*$ ]] || return 1
    printf '%s\n' "${BASH_REMATCH[1]}"
}

boundary_bytes() { local b="${1:-0}"; b="${b%%@*}"; [[ "$b" =~ ^[0-9]+$ ]] || b=0; printf '%s' "$b"; }
boundary_ns() { [[ "${1:-}" == *@* ]] && printf '%s' "${1#*@}"; return 0; }

# Lines whose "emit_ns" is not older than $1 (string-safe integer compare); an
# unstamped line is never fresh. FRESH_AWK is the same filter for remote use.
FRESH_AWK_PROGRAM='match($0, /"emit_ns":[0-9]+/) { v = substr($0, RSTART + 10, RLENGTH - 10); if (length(v) > length(t) || (length(v) == length(t) && v >= t)) print }'
fresh_lines() {
    [[ "${1:-}" =~ ^[0-9]+$ ]] || return 0
    awk -v t="$1" "$FRESH_AWK_PROGRAM"
}
fresh_awk_remote() { # ns -> a remote pipeline stage (the ns was validated as digits)
    printf "awk -v t=%s %s" "$1" "$(shq "$FRESH_AWK_PROGRAM")"
}

# Receiver-log content written after the given boundary's byte offset.
log_since() {
    remote "tail -c +$(( $(boundary_bytes "$1") + 1 )) /dev/shm/aa-wired-receiver.log 2>/dev/null" || true
}

# Of that content, the records emitted after the boundary (stamped, fresh).
fresh_since() {
    local ns
    ns="$(boundary_ns "$1")"
    [[ "$ns" =~ ^[0-9]+$ ]] || return 0
    log_since "$1" | fresh_lines "$ns"
}

# Receiver log integrity (#90 review), across every receiver generation and the
# separate admission attempt. Each log must end in the logger's log_complete
# record; an unreadable or missing log counts as incomplete. Prints the
# aa_log_integrity flags, e.g. "generations=2 complete=1 state_lost=0 ...".
INTEGRITY_TOOL="$(cd "$(dirname "${BASH_SOURCE[0]}")/../perf" && pwd)/aa_log_integrity.py"
receiver_log_audit() {
    local stream entries="" entry
    # The manifest (#90 review 4): every receiver generation this run started,
    # by number, plus the admission attempt when it ran. A missing or
    # unreadable log is reported as such, never skipped; "### last" carries
    # each log's last JSON record so log_complete must be its terminal record.
    for entry in "${RECEIVER_LOGS[@]}"; do entries+=" $(shq "$entry")"; done
    if (( RECEIVER_GENERATION > 0 )); then
        entries+=" $(shq "gen${RECEIVER_GENERATION}:/dev/shm/aa-wired-receiver.log")"
    fi
    (( ATTEMPT_LAUNCHED )) && entries+=" $(shq "attempt:/dev/shm/aa-wired-receiver-attempt.log")"
    stream="$(remote "for e in ${entries}; do l=\"\${e%%:*}\"; f=\"\${e#*:}\"; echo \"### \$l\"; if [ ! -e \"\$f\" ]; then echo '### missing'; continue; fi; grep -E '\"event\":\"(log_complete|runtime_log_dropped|media_telemetry_dropped)\"' \"\$f\"; [ \$? -le 1 ] || { echo '### unreadable'; continue; }; echo '### last'; grep '^{' \"\$f\" | tail -n 1; done; echo '### end'" 2>/dev/null)" ||
        stream="### unreadable"
    # The trailing end marker proves the listing itself completed.
    if [[ "$stream" != *"### end"* ]]; then stream="### unreadable"; fi
    stream="${stream%%### end*}"
    printf '%s\n' "$stream" | python3 -I "$INTEGRITY_TOOL" generations
}

# Stop the receiver and wait for it to exit, so its final summaries and
# log_complete record are on disk before the audit (bounded; a receiver that
# does not exit leaves its log incomplete, which the audit fails closed).
stop_receiver_for_audit() {
    [[ -n "${RECEIVER_PID}" ]] || return 0
    remote "kill ${RECEIVER_PID} 2>/dev/null || true; for n in \$(seq 1 100); do kill -0 ${RECEIVER_PID} 2>/dev/null || exit 0; sleep 0.1; done; exit 1" >/dev/null 2>&1 || true
}

# The receiver's run-cumulative reconnect-attempt counter ("retries":N).
retries_total() {
    remote "grep -o '\"retries\":[0-9]*' /dev/shm/aa-wired-receiver.log 2>/dev/null | grep -o '[0-9]*' | sort -n | tail -1" || true
}

# Per-disturbance retry delta (item 7): the attempts attributed to THIS
# disturbance (counter after minus counter at the disturbance), never the
# run-cumulative maximum. A counter that reset with a restarted receiver reads
# as 0 for the pre-disturbance baseline and the delta counts the fresh log.
retry_delta() {
    local before="${1:-0}" after delta
    after="$(retries_total)"
    [[ "${before}" =~ ^[0-9]+$ ]] || before=0
    [[ "${after}" =~ ^[0-9]+$ ]] || after=0
    delta=$(( after - before ))
    if (( delta < 0 )); then
        delta=0
    fi
    printf '%s\n' "${delta}"
}

# ---- observed-evidence probes (gate P2: PASS requires OBSERVED evidence) ----

# Painted-frames evidence from the SHIPPED dummy display's test-only status
# channel (task 24 testcontrol). Item 8: the baseline counter is recorded at
# the recovery start and post-recovery frames must GROW past it with render_ok
# - a stuck counter is not post-recovery painting (video_sent alone only proves
# units crossed the channel, not that anything painted).
painted_frame_probe() {
    # Only the reply to this request counts: a display that is busy reconnecting
    # answers late, and its previous line would name an older count.
    local line id="f${EPOCHREALTIME//[!0-9]/}-${RANDOM}"
    line="$(remote "printf 'status ${id}\n' > /dev/shm/aa-disp.in 2>/dev/null && for n in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do sleep 0.05; grep -m1 '\"event\":\"status\".*\"request\":\"${id}\"}' /dev/shm/aa-wired-display.log 2>/dev/null && exit 0; done; exit 1" 2>/dev/null)" || return 1
    # Parse the whole JSON value, never an integer prefix; compare in Python so
    # unsigned display counters cannot overflow Bash's signed arithmetic.
    python3 -c '
import json, sys
try:
    status = json.loads(sys.argv[1])
except (ValueError, RecursionError):
    sys.exit(1)
if not isinstance(status, dict):
    sys.exit(1)
count = status.get("frames_painted")
if type(count) is not int or not 0 <= count <= 2**64 - 1:
    sys.exit(1)
if sys.argv[2]:
    baseline = int(sys.argv[2])
    if not 0 <= baseline < count or count <= 0 or status.get("render_ok") is not True:
        sys.exit(1)
print(count)
' "$line" "${1:-}"
}

frames_painted_baseline() {
    painted_frame_probe
}

# The baseline once more after the disturbance, from the first display that answers.
frames_rebaseline() {
    until FRAMES_BASELINE="$(frames_painted_baseline)"; do
        before_deadline "$DEADLINE_NS" || { FRAMES_BASELINE=""; return 1; }
        sleep 0.1
    done
}

painted_frames_grew() {
    local baseline="${1:-}"
    [[ "$baseline" =~ ^(0|[1-9][0-9]{0,19})$ ]] || return 1
    painted_frame_probe "$baseline" >/dev/null
}

# A sink write names when its sound starts playing, which can still be ahead.
# Keep only writes that have started since t (string-safe integer compares).
PLAYED_AWK_PROGRAM='function le(a, b) { return length(a) < length(b) || (length(a) == length(b) && a "" <= b "") } match($0, /"presented_ns":[0-9]+/) { v = substr($0, RSTART + 15, RLENGTH - 15); if (le(t, v) && le(v, now)) print }'

# Sound evidence in this window: one sink write whose sound has started playing,
# or the periodic pair. Timing can be emitted at final flush after a failed
# pump, so the pair needs the nonempty post-success audio_chunks record too; it
# is written every 2 s, which is too coarse for the budget on its own.
audio_pumped() {
    local since="${1:-0}" bytes ns fresh
    bytes="$(boundary_bytes "$since")" ns="$(boundary_ns "$since")"
    [[ "$ns" =~ ^[0-9]+$ ]] || return 1
    fresh="$(fresh_awk_remote "$ns")"
    remote "tail -c +$(( bytes + 1 )) /dev/shm/aa-wired-receiver.log 2>/dev/null | grep '\"event\":\"audio_write_completed\"' | ${fresh} | awk -v t=${ns} -v now=\$(python3 -c 'import time; print(time.monotonic_ns())') $(shq "$PLAYED_AWK_PROGRAM") | grep -q . && echo ok" >/dev/null 2>&1 && return 0
    remote "tail -c +$(( bytes + 1 )) /dev/shm/aa-wired-receiver.log 2>/dev/null | grep '\"event\":\"media_timing\"' | ${fresh} | grep -q . && tail -c +$(( bytes + 1 )) /dev/shm/aa-wired-receiver.log 2>/dev/null | grep '\"event\":\"audio_chunks\"' | ${fresh} | grep -q . && echo ok" >/dev/null 2>&1
}

# Input delivery evidence: input_forwarded presence alone is not a delivery
# claim - only the ok:true record is ("ok":"false" means the send failed).
input_ok() {
    local since="${1:-0}" bytes ns
    bytes="$(boundary_bytes "$since")" ns="$(boundary_ns "$since")"
    [[ "$ns" =~ ^[0-9]+$ ]] || return 1
    remote "tail -c +$(( bytes + 1 )) /dev/shm/aa-wired-receiver.log 2>/dev/null | grep '\"event\":\"input_forwarded\",\"ok\":\"true\"' | $(fresh_awk_remote "$ns") | grep -q . && echo ok" >/dev/null 2>&1
}

# Drive one real display key event through the shipped testcontrol seam so the
# input path produces an observable input_forwarded record.
stimulate_input() {
    remote "printf 'key a press\nkey a release\n' > /dev/shm/aa-disp.in 2>/dev/null" >/dev/null 2>&1 || true
}

# Observed disturbance in the scenario's log window: the session's own
# reconnect telemetry (link lost / peer disconnected). Absence means the
# stimulus never reached the session - BLOCKED, never PASS (gate P2: a recovery
# claim without an observed dip is vacuous).
dip_observed() {
    local since="${1:-0}"
    local window
    # Only records emitted after the boundary (unstamped text never counts).
    window="$(fresh_since "${since}")"
    [[ "$window" == *'"kind":"reconnect"'* ]] && return 0
    return 1
}

# The dip can come after the stimulus returns (a phone whose app died is only
# noticed once it stays silent), while GetState still says projecting. $2 bounds
# the wait, in ms, inside the scenario budget.
wait_dip() {
    dip_observed "$1" && return 0
    probe_deadline "$2" || return 1
    local deadline="$PROBE_DEADLINE_NS"
    while before_deadline "$deadline"; do
        sleep 0.2
        dip_observed "$1" && return 0
    done
    return 1
}

# Observed rejection of an untrusted device: admission/link failure telemetry
# (transport_unauthorized_peer / session_unknown_phone 302 / connect failure).
# The session diag emits 302 as a NUMERIC JSON value ("code":302, unquoted) -
# the quoted "code":"302" shape never appears in the real log (N2).
rejection_shape() {
    local window="${1:-}"
    [[ "$window" == *transport_unauthorized_peer* ]] && return 0
    [[ "$window" == *session_unknown_phone* ]] && return 0
    [[ "$window" == *'"code":302'* ]] && return 0
    [[ "$window" == *connect-failed* ]] && return 0
    return 1
}

# The ATTRIBUTED rejection (item 2): the receiver's link-error record at
# admission rejection carries ADDITIVE identity+port fields for the rejected
# attempt (tools/wired-receiver/main.cpp - "phone_id" + "port"; existing fields
# unchanged). Prints "phone_id<TAB>port" for the first record that names the
# link error AND a rejection code AND both attribution fields; fails when the
# rejection cannot be attributed to a concrete attempt.
#
# Both fields are PSEUDONYMS (trust::redacted_label / aa::diagnostics::
# redact_identifier: "id-" + 16 hex, salted per process), never raw values, so
# this function cannot compare anything against a raw port. Correlation is done
# against attempt_startup_port() below - same process, same salt.
attributed_rejection() {
    local window="${1:-}" line phone_id port
    local id_re='"phone_id":"([^"]*)"'
    local port_re='"port":"([^"]*)"'
    while IFS= read -r line; do
        [[ "$line" == *'"event":"err"'* ]] || continue
        [[ "$line" == *'"detail":"link"'* ]] || continue
        rejection_shape "$line" || continue
        [[ "$line" =~ $id_re ]] || continue
        phone_id="${BASH_REMATCH[1]}"
        [[ "$line" =~ $port_re ]] || continue
        port="${BASH_REMATCH[1]}"
        [[ -n "$phone_id" && -n "$port" ]] || continue
        printf '%s\t%s\n' "$phone_id" "$port"
        return 0
    done <<< "$window"
    return 1
}

# The pseudonym of the USB port the attempt itself was opened on: the startup
# `connecting` record (run-wired-receiver logs the port through
# aa::diagnostics::redact_identifier before opening the link). The raw port
# cannot be recomputed here - the salt is per process - but the startup and
# refusal records of ONE attempt come from the same process, so equal
# pseudonyms prove the refusal names this attempt's port. Absence of the
# startup record means nothing can be correlated (fail closed, never PASS).
attempt_startup_port() {
    local window="${1:-}" line port
    local port_re='"port":"([^"]*)"'
    while IFS= read -r line; do
        [[ "$line" == *'"event":"connecting"'* ]] || continue
        [[ "$line" =~ $port_re ]] || continue
        port="${BASH_REMATCH[1]}"
        [[ -n "$port" ]] || continue
        printf '%s\n' "$port"
        return 0
    done <<< "$window"
    return 1
}

# Full media evidence required before any recovery PASS: painted frames that
# GREW past the recorded baseline AND a successful audio pump AND a delivered
# input event (stimulated here).
media_evidence() {
    local since="${1:-0}" frames_baseline="${2:-}"
    probe_deadline "$EVIDENCE_WAIT_MS" || return 1
    local deadline="$PROBE_DEADLINE_NS" frames=0 audio=0 input=0
    while before_deadline "$deadline"; do
        # An event sent before the new session is active is refused, so repeat it.
        (( input )) || stimulate_input
        (( frames )) || { painted_frames_grew "${frames_baseline}" && frames=1; }
        (( audio )) || { audio_pumped "${since}" && audio=1; }
        (( input )) || { input_ok "${since}" && input=1; }
        if (( frames && audio && input )); then
            before_deadline "$deadline"; return $?
        fi
        sleep 0.2
    done
    return 1
}

# Live logs stay in the target's RAM: a disk stall there delays log writes by
# seconds (#90), and a late record blocks the row.
RECEIVER_PID=""
CONSUMER_PID=""
RECEIVER_SHA256=""
DISPLAY_SHA256=""
RECEIVER_GENERATION=0
RECEIVER_LOGS=()   # "genN:/path" for every archived generation (the audit manifest)
ATTEMPT_LAUNCHED=0
# The program this run starts, measured on the target; empty when it cannot be read.
target_sha256() {
    remote "sha256sum -- $(shq "$1")" 2>/dev/null | grep -oE '^[0-9a-f]{64}' || true
}

# Unique per run, so an archive left by an earlier run can never stand in for
# one of this run's generations.
RUN_TAG="$(date +%s)-$$-${RANDOM}"
start_receiver() {
    [[ -n "${RECEIVER}" ]] || return 1
    local args="--port ${PORT_Q}"
    [[ -n "${STORE}" ]] && args="${args} --store $(shq "$STORE")"
    # Each receiver generation keeps its own log (#90 review): a restart must
    # never erase the previous generation's loss evidence or completion record.
    if (( RECEIVER_GENERATION > 0 )); then
        local archive="/dev/shm/aa-wired-receiver.${RUN_TAG}.gen${RECEIVER_GENERATION}.log"
        # A failed rename leaves this generation missing in the audit (the
        # next receiver truncates the live log): incomplete, never skipped.
        remote "mv -f /dev/shm/aa-wired-receiver.log ${archive} 2>/dev/null; true" >/dev/null 2>&1 || true
        RECEIVER_LOGS+=("gen${RECEIVER_GENERATION}:${archive}")
    fi
    RECEIVER_GENERATION=$(( RECEIVER_GENERATION + 1 ))
    RECEIVER_PID="$(remote "nohup $(shq "$RECEIVER") ${args} > /dev/shm/aa-wired-receiver.log 2>&1 & echo \$!" 2>/dev/null | tr -dc '0-9')"
    [[ -n "${RECEIVER_PID}" ]]
}

start_consumer() {
    [[ -n "${DISPLAY}" ]] || return 1
    # The display runs with the shipped test-only stdin control channel open on
    # a FIFO (<> keeps the open non-blocking): it is the painted-frames and
    # input-stimulation evidence source for the PASS gates.
    CONSUMER_PID="$(remote "mkfifo /dev/shm/aa-disp.in 2>/dev/null || true; nohup $(shq "$DISPLAY") --test-only-autostart --test-only-control-stdin <>/dev/shm/aa-disp.in > /dev/shm/aa-wired-display.log 2>&1 & echo \$!" 2>/dev/null | tr -dc '0-9')"
    [[ -n "${CONSUMER_PID}" ]]
}

# Process liveness BY PID (never `pgrep -f`: the remote command line contains
# the pattern, so pgrep -f self-matches and always reports alive).
proc_alive() {
    [[ -n "${1:-}" ]] || return 1
    remote "kill -0 $1 2>/dev/null && echo alive || echo gone" 2>/dev/null | grep -q alive
}

# Explicit per-PID state: only a literal "gone" observes termination - a probe
# that failed or reported anything else is NOT death evidence (fail closed).
proc_state() {
    remote "kill -0 $1 2>/dev/null && echo alive || echo gone" 2>/dev/null | tr -dc 'a-z'
}

# Waits up to 3 s for the tracked child to be observed gone.
wait_gone() {
    local tries
    for (( tries = 0; tries < 30; tries++ )); do
        [[ "$(proc_state "$1")" == "gone" ]] && return 0
        sleep 0.1
    done
    return 1
}

scenario_selected() {
    [[ -z "${ONLY}" || ",${ONLY}," == *",$1,"* ]]
}

# adb `devices -l` maps each device to its USB port through the real
# `usb:<port>` device-info field: prints "serial<TAB>port" per device.
adb_port_map() {
    local listing line serial port tok
    listing="$(remote "adb devices -l 2>/dev/null" 2>/dev/null || true)"
    while IFS= read -r line; do
        serial="${line%%[[:space:]]*}"
        [[ -z "${serial}" || "${serial}" == List* ]] && continue
        port=""
        for tok in ${line}; do
            [[ "${tok}" == usb:* ]] && port="${tok#usb:}"
        done
        [[ -n "${port}" ]] || continue
        printf '%s\t%s\n' "${serial}" "${port}"
    done <<< "${listing}"
}

# One bounded admission attempt against the device on `port`, with the run's
# store unless another is named: an unapproved device fails admission and the receiver records the
# link-error event (exit 3). Distinct sockets and --no-bus keep the attempt
# from contending with the live session's endpoints.
# The receiver opens sockets only in a folder of this user's with mode 0700.
ATTEMPT_RC=0
drive_admission_attempt() { # port [approved list; default: the run's own]
    local args="--port $(shq "$1")" store="${2:-$STORE}"
    [[ -n "${store}" ]] && args="${args} --store $(shq "$store")"
    ATTEMPT_RC=0
    ATTEMPT_LAUNCHED=1 SCENARIO_ATTEMPT=1
    # A stale attempt log from an earlier run must never be audited as this one.
    remote "rm -f /dev/shm/aa-wired-receiver-attempt.log; true" >/dev/null 2>&1 || true
    remote "$(shq "$RECEIVER") ${args} --no-bus --duration-ms 3000 --video-socket /run/user/\$(id -u)/aa-attempt-video.sock --input-socket /run/user/\$(id -u)/aa-attempt-input.sock > /dev/shm/aa-wired-receiver-attempt.log 2>&1" >/dev/null 2>&1 || ATTEMPT_RC=$?
}

attempt_window() {
    remote "tail -c +1 /dev/shm/aa-wired-receiver-attempt.log 2>/dev/null" || true
}

# The intended stimulus device: the approved phone selected through the same
# adb port-match attribution (usb:<PORT>, or the ADB_SERIAL override). Prints
# its adb serial; fails when no device maps to the approved phone.
stimulus_serial() {
    local map serial port
    map="$(adb_port_map || true)"
    while IFS=$'\t' read -r serial port; do
        [[ -n "${serial}" ]] || continue
        if [[ "${port}" == "${PORT}" ]] ||
            { [[ -n "${ADB_SERIAL}" ]] && [[ "${serial}" == "${ADB_SERIAL}" ]]; }; then
            printf '%s\n' "${serial}"
            return 0
        fi
    done <<< "${map}"
    [[ -n "${ADB_SERIAL}" ]] || return 1
    printf '%s\n' "${ADB_SERIAL}"
}

# One stimulus on the INTENDED device (adb -s <serial>, never bare adb): the
# return code is the claim - a failed stimulus is a FAILED scenario, never
# swallowed (item 3 fail-closed).
adb_stimulus() {
    local serial="$1"
    shift
    remote "adb -s $(shq "$serial") $*"
}

# The phone's own word that its screen is off. Not mWakefulness: while Android
# Auto projects, that stays Awake for the car's display.
phone_screen_off() {
    [[ "$(adb_stimulus "$1" "shell dumpsys window policy" 2>/dev/null)" == *"screenState=SCREEN_STATE_OFF"* ]]
}

# The intended device's attribution label: the first phone_id the receiver
# recorded (the admitted phone's pseudonym; raw keys never cross the boundary).
intended_phone_label() {
    local window line
    window="$(log_since 0)"
    local id_re='"phone_id":"([^"]*)"'
    while IFS= read -r line; do
        [[ "$line" =~ $id_re ]] || continue
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    done <<< "$window"
    return 1
}

# The observed state/flow dip must correlate to the intended device via the
# same identity attribution (item 3): the dip record carries phone_id and it
# must name the intended (admitted) phone - a transition attributed to any
# other identity is not this device's recovery.
dip_attributed() {
    local since="${1:-0}" label="${2:-}"
    [[ -n "${label}" ]] || return 1
    local window line
    window="$(fresh_since "${since}")"
    while IFS= read -r line; do
        [[ "$line" == *'"kind":"reconnect"'* ]] || continue
        [[ "$line" == *"\"phone_id\":\"${label}\""* ]] && return 0
    done <<< "$window"
    return 1
}

# ---- scenario implementations (each records exactly one row) ----
# PASS is earned only with observed evidence: stimulus outcome + disturbance
# (dip/rejection) + recovery inside the budget window (bounded-wait evidence)
# + real media delivery. Anything unobservable is BLOCKED, never PASS.

# The bus can say projecting a moment before the log has the active record.
wait_active_event() {
    probe_deadline "$1" || return 1
    local deadline="$PROBE_DEADLINE_NS"
    while before_deadline "$deadline"; do
        remote "grep -q '\"event\":\"active\"' /dev/shm/aa-wired-receiver.log 2>/dev/null" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}

scenario_receiver_restart() {
    local recovery="" offset retries_before restart_ns
    # The stack is already up and projecting (item 4 setup): this scenario only
    # disturbs it and restarts the receiver.
    if ! wait_projecting "${BUDGET_MS}"; then
        record receiver_restart FAILED "" "" "" "no_initial_projection"
        return
    fi
    # Kill and verify the tracked child BY PID (item 5): pattern kills
    # (pkill/pgrep -f) self-match on the remote command line and can neither
    # kill nor observe this specific child's death.
    FRAMES_BASELINE="$(frames_painted_baseline)" ||
        { record receiver_restart FAILED "" "" "" frames_baseline_unavailable; return; }
    retries_before=0
    arm_scenario || { record receiver_restart FAILED "" "" "" timing_error_clock; return; }
    remote "kill ${RECEIVER_PID} 2>/dev/null || true" >/dev/null 2>&1 ||
        { record receiver_restart FAILED "" "" "" stimulus_failed; return; }
    # The receiver's process death is the observed state dip (gate P2).
    if ! wait_gone "${RECEIVER_PID}"; then
        record receiver_restart FAILED "" "" "dip_unobserved" "receiver_did_not_stop"
        return
    fi
    wait_not_projecting 3000 || true
    # Evidence must be emitted by the restarted receiver: its target clock at launch.
    restart_ns="$(target_now_ns)" ||
        { record receiver_restart FAILED "" "" "" media_boundary_unavailable; return; }
    start_receiver || { record receiver_restart FAILED "" "" "" "restart_failed"; return; }
    # The display keeps its counter, and playback went on until the kill. Only
    # pictures after the old session has ended may count.
    frames_rebaseline ||
        { record receiver_restart FAILED "" "" "" frames_baseline_unavailable; return; }
    # From here every log record this row reads comes from the restarted
    # generation (the dip was observed by PID): only it can taint the row.
    SCENARIO_GEN_LO="$RECEIVER_GENERATION"
    # start_receiver launches with `> /dev/shm/aa-wired-receiver.log` (truncate):
    # the pre-restart offset points past EOF in the fresh log and would miss
    # genuine post-recovery media. The evidence window is the fresh log from
    # byte 0 (N4) and the retry baseline restarts with it (item 7); only
    # records emitted after the relaunch count (#90 review 4).
    offset="0@${restart_ns}"
    if wait_projecting "${SCENARIO_BUDGET_MS}"; then
        if ! wait_active_event 2000; then
            record receiver_restart FAILED "${recovery}" "$(retry_delta "${retries_before}")" "session_active_not_observed" "no_active_event"
            return
        fi
        if media_evidence "${offset}" "${FRAMES_BASELINE}"; then
            complete_scenario || true
            record receiver_restart PASS "" "$(retry_delta "${retries_before}")" "process_dip+active+frames+pump+input" "recovered"
        else
            record receiver_restart FAILED "${recovery}" "$(retry_delta "${retries_before}")" "process_dip+media_unobserved" "no_media_evidence_after_recovery"
        fi
    else
        record receiver_restart FAILED "" "$(retry_delta "${retries_before}")" "not_recovered" "not_recovered_within_budget"
    fi
}

scenario_consumer_restart() {
    local recovery="" media_offset retries_before
    # The stack is already up and projecting (item 4 setup): this scenario only
    # disturbs it and restarts the display.
    wait_projecting "${BUDGET_MS}" || { record consumer_restart FAILED "" "" "" "no_initial_projection"; return; }
    # Kill and verify the tracked child BY PID (item 5), never by pattern.
    retries_before="$(retries_total)"
    FRAMES_BASELINE="$(frames_painted_baseline)" ||
        { record consumer_restart FAILED "" "" "" frames_baseline_unavailable; return; }
    arm_scenario || { record consumer_restart FAILED "" "" "" timing_error_clock; return; }
    remote "kill ${CONSUMER_PID} 2>/dev/null || true" >/dev/null 2>&1 ||
        { record consumer_restart FAILED "" "" "" stimulus_failed; return; }
    # The consumer's process death is the observed state dip (gate P2).
    if ! wait_gone "${CONSUMER_PID}"; then
        record consumer_restart FAILED "" "" "dip_unobserved" "display_did_not_stop"
        return
    fi
    start_consumer || { record consumer_restart FAILED "" "" "" "restart_failed"; return; }
    # Snapshot after restart so baseline-time media cannot qualify recovery.
    media_offset="$(log_offset)" ||
        { record consumer_restart FAILED "" "" "" media_boundary_unavailable; return; }
    # The restarted display owns a new counter: require an observed baseline
    # again, not a fabricated zero or the previous process's counter.
    frames_rebaseline ||
        { record consumer_restart FAILED "" "" "" frames_baseline_unavailable; return; }
    if wait_projecting "${SCENARIO_BUDGET_MS}"; then
        if media_evidence "${media_offset}" "${FRAMES_BASELINE}"; then
            complete_scenario || true
            record consumer_restart PASS "" "$(retry_delta "${retries_before}")" "process_dip+frames+pump+input" "recovered"
        else
            record consumer_restart FAILED "${recovery}" "$(retry_delta "${retries_before}")" "process_dip+media_unobserved" "no_media_evidence_after_recovery"
        fi
    else
        record consumer_restart FAILED "" "$(retry_delta "${retries_before}")" "not_recovered" "not_recovered_within_budget"
    fi
}

scenario_usb_unplug_replug() {
    local recovery="" offset media_offset retries_before
    wait_projecting "${BUDGET_MS}" || { record usb_unplug_replug FAILED "" "" "" "no_initial_projection"; return; }
    offset="$(log_offset)" ||
        { record usb_unplug_replug FAILED "" "" "" dip_boundary_unavailable; return; }
    retries_before="$(retries_total)"
    FRAMES_BASELINE="$(frames_painted_baseline)" ||
        { record usb_unplug_replug FAILED "" "" "" frames_baseline_unavailable; return; }
    arm_scenario || { record usb_unplug_replug FAILED "" "" "" timing_error_clock; return; }
    UNBOUND_PORT="${PORT}"
    if ! remote "sudo -n sh -c 'echo -n ${PORT_Q} > /sys/bus/usb/drivers/usb/unbind'" >/dev/null 2>&1; then
        record usb_unplug_replug FAILED "" "" "" "sysfs_unbind_requires_passwordless_sudo"
        return
    fi
    sleep 1
    # The receiver's own USB reset can bring the device back before this bind,
    # which then fails although the port is bound.
    if ! remote "sudo -n sh -c 'echo -n ${PORT_Q} > /sys/bus/usb/drivers/usb/bind' || for n in 1 2 3 4 5 6 7 8 9 10; do test -e /sys/bus/usb/devices/${PORT_Q}/driver && exit 0; sleep 0.1; done; test -e /sys/bus/usb/devices/${PORT_Q}/driver" >/dev/null 2>&1; then
        record usb_unplug_replug FAILED "" "" "" "sysfs_bind_requires_passwordless_sudo"
        return
    fi
    UNBOUND_PORT=""
    media_offset="$(log_offset)" ||
        { record usb_unplug_replug FAILED "" "" "" media_boundary_unavailable; return; }
    # Playback went on until the unbind, a second ago: count from here.
    frames_rebaseline ||
        { record usb_unplug_replug FAILED "" "" "" frames_baseline_unavailable; return; }
    if wait_projecting "${BUDGET_MS}"; then
        if ! dip_observed "${offset}"; then
            record usb_unplug_replug BLOCKED "${recovery}" "$(retry_delta "${retries_before}")" "dip_unobserved" "no_state_or_flow_dip_observed"
            return
        fi
        if media_evidence "${media_offset}" "${FRAMES_BASELINE}"; then
            complete_scenario || true
            record usb_unplug_replug PASS "" "$(retry_delta "${retries_before}")" "dip+frames+pump+input" "recovered_on_replug"
        else
            record usb_unplug_replug FAILED "${recovery}" "$(retry_delta "${retries_before}")" "dip+media_unobserved" "no_media_evidence_after_recovery"
        fi
    else
        record usb_unplug_replug FAILED "" "$(retry_delta "${retries_before}")" "not_recovered" "not_recovered_within_budget"
    fi
}

scenario_phone_lock_unlock() {
    local recovery="" offset media_offset retries_before serial label
    wait_projecting "${BUDGET_MS}" || { record phone_lock_unlock FAILED "" "" "" "no_initial_projection"; return; }
    serial="$(stimulus_serial)" || { record phone_lock_unlock BLOCKED "" "" "" "stimulus_device_unattributed"; return; }
    offset="$(log_offset)" ||
        { record phone_lock_unlock FAILED "" "" "" dip_boundary_unavailable; return; }
    retries_before="$(retries_total)"
    FRAMES_BASELINE="$(frames_painted_baseline)" ||
        { record phone_lock_unlock FAILED "" "" "" frames_baseline_unavailable; return; }
    label="$(intended_phone_label)" || label=""
    arm_scenario || { record phone_lock_unlock FAILED "" "" "" timing_error_clock; return; }
    adb_stimulus "${serial}" "shell input keyevent 26" >/dev/null 2>&1 ||
        { record phone_lock_unlock FAILED "" "" "" "stimulus_failed"; return; }
    # The screen being off is the disturbance: the session itself should survive
    # it, so the phone's own state is what proves the stimulus landed.
    local asleep=0 tries
    for (( tries = 0; tries < 10; tries++ )); do
        phone_screen_off "${serial}" && { asleep=1; break; }
        sleep 0.1
    done
    sleep 1
    adb_stimulus "${serial}" "shell input keyevent 224" >/dev/null 2>&1 ||
        { record phone_lock_unlock FAILED "" "" "" "stimulus_failed"; return; }
    adb_stimulus "${serial}" "shell input swipe 540 1600 540 400" >/dev/null 2>&1 ||
        { record phone_lock_unlock FAILED "" "" "" "stimulus_failed"; return; }
    media_offset="$(log_offset)" ||
        { record phone_lock_unlock FAILED "" "" "" media_boundary_unavailable; return; }
    # Pictures painted before or during the lock say nothing about the unlock.
    frames_rebaseline ||
        { record phone_lock_unlock FAILED "" "" "" frames_baseline_unavailable; return; }
    if wait_projecting "${BUDGET_MS}"; then
        if ! dip_observed "${offset}"; then
            if (( ! asleep )); then
                record phone_lock_unlock BLOCKED "${recovery}" "$(retry_delta "${retries_before}")" "dip_unobserved" "no_state_or_flow_dip_observed"
            elif media_evidence "${media_offset}" "${FRAMES_BASELINE}"; then
                complete_scenario || true
                record phone_lock_unlock PASS "" "$(retry_delta "${retries_before}")" "phone_slept+frames+pump+input" "projection_continued"
            else
                record phone_lock_unlock FAILED "${recovery}" "$(retry_delta "${retries_before}")" "phone_slept+media_unobserved" "no_media_evidence_after_recovery"
            fi
            return
        fi
        if ! dip_attributed "${offset}" "${label}"; then
            record phone_lock_unlock FAILED "${recovery}" "$(retry_delta "${retries_before}")" "dip_unattributed" "dip_not_attributed_to_intended_device"
            return
        fi
        if media_evidence "${media_offset}" "${FRAMES_BASELINE}"; then
            complete_scenario || true
            record phone_lock_unlock PASS "" "$(retry_delta "${retries_before}")" "dip+frames+pump+input" "recovered_after_unlock"
        else
            record phone_lock_unlock FAILED "${recovery}" "$(retry_delta "${retries_before}")" "dip+media_unobserved" "no_media_evidence_after_recovery"
        fi
    else
        record phone_lock_unlock FAILED "" "$(retry_delta "${retries_before}")" "not_recovered" "not_recovered_within_budget"
    fi
}

scenario_phone_aa_restart() {
    local recovery="" offset media_offset retries_before serial label
    wait_projecting "${BUDGET_MS}" || { record phone_aa_restart FAILED "" "" "" "no_initial_projection"; return; }
    serial="$(stimulus_serial)" || { record phone_aa_restart BLOCKED "" "" "" "stimulus_device_unattributed"; return; }
    offset="$(log_offset)" ||
        { record phone_aa_restart FAILED "" "" "" dip_boundary_unavailable; return; }
    retries_before="$(retries_total)"
    FRAMES_BASELINE="$(frames_painted_baseline)" ||
        { record phone_aa_restart FAILED "" "" "" frames_baseline_unavailable; return; }
    label="$(intended_phone_label)" || label=""
    arm_scenario || { record phone_aa_restart FAILED "" "" "" timing_error_clock; return; }
    adb_stimulus "${serial}" "shell am force-stop com.google.android.projection.gearhead" >/dev/null 2>&1 ||
        { record phone_aa_restart FAILED "" "" "" "stimulus_failed"; return; }
    if wait_projecting "${SCENARIO_BUDGET_MS}"; then
        if ! wait_dip "${offset}" 4000; then
            record phone_aa_restart BLOCKED "${recovery}" "$(retry_delta "${retries_before}")" "dip_unobserved" "no_state_or_flow_dip_observed"
            return
        fi
        if ! dip_attributed "${offset}" "${label}"; then
            record phone_aa_restart FAILED "${recovery}" "$(retry_delta "${retries_before}")" "dip_unattributed" "dip_not_attributed_to_intended_device"
            return
        fi
        # Only media after the dip counts: until then the old session's last
        # pictures and sound may still be playing out.
        media_offset="$(log_offset)" ||
            { record phone_aa_restart FAILED "" "" "" media_boundary_unavailable; return; }
        frames_rebaseline ||
            { record phone_aa_restart FAILED "" "" "" frames_baseline_unavailable; return; }
        if media_evidence "${media_offset}" "${FRAMES_BASELINE}"; then
            complete_scenario || true
            record phone_aa_restart PASS "" "$(retry_delta "${retries_before}")" "dip+frames+pump+input" "recovered_after_aa_restart"
        else
            record phone_aa_restart FAILED "${recovery}" "$(retry_delta "${retries_before}")" "dip+media_unobserved" "no_media_evidence_after_recovery"
        fi
    else
        record phone_aa_restart FAILED "" "$(retry_delta "${retries_before}")" "not_recovered" "not_recovered_within_budget"
    fi
}

scenario_unknown_phone() {
    # A second, unapproved device must drive its OWN admission attempt and the
    # rejection must be OBSERVED and ATTRIBUTED to that attempt - a quiet log,
    # or a rejection that cannot be attributed, never proves fail-closed.
    # (a) map ADB devices to USB ports via `adb devices -l` (usb:<port>): the
    # second device is selected by port match and must differ from the approved
    # phone in BOTH identity (serial) and port.
    local map approved_serial="" d2_serial="" d2_port="" serial port
    map="$(adb_port_map || true)"
    while IFS=$'\t' read -r serial port; do
        [[ -n "${serial}" ]] || continue
        if [[ "${port}" == "${PORT}" ]] ||
            { [[ -n "${ADB_SERIAL}" ]] && [[ "${serial}" == "${ADB_SERIAL}" ]]; }; then
            approved_serial="${serial}"
        fi
    done <<< "${map}"
    while IFS=$'\t' read -r serial port; do
        [[ -n "${serial}" ]] || continue
        [[ "${serial}" == "${approved_serial}" ]] && continue
        [[ "${port}" == "${PORT}" ]] && continue
        d2_serial="${serial}"
        d2_port="${port}"
        break
    done <<< "${map}"
    if [[ -z "${d2_serial}" ]]; then
        unlisted_approved_phone
        return
    fi
    # (b) drive the SECOND device through admission: one bounded receiver run
    # on ITS port with the same store. The link-error record of that attempt
    # carries the rejected attempt's identity+port (additive fields).
    arm_scenario || { record unknown_phone FAILED "" "" "" timing_error_clock; return; }
    # The row's only log evidence is the attempt's own log, never the live
    # receiver's: an empty generation range leaves just the attempt.
    SCENARIO_GEN_LO=$(( RECEIVER_GENERATION + 1 ))
    drive_admission_attempt "${d2_port}"
    judge_unknown_attempt || return 0
    complete_scenario || true
    record unknown_phone PASS "" "" "attributed_rejection" "unknown_device_rejected_fail_closed"
}

# Returns 0 only for an attributed rejection; otherwise records the row.
judge_unknown_attempt() {
    local window attribution phone_id attempt_port startup_port
    window="$(attempt_window)"
    case "${ATTEMPT_RC}" in
        3) ;;
        0)
            record unknown_phone FAILED "" "" "admission_accepted" "unknown_device_admitted"
            return 1 ;;
        *)
            record unknown_phone BLOCKED "" "" "" "admission_attempt_not_observable"
            return 1 ;;
    esac
    # (c) assert the attributed rejection: the identity/port name the second
    # device's OWN attempt and differ from the approved phone's.
    if attribution="$(attributed_rejection "${window}")"; then
        phone_id="${attribution%%$'\t'*}"
        attempt_port="${attribution#*$'\t'}"
        # Both values are per-process pseudonyms, so the refusal is correlated
        # with the STARTUP record of this very attempt: equal pseudonyms mean the
        # refusal names the port this attempt was opened on (d2_port, which the
        # selection above guarantees differs from the approved PORT in identity
        # and port). A refusal naming any other port - including the approved
        # phone's - fails the equality and lands in the mismatch branch below.
        # ADB device selection stays raw-port based and independent of this.
        if ! startup_port="$(attempt_startup_port "${window}")"; then
            record unknown_phone BLOCKED "" "" "rejection_unattributed" "attempt_port_pseudonym_unobserved"
            return 1
        fi
        if [[ "${attempt_port}" != "${startup_port}" ]]; then
            record unknown_phone FAILED "" "" "rejection+other_port" "rejection_attributed_to_other_device"
            return 1
        fi
        if [[ "${window}" == *'"event":"active"'* || "${window}" == *'"event":"ready"'* ]]; then
            record unknown_phone FAILED "" "" "rejection+activation" "unknown_device_reached_active"
            return 1
        fi
        return 0
    fi
    if rejection_shape "${window}"; then
        record unknown_phone BLOCKED "" "" "rejection_unattributed" "rejection_unattributed_cannot_claim_fail_closed"
        return 1
    fi
    record unknown_phone BLOCKED "" "" "rejection_unobserved" "no_rejection_observed_cannot_claim_fail_closed"
    return 1
}

# Writes a private copy of the approved list in which the phone on `port` has a
# different serial, and prints its directory. Everything else stays equal, so the
# serial alone decides. The real list is only read. No serial is ever printed.
UNLISTED_STORE_PY='
import json, os, sys, tempfile
store, port = sys.argv[1:]
with open("/sys/bus/usb/devices/" + port + "/serial", encoding="utf-8") as f:
    serial = f.read().strip()
with open(store, encoding="utf-8") as f:
    doc = json.load(f)
other = serial[:-1] + ("1" if serial[-1:] == "0" else "0")
changed = False
for phone in doc["phones"]:
    identity = phone["identity"]
    for name in ("usb_serial", "aoa_serial"):
        if identity.get(name) == serial:
            identity[name] = other
            changed = True
text = json.dumps(doc, ensure_ascii=False, separators=(",", ":"))
if not serial or not changed or serial in text:
    sys.exit(1)
directory = tempfile.mkdtemp(prefix="aa-unlisted-", dir="/dev/shm")
with open(os.open(directory + "/phones.json", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as f:
    f.write(text)
print(directory)
'
UNLISTED_DIR=""
remove_unlisted_store() {
    [[ "$UNLISTED_DIR" =~ ^/dev/shm/aa-unlisted-[A-Za-z0-9_]+$ ]] || return 0
    remote "rm -rf -- ${UNLISTED_DIR}" >/dev/null 2>&1 || true
    UNLISTED_DIR=""
}

# Puts the phone back in its own USB mode, as if just plugged in. In accessory
# mode (18d1:2d00 to 2d05) it is off adb for a few seconds and shows another
# identity. Leaving the mode drops the bus, which can fail the adb command.
return_to_phone_mode() { # adb serial
    local id
    remote "timeout 15 adb -s $(shq "$1") wait-for-device && adb -s $(shq "$1") shell svc usb setFunctions mtp" >/dev/null 2>&1 || true
    probe_deadline 15000 || return 1
    local deadline="$PROBE_DEADLINE_NS"
    while before_deadline "$deadline"; do
        sleep 1
        id="$(remote "cd /sys/bus/usb/devices/${PORT_Q} && echo \$(cat idVendor):\$(cat idProduct)" 2>/dev/null || true)"
        [[ "$id" =~ ^[0-9a-f]{4}:[0-9a-f]{4}$ && ! "$id" =~ ^18d1:2d0[0-5]$ ]] && return 0
    done
    return 1
}

# Without a second device, the approved phone stands in for an unknown one: the
# receiver gets a list that does not name it and must refuse it. Then the same
# phone on the same port must project with the real list, so nothing but the list
# explains the refusal. This does not cover two phones attached at once.
unlisted_approved_phone() {
    local serial
    if [[ -z "$STORE" ]]; then
        record unknown_phone BLOCKED "" "" "" "second_device_absent_and_no_store_named"
        return
    fi
    # A phone that just entered accessory mode is off adb for a few seconds.
    settle_session unlisted_approved_phone
    if ! serial="$(stimulus_serial)"; then
        record unknown_phone BLOCKED "" "" "" "approved_phone_not_on_adb"
        return
    fi
    # The live receiver holds the port. Start as a phone just plugged in would:
    # in its own USB mode, not in the accessory mode the last session left.
    stop_receiver_for_audit
    if [[ -n "$RECEIVER_PID" ]] && ! wait_gone "$RECEIVER_PID"; then
        record unknown_phone BLOCKED "" "" "" "receiver_did_not_stop"
        return
    fi
    RECEIVER_PID=""
    if ! return_to_phone_mode "$serial"; then
        record unknown_phone BLOCKED "" "" "" "phone_did_not_leave_accessory_mode"
        return
    fi
    UNLISTED_DIR="$(remote "python3 -I -c $(shq "$UNLISTED_STORE_PY") $(shq "$STORE") ${PORT_Q}" 2>/dev/null)" || UNLISTED_DIR=""
    if [[ ! "$UNLISTED_DIR" =~ ^/dev/shm/aa-unlisted-[A-Za-z0-9_]+$ ]]; then
        UNLISTED_DIR=""
        record unknown_phone BLOCKED "" "" "" "approval_of_attached_phone_not_found"
        return
    fi
    arm_scenario || { record unknown_phone FAILED "" "" "" timing_error_clock; return; }
    # Evidence: the attempt, and the control's receiver generation.
    SCENARIO_GEN_LO=$(( RECEIVER_GENERATION + 1 ))
    drive_admission_attempt "$PORT" "$UNLISTED_DIR/phones.json"
    judge_unknown_attempt || return 0
    complete_scenario || true
    # A refusal past its deadline has failed; the control's log must not blur that.
    if [[ -n "$TERMINAL_NS" ]] && (( TERMINAL_NS >= DEADLINE_NS )); then
        record unknown_phone PASS "" "" "attributed_rejection" "refused_late"   # record() fails it
        return
    fi
    # The control starts from the same USB mode as the refused attempt and is not
    # part of its time.
    if ! STIMULUS_NS="" DEADLINE_NS="" return_to_phone_mode "$serial" || ! start_receiver || ! STIMULUS_NS="" DEADLINE_NS="" wait_projecting "$RESTART_BUDGET_MS"; then
        record unknown_phone BLOCKED "" "" "attributed_rejection" "approved_control_not_projecting"
        return
    fi
    record unknown_phone PASS "" "" "attributed_rejection+approved_control" "approved_phone_refused_while_unlisted"
}

scenario_malformed_input() {
    record malformed_input N/A "" "" "" "host_covered_by_ctest_wired_recovery_no_shell_injector"
}

# The phone's USB port while it is unbound (item 6): the cleanup must rebind a
# port left unbound by a failed/aborted scenario - never leave the device
# unbound after the run.
UNBOUND_PORT=""
rebind_unbound() {
    if [[ -n "${UNBOUND_PORT}" ]]; then
        remote "sudo -n sh -c 'echo -n $(shq "${UNBOUND_PORT}") > /sys/bus/usb/drivers/usb/bind'" >/dev/null 2>&1 || true
        UNBOUND_PORT=""
    fi
}

cleanup_target() {
    CLEANING=1
    rebind_unbound
    remove_unlisted_store
    # Teardown by tracked PID (item 5): pattern kills (pkill -f) self-match the
    # remote wrapper shell and can kill the wrong process.
    [[ -n "${CONSUMER_PID}" ]] && remote "kill ${CONSUMER_PID} 2>/dev/null || true" >/dev/null 2>&1 || true
    [[ -n "${RECEIVER_PID}" ]] && remote "kill ${RECEIVER_PID} 2>/dev/null || true" >/dev/null 2>&1 || true
}

write_result() {
    local overall_status="$1" blocked_on="$2"
    cleanup_target
    trap - EXIT
    local wall_end wall_ms=null
    wall_end="$(monotonic_ns)" || wall_end=""
    if [[ -n "$wall_end" ]]; then wall_ms=$(( (wall_end - HARNESS_ENTRY_NS) / 1000000 )); fi
    local subset="false"
    local only_field="null"
    local verdict_note="phase-A host-side acceptance is separate (ctest -R wired_recovery); this is the live record"
    if [[ -n "${ONLY}" ]]; then
        subset="true"
        only_field="\"$(json_escape "${ONLY}")\""
        verdict_note="SUBSET RUN (only=${ONLY}) - NOT a full-matrix pass; only the selected scenarios were exercised. Phase-A host-side acceptance is separate (ctest -R wired_recovery)"
    fi
    mkdir -p "$(dirname "$OUT")"
    {
        printf '{\n'
        printf '  "task": "31. Implement wired reconnect and recovery matrix",\n'
        printf '  "phase": "B (live device)",\n'
        printf '  "host": "sha256:%s",\n' "${host_tag}"
        printf '  "port": "%s",\n' "$(json_escape "$PORT")"
        printf '  "budget_ms": %s,\n' "$BUDGET_MS"
        printf '  "restart_budget_ms": %s,\n' "$RESTART_BUDGET_MS"
        printf '  "wall_ms": %s,\n' "$wall_ms"
        printf '  "finished_utc": "%s",\n' "$(date -u +%Y-%m-%dT%H:%M:%S+00:00)"
        printf '  "receiver_sha256": "%s",\n' "${RECEIVER_SHA256}"
        printf '  "display_sha256": "%s",\n' "${DISPLAY_SHA256}"
        printf '  "only": %s,\n' "${only_field}"
        printf '  "subset": %s,\n' "${subset}"
        printf '  "status": "%s",\n' "$overall_status"
        printf '  "blocked_on": "%s",\n' "$(json_escape "$blocked_on")"
        printf '  "scenarios": [\n'
        local first=1 name status recovery retries evidence detail frames_baseline elapsed
        while IFS='|' read -r name status recovery retries evidence detail frames_baseline elapsed; do
            [[ -n "${name}" ]] || continue
            (( first )) || printf ',\n'
            first=0
            printf '    {"name": "%s", "status": "%s", "recovery_ms": %s, "retries": %s, "evidence": "%s", "detail": "%s", "frames_painted_baseline": %s, "elapsed_ms": %s}' \
                "$(json_escape "$name")" "$(json_escape "$status")" \
                "${recovery:-null}" "${retries:-null}" \
                "$(json_escape "$evidence")" "$(json_escape "$detail")" \
                "${frames_baseline:-null}" "${elapsed:-null}"
        done < "${RESULTS_TSV}"
        printf '\n  ],\n'
        printf '  "budget_note": "recovery_ms is host-monotonic first-stimulus to COMPLETE terminal observation, ENFORCED strictly < %s ms (receiver_restart, consumer_restart and phone_aa_restart: < %s ms) on every PASS; exactly the boundary is FAILED; elapsed_ms includes partial observation and wall_ms includes setup and completed cleanup",\n' "$BUDGET_MS" "$RESTART_BUDGET_MS"
        printf '  "note": "%s"\n' "$(json_escape "${verdict_note}")"
        printf '}\n'
    } > "$OUT"
    echo "wrote $OUT (status=$overall_status${blocked_on:+ blocked_on=$blocked_on})"
}

if [[ "${BASH_SOURCE[0]}" != "$0" ]]; then return 0; fi


# ---- 1. reachability (bounded) ----
if ! remote "true" >/dev/null 2>&1; then
    record ssh BLOCKED "" "" "" "ssh_unreachable"
    write_result "BLOCKED" "ssh_unreachable"
    echo "BLOCKED: host not reachable over ssh" >&2
    exit 3
fi

# ---- 2. read-only readiness checks ----
phone_id="$(remote "cat /sys/bus/usb/devices/${PORT_Q}/idVendor 2>/dev/null | tr -d '\n'; echo -n ':'; cat /sys/bus/usb/devices/${PORT_Q}/idProduct 2>/dev/null | tr -d '\n'" || true)"
display_status="$(remote "for c in /sys/class/drm/card*-DP-1/status /sys/class/drm/card*-HDMI-A-1/status; do [ -f \"\$c\" ] && cat \"\$c\"; done" || true)"
adb_status="$(remote "command -v adb >/dev/null 2>&1 && adb devices 2>/dev/null | awk 'NR>1 && \$2==\"device\"{n++} END{print (n?n:0)}' || echo none" || true)"
policy="$(remote "{ test -f /etc/udev/rules.d/70-android-auto-receiver.rules || test -f /usr/lib/udev/rules.d/70-android-auto-receiver.rules; } && echo installed || echo absent" || true)"

echo "readiness: phone_id='$phone_id' policy='$policy'" >&2
echo "readiness: display='$display_status' adb='$adb_status'" >&2

if [[ -z "$phone_id" || "$phone_id" == ":" ]]; then
    record readiness BLOCKED "" "" "" "phone_absent_on_port"
    write_result "BLOCKED" "phone_absent_on_port"
    exit 3
fi
if [[ "$policy" != "installed" ]]; then
    record readiness BLOCKED "" "" "" "udev_policy_not_installed"
    write_result "BLOCKED" "udev_policy_not_installed"
    exit 3
fi
# Exact-token DRM status match (gate P2-C): `disconnected` must NOT read as
# `connected`. Only an exact `connected` status record passes the prerequisite.
display_connected="false"
for token in $display_status; do
    if [[ "$token" == "connected" ]]; then
        display_connected="true"
    fi
done
# nvidia-drm quirk fallback (lane-32 commit 3e60499): the kernel connector can stay
# `disconnected` while the X server drives the live monitor. Accept positive xrandr
# session evidence too - second field exactly `connected`, so `disconnected` never
# matches. The wire probe is grep-free (the QA fake-ssh shim intercepts `grep`);
# parsing is local and empty output stays fail-closed.
if [[ "$display_connected" != "true" ]]; then
    xrandr_status="$(remote "xrandr --query 2>/dev/null" || true)"
    if printf '%s\n' "$xrandr_status" | grep -Eq '^[^ ]+ connected( |$)'; then
        display_connected="true"
    fi
fi
if [[ "$display_connected" != "true" ]]; then
    record readiness BLOCKED "" "" "" "display_disconnected"
    write_result "BLOCKED" "display_disconnected"
    exit 3
fi
if ((READINESS_ONLY)); then
    write_result "READY" ""
    exit 0
fi

if [[ -z "$RECEIVER" || -z "$DISPLAY" ]]; then
    record readiness BLOCKED "" "" "" "receiver_or_display_binary_not_supplied"
    write_result "BLOCKED" "receiver_or_display_binary_not_supplied"
    echo "BLOCKED: --receiver and --display are required for the recovery run" >&2
    exit 3
fi

# ---- 3. stack startup + initial projection (BEFORE every scenario) ----
# The receiver and display are started and VALIDATED (spawned PIDs alive) and
# an initial projecting state is observed before any scenario runs - including
# --only runs: a scenario must disturb an already-projecting stack, never race
# the startup (item 4).
trap cleanup_target EXIT

RECEIVER_SHA256="$(target_sha256 "$RECEIVER")"
DISPLAY_SHA256="$(target_sha256 "$DISPLAY")"
if ! start_receiver; then
    record setup BLOCKED "" "" "" "receiver_start_failed"
    write_result "BLOCKED" "receiver_start_failed"
    exit 3
fi
if ! start_consumer; then
    record setup BLOCKED "" "" "" "display_start_failed"
    write_result "BLOCKED" "display_start_failed"
    exit 3
fi
if ! proc_alive "${RECEIVER_PID}"; then
    record setup BLOCKED "" "" "" "receiver_not_running"
    write_result "BLOCKED" "receiver_not_running"
    exit 3
fi
if ! proc_alive "${CONSUMER_PID}"; then
    record setup BLOCKED "" "" "" "display_not_running"
    write_result "BLOCKED" "display_not_running"
    exit 3
fi
if ! wait_projecting "${BUDGET_MS}"; then
    record setup FAILED "" "" "" "no_initial_projection"
    write_result "FAILED" "setup:no_initial_projection"
    exit 1
fi

# ---- 4. run the scenario matrix ----
for scenario in "${SCENARIOS[@]}"; do
    if scenario_selected "$scenario"; then
        run_scenario "$scenario"
    fi
done

# Defense in depth (gate N3): a verdict over zero recorded rows reads PASS.
# Parse-time validation above makes this unreachable, but if the selection
# logic ever drifts from the matrix list again the run must fail closed.
if [[ ! -s "${RESULTS_TSV}" ]]; then
    echo "refusing empty scenario selection: no scenario row recorded; accepted values: ${SCENARIOS[*]}" >&2
    exit 2
fi

# ---- 4. verdict: PASS only if every SELECTED scenario passed with evidence ----
# Log integrity (#90 review): a lost, unproven or late receiver record can only
# change a row it is evidence for. A confirmed failure stays FAILED; a row the
# loss could have decided is BLOCKED; nothing a loss could fake is PASS.
# The audit is not part of any scenario: run it outside the scenario deadline.
STIMULUS_NS="" DEADLINE_NS="" stop_receiver_for_audit
log_audit="$(STIMULUS_NS="" DEADLINE_NS="" receiver_log_audit)" || log_audit=""
[[ "$log_audit" == *"complete="* ]] || log_audit="complete=0 state_lost=1 media_lost=1 runtime_lost=1 late_delivery=1"
# A row is judged only by the logs its evidence came from (#90 review 4): the
# receiver generations live while it ran, plus the admission attempt when it
# used one. A generation missing from the audit is incomplete.
row_audit() { # name -> flags for that row's logs
    local line lo hi attempt g label gl complete=1 state=0 media=0 runtime=0 late=0
    line="$(grep "^$1|" "${RESULTS_DIR}/rowgens.tsv" 2>/dev/null | tail -n 1)" || line=""
    if [[ -z "$line" ]]; then
        printf '%s\n' "${log_audit%%$'\n'*}"
        return 0
    fi
    IFS='|' read -r _ lo hi attempt <<< "$line"
    local labels=()
    for (( g = lo; g <= hi; g++ )); do (( g > 0 )) && labels+=("gen$g"); done
    [[ "$attempt" == 1 ]] && labels+=(attempt)
    for label in "${labels[@]}"; do
        gl="$(grep "^gen=${label} " <<< "$log_audit")" || gl=""
        if [[ -z "$gl" ]]; then complete=0 state=1 media=1 runtime=1 late=1; continue; fi
        [[ " $gl " == *" complete=1 "* ]] || complete=0
        [[ " $gl " == *" state_lost=1 "* ]] && state=1
        [[ " $gl " == *" media_lost=1 "* ]] && media=1
        [[ " $gl " == *" runtime_lost=1 "* ]] && runtime=1
        [[ " $gl " == *" late_delivery=1 "* ]] && late=1
    done
    printf 'complete=%s state_lost=%s media_lost=%s runtime_lost=%s late_delivery=%s\n' \
        "$complete" "$state" "$media" "$runtime" "$late"
}
log_flag() { [[ " ${row_flags} " == *" $1=1 "* ]]; }
# The restarted session's active record was not seen: lost, or only late?
missing_active_taint() {
    if ! log_flag complete; then echo receiver_log_incomplete
    elif log_flag state_lost; then echo receiver_state_log_lost
    elif log_flag late_delivery; then echo receiver_log_late; fi
}
log_taint() { # status detail evidence -> prints the taint reason, or nothing
    local status="$1" detail="$2" evidence="${3:-}"
    if [[ "$status" == PASS ]]; then
        if ! log_flag complete; then echo receiver_log_incomplete
        elif log_flag state_lost; then echo receiver_state_log_lost; fi
        return 0
    fi
    [[ "$status" == FAILED ]] || return 0
    case "$detail" in
        no_active_event)
            missing_active_taint ;;
        dip_not_attributed_to_intended_device)
            if ! log_flag complete; then echo receiver_log_incomplete
            elif log_flag state_lost; then echo receiver_state_log_lost; fi ;;
        no_media_evidence_after_recovery)
            if ! log_flag complete; then echo receiver_log_incomplete
            elif log_flag media_lost || log_flag runtime_lost; then echo receiver_media_or_input_log_lost
            elif log_flag late_delivery; then echo receiver_log_late; fi ;;
        recovery_exceeded_budget)
            # Only a deadline decided by log-timed evidence can be an artifact
            # of late delivery; a D-Bus or process observation ("not_recovered",
            # a dip seen by PID) is a confirmed miss, and so is a rejection
            # whose content failed it (approved or other port, activation):
            # only the passing attributed rejection is timed by its log.
            case "$evidence" in
                session_active_not_observed) missing_active_taint ;;
                *pump*|*input*|*media*|attributed_rejection|attributed_rejection+approved_control|dip+*)
                    if log_flag late_delivery; then echo receiver_log_late; fi ;;
            esac ;;
    esac
    return 0
}
overall="PASS"
blocked_on=""
audited_tsv="${RESULTS_DIR}/audited.tsv"
: > "$audited_tsv"
while IFS='|' read -r name status recovery retries evidence detail frames_baseline elapsed; do
    [[ -n "${name}" ]] || continue
    if [[ "$status" == PASS ]] && ! python3 -c 'import sys; v=float(sys.argv[1]); sys.exit(not (0 <= v < int(sys.argv[2])))' "$recovery" "$(scenario_budget_ms "$name")"; then
        status=FAILED detail=timing_error_pass_invariant
    fi
    row_flags="$(row_audit "$name")"
    taint="$(log_taint "$status" "$detail" "$evidence")" || taint=""
    if [[ -n "$taint" ]]; then
        status=BLOCKED detail="${taint}:${detail}"
    fi
    printf '%s|%s|%s|%s|%s|%s|%s|%s\n' "$name" "$status" "$recovery" "$retries" "$evidence" "$detail" "$frames_baseline" "$elapsed" >> "$audited_tsv"
    case "${status}" in
        PASS|N/A) ;;
        BLOCKED) [[ "$overall" == FAILED ]] || overall="BLOCKED"; blocked_on="${blocked_on:+${blocked_on},}${name}:${detail}" ;;
        *) overall="FAILED"; blocked_on="${blocked_on:+${blocked_on},}${name}:${detail}" ;;
    esac
done < "${RESULTS_TSV}"
mv -f "$audited_tsv" "${RESULTS_TSV}"

write_result "$overall" "$blocked_on"
if [[ -n "${ONLY}" ]]; then
    echo "verdict: ${overall} SUBSET (only=${ONLY}) - NOT a full-matrix pass" >&2
else
    echo "verdict: ${overall} (full matrix)" >&2
fi
case "${overall}" in
    PASS) exit 0 ;;
    BLOCKED) exit 3 ;;
    *) exit 1 ;;
esac
