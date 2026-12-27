#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/wired_e2e/test_recovery_qa_gates.py <path-to-run-wired-recovery-qa.sh>
# noqa: SIZE_OK - one hermetic harness CLI regression suite; two-file task scope precludes extraction.
"""Script-level gate regressions for tools/wired-qa/run-wired-recovery-qa.sh.

A fake `ssh` shim is placed on PATH and scripted through environment variables so
the recovery harness's readiness + scenario + verdict logic runs hermetically (no
device). Each case asserts the exact JSON verdict and exit code:

  P2-C a DRM status of `disconnected` must fail display readiness; only an exact
       `connected` token passes.
  P2   every scenario needs OBSERVED evidence: a recovery without a state/flow
       dip is BLOCKED (never PASS), and an unknown phone without an observed
       rejection is BLOCKED (never PASS). The rejection is correlated with the
       attempt's own startup `connecting` pseudonym: both records carry the
       redacted port (id- + 16 hex, per-process salt), so only equality within
       one attempt proves attribution; a mismatching or missing pseudonym never
       passes.
  P2-G a GetState=projecting string with no media (painted frames / successful
       audio pump / "ok":"true" input) is NON-PASS, and each of the three
       media conjuncts is pinned independently (N1).
  P3   a --only subset run records `only` + `subset` and marks the verdict text;
       hostile HOST (leading dash) and PORT (quote break) are neutralized; the
       host is never written raw; the budget claim is labelled unmeasured.
  N3   an empty, unknown or malformed --only selection is a usage error naming
       the accepted values - never a vacuous PASS over zero scenarios.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

TIMEOUT_S = 90

FAKE_SSH = r"""#!/usr/bin/env bash
set -euo pipefail
trap 'rc=$?; printf "%s|%s\n" "$rc" "$cmd" >> "$FAKE_OUTCOMES"' EXIT
if [ -n "${FAKE_SSH_LOG:-}" ]; then
    printf '%s\n' "$*" >> "$FAKE_SSH_LOG"
fi
cmd="${@: -1}"
all_args="$*"
state="${FAKE_SSH_STATE}"
mkdir -p "$state"
stimulus=0
# The real receiver stamps every record with emit_ns (target CLOCK_MONOTONIC).
now_ns() { python3 -c 'import time; print(time.monotonic_ns())'; }
case "$cmd" in
    *'kill 4242'*|*'kill 4243'*|*unbind*|*'keyevent 26'*|*'am force-stop'*|*'--no-bus --duration-ms'*) stimulus=1 ;;
esac
if (( stimulus )) && [ ! -f "$state/stimulus" ]; then
    touch "$state/stimulus"
    if [ "${FAKE_REAL_LOG:-0}" = 1 ]; then
        printf '{"kind":"reconnect","phone_id":"id-approved","emit_ns":%s}\n' "$(now_ns)" >> "$state/receiver.log"
    fi
    [ -z "${FAKE_FIRST_DELAY:-}" ] || sleep "$FAKE_FIRST_DELAY"
fi
case "$cmd" in
    *'kill 4242'*|*'kill 4243'*) [ -z "${FAKE_CLEANUP_DELAY:-}" ] || sleep "$FAKE_CLEANUP_DELAY" ;;
esac
if [ -f "$state/stimulus" ]; then
    case "$cmd" in
        *busctl*) [ -z "${FAKE_POST_STATE_DELAY:-}" ] || sleep "$FAKE_POST_STATE_DELAY" ;;
        *'--no-bus --duration-ms'*) [ -z "${FAKE_ATTEMPT_DELAY:-}" ] || sleep "$FAKE_ATTEMPT_DELAY" ;;
        *'tail -c +1 /dev/shm/aa-wired-receiver-attempt.log'*) [ -z "${FAKE_ATTEMPT_LOG_DELAY:-}" ] || sleep "$FAKE_ATTEMPT_LOG_DELAY" ;;
        *'"event":"status"'*)
            if [ -f "$state/frames_n" ]; then
                [ -z "${FAKE_MEDIA_DELAY:-}" ] || sleep "$FAKE_MEDIA_DELAY"
            fi ;;
    esac
    [ -z "${FAKE_COMMAND_DELAY:-}" ] || sleep "$FAKE_COMMAND_DELAY"
fi
if [ -n "${FAKE_TERMINAL_MS:-}" ]; then
    case "$cmd" in
        *'"event":"input_forwarded","ok":"true"'*) printf '3' > "$state/terminal_countdown" ;;
        *'tail -c +1 /dev/shm/aa-wired-receiver-attempt.log'*) printf '2' > "$state/terminal_countdown" ;;
    esac
fi
case "$all_args" in
    *'DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus"'*|*'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus'*) ;;
    *) echo "fake-ssh: remote command missing target bus address: $all_args" >&2; exit 98 ;;
esac
case "$all_args" in
    *'DISPLAY=:1'*) ;;
    *) echo "fake-ssh: remote command missing DISPLAY=:1: $all_args" >&2; exit 98 ;;
esac
case "$cmd" in
    *'; true')
        [ "${FAKE_SSH_FAIL:-0}" = "1" ] && exit 255
        exit 0 ;;
esac
if [ "${FAKE_REAL_LOG:-0}" = 1 ]; then
    case "$cmd" in
        *nohup*aa-wired-receiver.log*)
            printf '%s\n' '{"event":"diag","phone_id":"id-approved"}' > "$state/receiver.log" ;;
        *'"event":"status"'*)
            if [ ! -f "$state/stimulus" ]; then
                t="$(now_ns)"
                printf '{"event":"media_timing","emit_ns":%s}\n{"event":"audio_chunks","emit_ns":%s}\n{"event":"input_forwarded","ok":"true","emit_ns":%s}\n' \
                    "$t" "$t" "$t" >> "$state/receiver.log"
            fi ;;
        *"key a press"*)
            t="$(now_ns)"
            # The first FAKE_REFUSED_INPUTS events reach a session that is not
            # active yet: refused, and gone.
            tries=$(( $(cat "$state/input_n" 2>/dev/null || echo 0) + 1 )); echo "$tries" > "$state/input_n"
            if [ "$tries" -le "${FAKE_REFUSED_INPUTS:-0}" ]; then
                printf '{"event":"input_forwarded","ok":"false","emit_ns":%s}\n' "$t" >> "$state/receiver.log"
                exit 0
            fi
            if [ "${FAKE_SINK_WRITE:-}" ]; then
                case "$FAKE_SINK_WRITE" in +*) FAKE_SINK_WRITE=$(( t + ${FAKE_SINK_WRITE#+} )) ;; esac
                printf '{"event":"audio_write_completed","presented_ns":%s,"emit_ns":%s}\n' "$FAKE_SINK_WRITE" "$t" >> "$state/receiver.log"
            fi
            if [ "${FAKE_FRESH_AUDIO:-1}" = 1 ]; then
                printf '{"event":"media_timing","emit_ns":%s}\n{"event":"audio_chunks","emit_ns":%s}\n' "$t" "$t" >> "$state/receiver.log"
            fi
            if [ "${FAKE_FRESH_INPUT:-1}" = 1 ]; then
                printf '{"event":"input_forwarded","ok":"true","emit_ns":%s}\n' "$t" >> "$state/receiver.log"
            fi
            if [ "${FAKE_STALE_RELEASE:-0}" = 1 ]; then
                # Pre-stimulus records that stdout backpressure released only
                # now, after the media boundary (#90 review 4 probe).
                printf '%s\n' '{"event":"media_timing","emit_ns":1}' '{"event":"audio_chunks","emit_ns":1}' \
                    '{"event":"input_forwarded","ok":"true","emit_ns":1}' >> "$state/receiver.log"
            fi ;;
    esac
    case "$cmd" in
        *'wc -c'*|*'tail -c +'*aa-wired-receiver.log*)
            if [[ "$cmd" == *'wc -c'* ]]; then
                phase=pre
                [ ! -f "$state/stimulus" ] || phase=post
                if [ "${FAKE_BOUNDARY_PHASE:-}" = "$phase" ]; then
                    [ -z "${FAKE_BOUNDARY_DELAY:-}" ] || sleep "$FAKE_BOUNDARY_DELAY"
                    printf '%s' "${FAKE_BOUNDARY_OUTPUT:-}"
                    exit "${FAKE_BOUNDARY_RC:-0}"
                fi
            fi
            bash -c "${cmd//\/dev\/shm\/aa-wired-receiver.log/$state/receiver.log}"
            exit $? ;;
    esac
fi
case "$cmd" in
    *'sha256sum -- '*) printf '%s' "$cmd" | sed 's/.*sha256sum -- //' | sha256sum; exit 0 ;;
    *runtime_log_dropped*)
        # The end-of-run log-integrity audit (#90 review 4): one section per
        # manifest label (gen1, gen2, ..., attempt) the harness asked for.
        # FAKE_LOG_AUDIT_<label> overrides one log; FAKE_LOG_AUDIT the rest.
        # The last line of a section's records is its terminal record unless
        # FAKE_LOG_LAST_<label> says otherwise; FAKE_LOG_MISSING names
        # labels reported missing.
        [ "${FAKE_LOG_AUDIT_RC:-0}" = 0 ] || exit "$FAKE_LOG_AUDIT_RC"
        clean='{"event":"log_complete","runtime_dropped":0,"state_overflow":0,"media_rate_limited":0,"media_backpressure":0,"shutdown_dropped":0,"max_delivery_lag_ms":1}'
        labels="$(printf '%s' "$cmd" | grep -oE '(gen[0-9]+|attempt):/dev/shm/' | cut -d: -f1 || true)"
        if [ -z "$labels" ]; then
            # A harness without a manifest (glob scan): one unframed section.
            printf '%s\n' '### /dev/shm/aa-wired-receiver.log' "${FAKE_LOG_AUDIT:-$clean}"
            [ -z "${FAKE_LOG_AUDIT_attempt:-}" ] ||
                printf '%s\n' '### /dev/shm/aa-wired-receiver-attempt.log' "$FAKE_LOG_AUDIT_attempt"
            echo '### end'
            exit 0
        fi
        for label in $labels; do
            echo "### $label"
            if [[ " ${FAKE_LOG_MISSING:-} " == *" $label "* ]]; then echo '### missing'; continue; fi
            override="FAKE_LOG_AUDIT_${label}"
            records="${!override:-${FAKE_LOG_AUDIT:-$clean}}"
            printf '%s\n' "$records"
            last="FAKE_LOG_LAST_${label}"
            echo '### last'
            printf '%s\n' "${!last:-$(printf '%s\n' "$records" | tail -n 1)}"
        done
        echo '### end'
        exit 0 ;;
    *mkdtemp*) printf '%s\n' "${FAKE_UNLISTED_DIR-/dev/shm/aa-unlisted-test1}"; exit "${FAKE_UNLISTED_RC:-0}" ;;
    *idVendor*|*idProduct*) if [ -n "${FAKE_STUCK_ACCESSORY:-}" ] && [ -f "$state/stimulus" ]; then echo 18d1:2d01; exit 0; fi
        printf '%s' "${FAKE_PHONE:-04e8:6860}"; exit 0 ;;
    *"/sys/class/drm"*) printf '%s\n' "${FAKE_DISPLAY:-connected}"; exit 0 ;;
    *70-android-auto-receiver.rules*) printf '%s' "${FAKE_POLICY:-installed}"; exit 0 ;;
    *'adb devices -l'*) printf '%s\n' "${FAKE_ADB_LONG:-FAKEAPPROVED device usb:1-2.1 product:fake model:FakeApproved device:fake transport_id:1
FAKEDEV2 device usb:1-2.3 product:fake model:FakeS9Edge device:fake transport_id:2}"; exit 0 ;;
    *'n++'*) printf '%s' "${FAKE_ADB_COUNT:-2}"; exit 0 ;;
    *'print $1'*) printf '%s\n' "${FAKE_ADB_LIST:-FAKEDEV1 FAKEDEV2}" | tr ' ' '\n'; exit 0 ;;
    *'adb shell'*) exit 0 ;;
    *'shell dumpsys window policy'*) printf '  screenState=SCREEN_STATE_%s\n' "${FAKE_SCREEN:-ON}"; exit 0 ;;
    *'shell input keyevent'*|*'shell input swipe'*|*'shell am force-stop'*) exit "${FAKE_ADB_STIMULUS_RC:-0}" ;;
    # Before the clock arm: this probe reads the target clock too.
    *'"event":"audio_write_completed"'*) [ "${FAKE_WRITE_COMPLETED:-0}" = "1" ] && exit 0 || exit 1 ;;
    *'wc -c'*)
        # The boundary with the target clock; a size-only probe gets the size.
        case "$cmd" in
            *monotonic_ns*) printf 'boundary %s %s' "${FAKE_BOUNDARY_NS:-1}" "${FAKE_LOG_SIZE:-0}" ;;
            *) printf '%s' "${FAKE_LOG_SIZE:-0}" ;;
        esac
        exit 0 ;;
    *'time.monotonic_ns()'*)
        # The target clock alone (a fresh log's boundary).
        if [ "${FAKE_REAL_LOG:-0}" = 1 ]; then bash -c "$cmd"; exit $?; fi
        printf '%s' "${FAKE_BOUNDARY_NS:-1}"; exit 0 ;;
    # Media-gate probes (N1): both probe commands contain their evidence token
    # AND `tail -c +`, so first-match case ordering decides which arm drives
    # them. The exact-shape arms MUST precede the raw-window tail arm (the
    # tail arm also serves dip_observed/rejection_observed window reads, which
    # carry no media tokens). The wrong-marker arms (audio_chunks / bare
    # input_forwarded) model the pre-P2-G defect shape: a gate that regressed
    # to presence greps lands there, so the per-conjunct pins can prove it.
    *'"event":"media_timing"'*'"event":"audio_chunks"'*)
        [ "${FAKE_MEDIA_TIMING:-0}" = "1" ] && [ "${FAKE_AUDIO_CHUNKS:-1}" = "1" ] && exit 0 || exit 1 ;;
    *'"event":"media_timing"'*) [ "${FAKE_MEDIA_TIMING:-0}" = "1" ] && exit 0 || exit 1 ;;
    *'"event":"input_forwarded","ok":"true"'*) [ "${FAKE_INPUT_OK:-0}" = "1" ] && exit 0 || exit 1 ;;
    *audio_chunks*) [ "${FAKE_AUDIO_CHUNKS:-1}" = "1" ] && exit 0 || exit 1 ;;
    *'input_forwarded'*) [ "${FAKE_INPUT_ANY:-0}" = "1" ] && exit 0 || exit 1 ;;
    *'tail -c +'*aa-wired-receiver-attempt.log*) printf '%s' "${FAKE_ATTEMPT_LOG:-}"; exit 0 ;;
    # The window's JSON records carry the receiver's emit_ns (after the
    # boundary unless FAKE_WINDOW_EMIT_NS says otherwise).
    *'tail -c +'*) printf '%s' "${FAKE_LOG_WINDOW:-}" |
        sed -E '/"emit_ns":/! s/\}$/,"emit_ns":'"${FAKE_WINDOW_EMIT_NS:-9}"'}/'; exit 0 ;;
    *aa-wired-receiver-attempt.log*) exit "${FAKE_ATTEMPT_RC:-3}" ;;
    *'retries'*)
        n="$(cat "${FAKE_SSH_STATE:-/tmp}/retries_n" 2>/dev/null || echo 0)"
        n=$((n+1)); mkdir -p "${FAKE_SSH_STATE:-/tmp}"; echo "$n" > "${FAKE_SSH_STATE:-/tmp}/retries_n"
        printf '%s' "$(( ${FAKE_RETRIES_BASE:-${FAKE_RETRIES:-1}} + ${FAKE_RETRIES_STEP:-0} * (n-1) ))"
        exit 0 ;;
    *busctl*)
        [ -n "${FAKE_STATE_DELAY:-}" ] && sleep "${FAKE_STATE_DELAY}"
        if [ -n "${FAKE_CONTROL_FAILS:-}" ] && [ -f "$state/stimulus" ]; then echo 'string "stopped"'; exit 0; fi
        if [ -f "$state/stimulus" ] && [ ! -f "$state/recv" ]; then echo 'string "stopped"'; else printf '%s' "${FAKE_STATE:-string \"projecting\"}"; fi
        exit 0 ;;
    # pgrep -f REAL matching semantics: the remote command line contains the
    # pattern (the harness quotes it into the ssh command), so pgrep -f matches
    # its own wrapper shell and ALWAYS reports alive. Death verification that
    # trusts pgrep -f is wrong by construction - the regression model below.
    *pgrep*) echo alive; exit 0 ;;
    *pkill*) exit 0 ;;
    # Stop and wait in one command: the TERM comes first.
    *'kill 4242 '*'kill -0 4242'*) [ "${FAKE_RECV_ALIVE:-0}" = "1" ] || rm -f "${FAKE_SSH_STATE:-/tmp}/recv"; exit 0 ;;
    *'kill -0 4242'*) [ "${FAKE_PROC_ALIVE:-1}" = "0" ] && { echo gone; exit 0; }; [ -f "${FAKE_SSH_STATE:-/tmp}/recv" ] && echo alive || echo gone; exit 0 ;;
    *'kill -0 4243'*) [ "${FAKE_PROC_ALIVE:-1}" = "0" ] && { echo gone; exit 0; }; [ -f "${FAKE_SSH_STATE:-/tmp}/disp" ] && echo alive || echo gone; exit 0 ;;
    *'kill -0'*) [ "${FAKE_PROC_ALIVE:-1}" = "1" ] && echo alive || echo gone; exit 0 ;;
    *'kill 4242'*) [ "${FAKE_RECV_ALIVE:-0}" = "1" ] || rm -f "${FAKE_SSH_STATE:-/tmp}/recv"; exit 0 ;;
    *'kill 4243'*) [ "${FAKE_DISP_ALIVE:-0}" = "1" ] || rm -f "${FAKE_SSH_STATE:-/tmp}/disp"; exit 0 ;;
    *nohup*--test-only-autostart*)
        case "$cmd" in
            *--test-only-control-stdin*)
                mkdir -p "${FAKE_SSH_STATE:-/tmp}"; touch "${FAKE_SSH_STATE:-/tmp}/disp"
                # A new display process owns a fresh painted-frame counter.
                rm -f "$state/frames_n"
                echo 4243; exit 0 ;;
            *) echo "fake-ssh: display started without --test-only-control-stdin" >&2; exit 97 ;;
        esac ;;
    *nohup*)
        mkdir -p "${FAKE_SSH_STATE:-/tmp}"; touch "${FAKE_SSH_STATE:-/tmp}/recv"
        echo 4242; exit 0 ;;
    *'"event":"status"'*)
        probe="$(cat "$state/status_n" 2>/dev/null || echo 0)"
        probe=$((probe+1)); printf '%s' "$probe" > "$state/status_n"
        if [ "$probe" = "${FAKE_BASELINE_PROBE:-1}" ] && [ "${FAKE_BASELINE_STATUS+x}" = x ]; then
            printf '%s' "$FAKE_BASELINE_STATUS"
            exit "${FAKE_BASELINE_RC:-0}"
        fi
        # A busy display: no answer yet, and its last line is still the old one.
        if [ "$probe" -gt 1 ] && [ "$probe" -le "${FAKE_BUSY_UNTIL:-0}" ]; then
            case "$cmd" in *'"request":"'*) exit 1 ;; *) printf '%s' "$FAKE_BASELINE_STATUS"; exit 0 ;; esac
        fi
        if [ "$probe" -gt "${FAKE_POST_AFTER:-1}" ] && [ "${FAKE_POST_STATUS+x}" = x ]; then
            printf '%s' "$FAKE_POST_STATUS"; exit "${FAKE_POST_RC:-0}"
        fi
        if [ -n "${FAKE_DISPLAY_STATUS:-}" ]; then printf '%s\n' "$FAKE_DISPLAY_STATUS" >> "$state/frames_trace"; printf '%s' "${FAKE_DISPLAY_STATUS}"; exit 0; fi
        n="$(cat "${FAKE_SSH_STATE:-/tmp}/frames_n" 2>/dev/null || echo 0)"
        n=$((n+1)); mkdir -p "${FAKE_SSH_STATE:-/tmp}"; echo "$n" > "${FAKE_SSH_STATE:-/tmp}/frames_n"
        value="{\"event\":\"status\",\"frames_painted\":$(( ${FAKE_FRAMES_BASE:-3} + ${FAKE_FRAMES_STEP:-2} * (n-1) )),\"render_ok\":true}"
        printf '%s\n' "$value" >> "$state/frames_trace"
        printf '%s' "$value"
        exit 0 ;;
    *'"event":"active"'*)
        # The first FAKE_ACTIVE_LATE lookups come before the record is written.
        n=$(( $(cat "$state/active_n" 2>/dev/null || echo 0) + 1 )); echo "$n" > "$state/active_n"
        [ "${FAKE_ACTIVE:-1}" = "1" ] && [ "$n" -gt "${FAKE_ACTIVE_LATE:-0}" ] && exit 0 || exit 1 ;;
    *unbind*) exit "${FAKE_UNBIND_RC:-0}" ;;
    *bind*) exit "${FAKE_BIND_RC:-0}" ;;
    *'printf'*) exit 0 ;;
    *) exit 0 ;;
esac
"""

# Injected host clock (issue #147). The harness reads its monotonic clock only
# through `python3 -c 'import time; print(time.monotonic_ns())'` and waits only
# through `sleep`, so these PATH shims make every deadline a function of the
# scripted sleeps alone: process start-up cost on a slow or loaded runner can no
# longer consume an evidence window. They are bash, not Python, because the
# harness reads the clock hundreds of times per run and a Python start-up per
# read dominated the suite's runtime on the Jetson. Every other python3 call is
# handed to the real interpreter unchanged.
CLOCK_SHIM = r"""#!/usr/bin/env bash
if [ "$#" != 2 ] || [ "$1" != -c ] || [ "$2" != 'import time; print(time.monotonic_ns())' ]; then
    exec "$REAL_PYTHON" "$@"
fi
state="$FAKE_SSH_STATE"
mkdir -p "$state"
now=1000000000
[ ! -f "$state/clock" ] || now="$(< "$state/clock")"
if [ -f "$state/terminal_countdown" ]; then
    count=$(( $(< "$state/terminal_countdown") - 1 ))
    printf '%s' "$count" > "$state/terminal_countdown"
    if (( count <= 0 )); then
        now=$(( 1000000000 + FAKE_TERMINAL_MS * 1000000 ))
        rm -f "$state/terminal_countdown"
    fi
fi
printf '%s' "$now" > "$state/clock"
printf '%s\n' "$now"
"""

SLEEP_SHIM = r"""#!/usr/bin/env bash
set -eu
[[ "$1" =~ ^([0-9]+)(\.([0-9]{0,9}))?$ ]] || { echo "fake sleep: unsupported duration: $1" >&2; exit 2; }
whole="${BASH_REMATCH[1]}" frac="${BASH_REMATCH[3]}000000000"
state="$FAKE_SSH_STATE"
now=1000000000
[ ! -f "$state/clock" ] || now="$(< "$state/clock")"
if [ "${FAKE_FREEZE_SLEEP:-}" != 1 ]; then
    now=$(( now + 10#$whole * 1000000000 + 10#${frac:0:9} ))
fi
printf '%s' "$now" > "$state/clock"
"""


DEFAULT_SCRIPT = Path(__file__).resolve().parents[2] / "tools/wired-qa/run-wired-recovery-qa.sh"


class RecoveryQaGates(unittest.TestCase):
    script = Path(os.environ.get("AA_WIRED_RECOVERY_QA_SCRIPT") or DEFAULT_SCRIPT)
    # These take their baseline again after the disturbance: the fake display has
    # painted 2 more frames by then.
    rebaselined = ("receiver_restart", "usb_unplug_replug", "phone_lock_unlock", "phone_aa_restart")
    recovery_scenarios = ("receiver_restart", "consumer_restart", "usb_unplug_replug",
                          "phone_lock_unlock", "phone_aa_restart", "unknown_phone")
    # run-wired-receiver logs identifier/port values through the repository
    # redactor: "id-" + 16 hex, salted per process. One attempt's startup and
    # refusal records share the salt, so the harness correlates them by equality
    # and can never compare against a raw USB port.
    PSEUDONYM = "id-0123456789abcdef"
    OTHER_PSEUDONYM = "id-fedcba9876543210"

    def attempt_log(self, port: str | None = None, startup: str | None = None,
                    phone_id: str = "id-second") -> str:
        """One admission attempt's log: the startup `connecting` record, then the
        refusal. `startup=None` uses the refusal's own pseudonym (the passing
        shape); a different value models a refusal naming another port."""
        refusal_port = self.PSEUDONYM if port is None else port
        startup_port = refusal_port if startup is None else startup
        lines = [f'{{"event":"connecting","port":"{startup_port}"}}']
        lines.append('{"event":"err","detail":"link","code":"transport_unauthorized_peer",'
                     f'"phone_id":"{phone_id}","port":"{refusal_port}"}}')
        return "\n".join(lines)

    def refusal(self, port: str | None = None, phone_id: str = "id-second") -> str:
        """The refusal record alone (for windows that model no startup record)."""
        return ('{"event":"err","detail":"link","code":"transport_unauthorized_peer",'
                f'"phone_id":"{phone_id}","port":"{self.PSEUDONYM if port is None else port}"}}')

    def passing_env(self) -> dict[str, str]:
        return {
            "FAKE_FRAMES_BASE": "5", "FAKE_FRAMES_STEP": "2",
            "FAKE_MEDIA_TIMING": "1", "FAKE_INPUT_OK": "1",
            "FAKE_LOG_WINDOW": ('{"event":"diag","phone_id":"id-approved"}\n'
                                '{"kind":"reconnect","phone_id":"id-approved"}'),
            "FAKE_ATTEMPT_LOG": self.attempt_log(),
        }

    def assert_budget_failure(self, code: int, doc: dict) -> None:
        self.assertNotEqual(code, 0, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["scenarios"][0]["status"], "FAILED")
        self.assertEqual(doc["scenarios"][0]["detail"], "recovery_exceeded_budget")

    @staticmethod
    def limit_ms(scenario: str) -> int:
        """5 s, or 10 s for the restarts (owner decision, 2026-12-25)."""
        return 10000 if scenario in ("receiver_restart", "consumer_restart", "phone_aa_restart") else 5000

    def test_restart_budget_cannot_be_enlarged(self) -> None:
        for budget in ("x", "0", "10001", "18446744073709551617", "1;reboot"):
            with self.subTest(budget=budget):
                code, doc = self.run_qa(["--readiness-only"], RESTART_BUDGET_MS=budget)
                self.assertEqual((code, doc), (2, {}), self.last_stderr)

    def test_contract_budget_cannot_be_enlarged(self):
        for budget in ("0", "5001", "8000", "18446744073709551617"):
            for cli in (False, True):
                with self.subTest(budget=budget, cli=cli):
                    args = ["--readiness-only"] + (["--budget-ms", budget] if cli else [])
                    code, doc = self.run_qa(args, **({} if cli else {"BUDGET_MS": budget}))
                    self.assertEqual(code, 2, self.last_stderr)
                    self.assertEqual(doc, {})

    def test_baseline_media_cannot_satisfy_post_disturbance_gates(self) -> None:
        for scenario in self.recovery_scenarios[1:-1]:
            for missing in ("AUDIO", "INPUT"):
                with self.subTest(scenario=scenario, missing=missing):
                    # Given: real log reads see baseline media, but one fresh path is silent.
                    env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                                f"FAKE_FRESH_{missing}": "0"}
                    # When: the other media paths recover after the disturbance.
                    code, doc = self.run_qa(["--only", scenario], **env)
                    # Then: stale media cannot authorize a recovery PASS.
                    self.assertEqual(code, 1, doc)
                    self.assertEqual(doc["scenarios"][0]["detail"], "no_media_evidence_after_recovery")
                    self.assertGreater(max(self.last_frames), 5)

    def test_real_log_fresh_media_passes_all_recoveries(self) -> None:
        for scenario in self.recovery_scenarios[:-1]:
            with self.subTest(scenario=scenario):
                # Given: baseline records plus genuine fresh audio and input.
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1"}
                # When: run the unmodified production probes against the fixture log.
                code, doc = self.run_qa(["--only", scenario], **env)
                # Then: valid recovery retains its baseline and bounded terminal receipt.
                self.assertEqual(code, 0, doc)
                self.assertEqual(doc["scenarios"][0]["frames_painted_baseline"],
                                 7 if scenario in self.rebaselined else 5)
                self.assertLess(doc["scenarios"][0]["recovery_ms"], 5000)

    def test_restart_waits_briefly_for_the_active_record(self) -> None:
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1"}
        code, doc = self.run_qa(["--only", "receiver_restart"], **env, FAKE_ACTIVE_LATE="3")
        self.assertEqual(code, 0, doc)
        # A record that never comes still fails.
        code, doc = self.run_qa(["--only", "receiver_restart"], **env, FAKE_ACTIVE="0")
        self.assertEqual((code, doc["scenarios"][0]["detail"]), (1, "no_active_event"), doc)

    def test_missing_active_record_is_blocked_when_the_log_could_have_hidden_it(self) -> None:
        # 1 s leaves the lookup cut short by the scenario deadline, not by its own 2 s.
        for budget, detail in (("10000", "no_active_event"), ("1000", "recovery_exceeded_budget")):
            env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1", "FAKE_ACTIVE": "0",
                                        "RESTART_BUDGET_MS": budget}
            for audit, taint in (({}, ""), ({"max_delivery_lag_ms": 900}, "receiver_log_late"),
                                 ({"runtime_dropped": 1, "state_overflow": 1}, "receiver_state_log_lost")):
                with self.subTest(budget=budget, audit=audit):
                    code, doc = self.run_qa(["--only", "receiver_restart"], **env,
                                            FAKE_LOG_AUDIT_gen2=self.audit(**audit))
                    row = doc["scenarios"][0]
                    self.assertEqual((code, row["status"]), (3, "BLOCKED") if taint else (1, "FAILED"), doc)
                    self.assertTrue(row["detail"].startswith(taint or detail), doc)
                    self.assertIn(detail, row["detail"])

    CLEAN = ('{"event":"log_complete","runtime_dropped":0,"state_overflow":0,'
             '"media_rate_limited":0,"media_backpressure":0,"shutdown_dropped":0,'
             '"max_delivery_lag_ms":1}')

    def audit(self, **counts: int) -> str:
        record = json.loads(self.CLEAN)
        record.update(counts)
        return json.dumps(record, separators=(",", ":"))

    def test_lost_receiver_state_records_block_a_passing_recovery(self) -> None:
        # Given: a recovery that passes on its evidence, but the receiver's log
        # reports lost state records (#90 review: reconnect / err / idr).
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                    "FAKE_LOG_AUDIT": self.audit(runtime_dropped=1, state_overflow=1)}
        code, doc = self.run_qa(["--only", self.recovery_scenarios[0]], **env)
        # Then: the row and the run are BLOCKED (exit 3), never PASS.
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertTrue(doc["scenarios"][0]["detail"].startswith("receiver_state_log_lost"), doc)

    def test_receiver_log_without_completion_proof_never_passes(self) -> None:
        for env_extra in ({"FAKE_LOG_AUDIT": '{"event":"active"}'}, {"FAKE_LOG_AUDIT_RC": "1"}):
            with self.subTest(**env_extra):
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1"} | env_extra
                code, doc = self.run_qa(["--only", self.recovery_scenarios[0]], **env)
                self.assertEqual(code, 3, doc)
                self.assertTrue(doc["scenarios"][0]["detail"].startswith("receiver_log_incomplete"), doc)

    def test_lost_evidence_in_an_earlier_generation_still_blocks(self) -> None:
        # Given: the first receiver generation lost state records and the
        # restarted one is clean; the audit reads both.
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                    "FAKE_LOG_AUDIT_gen1": self.audit(runtime_dropped=1, state_overflow=1)}
        code, doc = self.run_qa(["--only", "usb_unplug_replug,receiver_restart"], **env)
        rows = {row["name"]: row for row in doc["scenarios"]}
        # Then: the row that ran on the first generation is BLOCKED...
        self.assertEqual(code, 3, doc)
        self.assertTrue(rows["usb_unplug_replug"]["detail"].startswith("receiver_state_log_lost"), doc)
        # ...and the restart row, whose log evidence all came from the
        # restarted generation (the dip is seen by PID), stands (#90 review 5).
        self.assertEqual(rows["receiver_restart"]["status"], "PASS", doc)

    # #90 review 5 P2: the unknown-phone row reads only its own admission
    # attempt's log; loss in the live receiver's log cannot taint it.
    def test_unknown_phone_is_judged_by_its_attempt_log_only(self) -> None:
        env = self.passing_env() | {"FAKE_ADB_COUNT": "2",
                                    "FAKE_LOG_AUDIT": self.audit(runtime_dropped=1, state_overflow=1,
                                                                 max_delivery_lag_ms=900),
                                    "FAKE_LOG_AUDIT_attempt": self.CLEAN}
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["scenarios"][0]["status"], "PASS", doc)
        # And: loss in the attempt's own log still blocks its PASS.
        env["FAKE_LOG_AUDIT_attempt"] = self.audit(runtime_dropped=1, state_overflow=1)
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 3, doc)
        self.assertTrue(doc["scenarios"][0]["detail"].startswith("receiver_state_log_lost"), doc)

    # #90 review 5 P2: a rejection whose content failed the row (here the
    # refusal names a port other than this attempt's own startup pseudonym) is
    # confirmed even when the row also ran past its deadline and the attempt's
    # log was delivered late.
    def test_confirmed_rejection_failure_past_the_deadline_survives_log_lag(self) -> None:
        wrong_port = self.attempt_log(startup=self.OTHER_PSEUDONYM)
        # The attempt's log is read in time; the clock then passes the deadline
        # before the row is recorded.
        env = self.passing_env() | {"FAKE_ADB_COUNT": "2", "FAKE_TERMINAL_MS": "6000",
                                    "FAKE_ATTEMPT_LOG": wrong_port,
                                    "FAKE_LOG_AUDIT": self.audit(max_delivery_lag_ms=900)}
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["scenarios"][0]["status"], "FAILED", doc)
        self.assertEqual(doc["scenarios"][0]["evidence"], "rejection+other_port", doc)
        self.assertEqual(doc["scenarios"][0]["detail"], "recovery_exceeded_budget", doc)
        # While a passing rejection that arrived past the deadline is timed by
        # the late log, so it is inconclusive rather than a confirmed miss.
        env["FAKE_ATTEMPT_LOG"] = self.passing_env()["FAKE_ATTEMPT_LOG"]
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["scenarios"][0]["detail"], "receiver_log_late:recovery_exceeded_budget", doc)

    def test_receiver_restart_archives_the_previous_generation(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1", "FAKE_SSH_LOG": str(log)}
            self.run_qa(["--only", "receiver_restart"], **env)
            logged = log.read_text(encoding="utf-8")
        moves = re.findall(r"mv -f /dev/shm/aa-wired-receiver\.log (/dev/shm/aa-wired-receiver\.[0-9]+-[0-9]+-[0-9]+\.gen1\.log)",
                           logged)
        self.assertEqual(len(moves), 1, logged)
        audit = [line for line in logged.splitlines() if "runtime_log_dropped" in line]
        # The audit names every generation by number, from the manifest.
        self.assertTrue(audit and f"gen1:{moves[0]}" in audit[-1] and
                        "gen2:/dev/shm/aa-wired-receiver.log" in audit[-1], audit)
        self.assertNotIn("gen*", audit[-1])

    # #90 review 4 P1: a receiver generation missing from the audit (a failed
    # archive rename, a deleted log) is incomplete, never silently skipped.
    def test_missing_receiver_generation_blocks(self) -> None:
        # A missing generation blocks every row that used it: the first row
        # ran on gen1, and the restart row reads only the restarted gen2
        # (#90 review 5 scoping).
        for missing, row in (("gen1", "usb_unplug_replug"), ("gen2", "receiver_restart")):
            with self.subTest(missing=missing):
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                            "FAKE_LOG_MISSING": missing}
                code, doc = self.run_qa(["--only", "usb_unplug_replug,receiver_restart"], **env)
                rows = {r["name"]: r for r in doc["scenarios"]}
                self.assertEqual(code, 3, doc)
                self.assertTrue(rows[row]["detail"].startswith("receiver_log_incomplete"), doc)

    # #90 review 4 P1: log_complete proves a log complete only as its single
    # terminal record.
    def test_completion_record_must_be_terminal(self) -> None:
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                    "FAKE_LOG_LAST_gen1": '{"event":"audio_chunks"}'}
        code, doc = self.run_qa(["--only", self.recovery_scenarios[1]], **env)
        self.assertEqual(code, 3, doc)
        self.assertTrue(doc["scenarios"][0]["detail"].startswith("receiver_log_incomplete"), doc)

    # #90 review 4 P1 probe: with clean counters, three stale records (emitted
    # before the stimulus) that stdout released only after the media boundary
    # must never authorize a recovery PASS.
    def test_stale_records_released_after_the_boundary_never_pass(self) -> None:
        for scenario in self.recovery_scenarios[:-1]:
            with self.subTest(scenario=scenario):
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                            "FAKE_FRESH_AUDIO": "0", "FAKE_FRESH_INPUT": "0",
                                            "FAKE_STALE_RELEASE": "1"}
                code, doc = self.run_qa(["--only", scenario], **env)
                self.assertNotEqual(doc["scenarios"][0]["status"], "PASS", doc)
                self.assertEqual(doc["scenarios"][0]["detail"], "no_media_evidence_after_recovery", doc)

    # #90 review 4 P2: lag in a log a row never used cannot turn that row's
    # confirmed deadline failure into BLOCKED.
    def test_lag_in_another_generation_keeps_a_confirmed_budget_miss(self) -> None:
        miss = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_MEDIA_DELAY": "10.1",
                                     "EVIDENCE_WAIT_MS": "12000"}
        # The lag is only in the separate admission attempt's log, which the
        # consumer_restart row never read.
        code, doc = self.run_qa(["--only", "consumer_restart,unknown_phone"], **miss,
                                FAKE_ADB_COUNT="2",
                                FAKE_LOG_AUDIT_attempt=self.audit(max_delivery_lag_ms=900))
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["consumer_restart"]["status"], "FAILED", doc)
        self.assertEqual(rows["consumer_restart"]["detail"], "recovery_exceeded_budget", doc)

    # #90 review 4 P2: a deadline decided by a D-Bus observation (the session
    # never returned to projecting) is a confirmed miss; log lag cannot excuse it.
    def test_dbus_observed_deadline_miss_survives_log_lag(self) -> None:
        code, doc = self.run_qa(["--only", "consumer_restart"], FAKE_POST_STATE_DELAY="11",
                                FAKE_FRAMES_BASE="5", FAKE_FRAMES_STEP="2",
                                FAKE_LOG_AUDIT=self.audit(max_delivery_lag_ms=900))
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["scenarios"][0]["status"], "FAILED", doc)
        self.assertEqual(doc["scenarios"][0]["evidence"], "not_recovered", doc)

    def test_droppable_runtime_loss_blocks_a_failure_but_keeps_a_pass(self) -> None:
        drops = self.audit(runtime_dropped=3)
        scenario = self.recovery_scenarios[1]
        # Given: input evidence could have been dropped; a FAILED is not evidenced.
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                    "FAKE_FRESH_INPUT": "0", "FAKE_LOG_AUDIT": drops}
        code, doc = self.run_qa(["--only", scenario], **env)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["scenarios"][0]["detail"],
                         "receiver_media_or_input_log_lost:no_media_evidence_after_recovery")
        # And: a PASS rests on positive evidence and stands.
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1", "FAKE_LOG_AUDIT": drops}
        code, doc = self.run_qa(["--only", scenario], **env)
        self.assertEqual(code, 0, doc)

    def test_confirmed_failure_is_not_downgraded_by_unrelated_loss(self) -> None:
        # Given: an unknown phone that reached active (directly observed) and an
        # unrelated dropped runtime record plus lost state records elsewhere.
        window = self.attempt_log() + '\n{"event":"active","startup_ms":100}'
        code, doc = self.run_qa(["--only", "unknown_phone"], FAKE_ADB_COUNT="2",
                                FAKE_LOG_WINDOW=self.refusal(), FAKE_ATTEMPT_LOG=window,
                                FAKE_LOG_AUDIT=self.audit(runtime_dropped=4, state_overflow=2))
        # Then: the confirmed FAILED survives, exit 1.
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["scenarios"][0]["detail"], "unknown_device_reached_active")

    def test_late_delivery_makes_a_budget_miss_inconclusive(self) -> None:
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                                    "FAKE_LOG_AUDIT": self.audit(max_delivery_lag_ms=900)}
        code, doc = self.run_qa(["--only", self.recovery_scenarios[0]], **env)
        # A prompt PASS is unaffected by lag (delay only slows observation).
        self.assertEqual(code, 0, doc)
        # A budget miss measured from log arrival is inconclusive when the
        # receiver's log was delivered late (its evidence may have been on time)...
        # (#90 review 4: a miss decided by the log-timed media evidence; a
        # D-Bus-observed miss is confirmed, see the test below.)
        miss = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_MEDIA_DELAY": "10.1",
                                     "EVIDENCE_WAIT_MS": "12000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **miss,
                                FAKE_LOG_AUDIT=self.audit(max_delivery_lag_ms=900))
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["scenarios"][0]["detail"], "receiver_log_late:recovery_exceeded_budget")
        # ...and stays a confirmed FAILED when delivery was prompt.
        code, doc = self.run_qa(["--only", "consumer_restart"], **miss)
        self.assertEqual(code, 1, doc)

    def test_required_log_boundaries_fail_closed(self) -> None:
        cases = (("", "1"), ("0", "1"), ("", "0"), ("size=123", "0"),
                 ("12\n34", "0"), ("-1", "0"), ("1.5", "0"),
                 ("9223372036854775808", "0"))
        for scenario in self.recovery_scenarios[1:-1]:
            phases = ("post",) if scenario == "consumer_restart" else ("pre", "post")
            for phase in phases:
                for output, rc in cases:
                    with self.subTest(scenario=scenario, phase=phase, output=output, rc=rc):
                        # Given: good media, but a required offset cannot be observed.
                        env = self.passing_env() | {
                            "FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1",
                            "FAKE_BOUNDARY_PHASE": phase, "FAKE_BOUNDARY_OUTPUT": output,
                            "FAKE_BOUNDARY_RC": rc}
                        # When: the CLI reaches that pre/post-disturbance boundary.
                        code, doc = self.run_qa(["--only", scenario], **env)
                        # Then: one failed receipt and cleanup, not an invented zero.
                        self.assertEqual(code, 1, doc)
                        self.assertEqual(len(doc["scenarios"]), 1)
                        row = doc["scenarios"][0]
                        prefix = "media" if phase == "post" else "dip"
                        self.assertEqual(row["detail"], f"{prefix}_boundary_unavailable")
                        self.assertIsNone(row["recovery_ms"])
                        self.assertEqual(row["frames_painted_baseline"], 5 if phase == "post" else None)
                        self.assertIn("kill 4242", self.last_calls)
                        self.assertIn("kill 4243", self.last_calls)

    def test_observed_zero_log_boundaries_allow_fresh_media(self) -> None:
        for scenario in self.recovery_scenarios[1:-1]:
            with self.subTest(scenario=scenario):
                # Given: a successful wc reports a valid, whitespace-padded zero.
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_LOG_SIZE": "  0\n"}
                # When: later audio and input succeed after that observed boundary.
                code, doc = self.run_qa(["--only", scenario], **env)
                # Then: zero is valid only as a successful observation.
                self.assertEqual(code, 0, doc)
                self.assertIn("wc -c", self.last_calls)
                self.assertEqual(doc["scenarios"][0]["status"], "PASS")

    def test_media_boundary_probe_cannot_extend_deadline(self) -> None:
        for scenario in self.recovery_scenarios[1:-1]:
            with self.subTest(scenario=scenario):
                # Given: a valid boundary result arrives too late.
                env = self.passing_env() | {
                    "FAKE_CLOCK": "1", "FAKE_REAL_LOG": "1", "FAKE_BOUNDARY_PHASE": "post",
                    "FAKE_BOUNDARY_OUTPUT": "0", "FAKE_BOUNDARY_DELAY": str(self.limit_ms(scenario) // 1000)}
                # When: the real bounded remote wrapper observes completion.
                code, doc = self.run_qa(["--only", scenario], **env)
                # Then: no new probe budget or recovery receipt can authorize PASS.
                self.assert_budget_failure(code, doc)
                self.assertIsNone(doc["scenarios"][0]["recovery_ms"])

    def test_terminal_boundary_all_scenarios(self):
        for scenario in self.recovery_scenarios:
            limit = self.limit_ms(scenario)
            for boundary in (limit - 1, limit, limit + 1):
                with self.subTest(scenario=scenario, boundary=boundary):
                    env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_FREEZE_SLEEP": "1",
                                                "FAKE_TERMINAL_MS": str(boundary)}
                    code, doc = self.run_qa(["--only", scenario], **env)
                    row = doc["scenarios"][0]
                    self.assertEqual(row["recovery_ms"], boundary, doc)
                    if boundary < limit:
                        self.assertEqual(code, 0, doc)
                        self.assertEqual(row["status"], "PASS")
                    else:
                        self.assert_budget_failure(code, doc)

    def test_first_stimulus_origin_all_scenarios(self):
        stimulus_tokens = ("kill 4242", "kill 4243", "drivers/usb/unbind",
                           "keyevent 26", "am force-stop", "--no-bus --duration-ms")
        for scenario, token in zip(self.recovery_scenarios, stimulus_tokens, strict=True):
            with self.subTest(scenario=scenario):
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_FIRST_DELAY": str(self.limit_ms(scenario) // 1000)}
                code, doc = self.run_qa(["--only", scenario], **env)
                self.assertIn(token, self.last_calls)
                self.assert_budget_failure(code, doc)
                self.assertIsNone(doc["scenarios"][0]["recovery_ms"])
                self.assertGreaterEqual(doc["scenarios"][0]["elapsed_ms"], self.limit_ms(scenario))
                if scenario == "usb_unplug_replug":
                    self.assertIn("drivers/usb/bind", self.last_calls)

    # The two real-late reproductions keep the host clock on purpose: they prove
    # the coreutils `timeout` wrapper really kills a probe that overruns the
    # budget. Their verdict is a FAILURE either way, so runner speed cannot
    # turn them green.
    def test_real_late_media_reproduction(self):
        env = self.passing_env() | {"FAKE_MEDIA_DELAY": "5.2", "FAKE_CLOCK": "0", "RESTART_BUDGET_MS": "5000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assert_budget_failure(code, doc)
        self.assertIsNone(doc["scenarios"][0]["recovery_ms"])

    def test_real_late_admission_reproduction(self):
        env = self.passing_env() | {"FAKE_ATTEMPT_DELAY": "5.2", "FAKE_CLOCK": "0"}
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assert_budget_failure(code, doc)
        self.assertIsNone(doc["scenarios"][0]["recovery_ms"])

    def test_late_rejection_log_retrieval(self):
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_ATTEMPT_LOG_DELAY": "5"}
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertTrue(any(line.startswith("3|") and "--no-bus" in line for line in self.last_outcomes))
        self.assertIn("tail -c +1 /dev/shm/aa-wired-receiver-attempt.log", self.last_calls)
        self.assert_budget_failure(code, doc)

    def test_cumulative_probe_time(self):
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_COMMAND_DELAY": "1.6",
                                    "EVIDENCE_WAIT_MS": "12000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assert_budget_failure(code, doc)
        self.assertGreater(len(self.last_outcomes), 5)
        self.assertIsNone(doc["scenarios"][0]["recovery_ms"])

    def test_oversized_evidence_window_cannot_extend_deadline(self):
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_MEDIA_DELAY": "10.1",
                                    "EVIDENCE_WAIT_MS": "12000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assert_budget_failure(code, doc)

    def test_finalizer_rejects_invalid_timing(self):
        cases = {
            "missing_terminal": ":",
            "unarmed": 'STIMULUS_NS=""; TERMINAL_NS=1000000100; TERMINAL_SCENARIO=consumer_restart',
            "wrong_scenario": 'TERMINAL_NS=1000000100; TERMINAL_SCENARIO=unknown_phone',
            "invalid_order": 'TERMINAL_NS=999999999; TERMINAL_SCENARIO=consumer_restart',
            "malformed_terminal": 'TERMINAL_NS=broken; TERMINAL_SCENARIO=consumer_restart',
            "malformed_origin": 'STIMULUS_NS=broken',
            "malformed_deadline": 'DEADLINE_NS=broken',
            "extended_deadline": 'DEADLINE_NS=14000000000',
            "clock_failure": 'monotonic_ns() { return 1; }',
        }
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, mutation in cases.items():
                with self.subTest(case=name):
                    command = ('set -euo pipefail; set --; source "$SCRIPT"; '
                               'RESULTS_TSV="$PRIVATE_RESULTS"; TIMING_FAULT="$PRIVATE_FAULT"; '
                               'reset_scenario consumer_restart; STIMULUS_NS=1000000000; '
                               'DEADLINE_NS=11000000000; ' + mutation + '; '
                               'record consumer_restart PASS "" "" full candidate; '
                               'write_result FAILED test')
                    env = dict(os.environ, SCRIPT=str(self.script), OUT=str(root / "result.json"),
                               PRIVATE_RESULTS=str(root / "results"), PRIVATE_FAULT=str(root / "fault"))
                    command = command.replace('RESULTS_TSV=', 'OUT="$PRIVATE_OUT"; RESULTS_TSV=', 1)
                    env["PRIVATE_OUT"] = str(root / "result.json")
                    result = subprocess.run(["bash", "-c", command], capture_output=True,
                                            text=True, env=env, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    row = json.loads((root / "result.json").read_text())["scenarios"][-1]
                    self.assertEqual(row["status"], "FAILED")
                    self.assertTrue(row["detail"].startswith("timing_error"), row)

    def test_partial_evidence_expiry_has_no_recovery_time(self):
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_INPUT_OK": "0",
                                    "EVIDENCE_WAIT_MS": "12000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assert_budget_failure(code, doc)
        row = doc["scenarios"][0]
        self.assertIsNone(row["recovery_ms"])
        self.assertGreaterEqual(row["elapsed_ms"], 10000)
        self.assertIn('"event":"input_forwarded","ok":"true"', self.last_calls)

    def test_pre_stimulus_blocking_has_no_clock_claim(self):
        env = self.passing_env() | {"FAKE_ADB_LONG": "ONLY device usb:1-2.1"}
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 3, doc)
        row = doc["scenarios"][0]
        self.assertEqual(row["status"], "BLOCKED")
        self.assertIsNone(row["recovery_ms"])
        self.assertIsNone(row["elapsed_ms"])
        self.assertNotIn("--no-bus --duration-ms", self.last_calls)

    def test_reporting_and_cleanup_do_not_change_acceptance(self):
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_FREEZE_SLEEP": "1",
                                    "FAKE_TERMINAL_MS": "1000", "FAKE_CLEANUP_DELAY": "3"}
        env.pop("FAKE_FREEZE_SLEEP")
        code, doc = self.run_qa(["--only", "unknown_phone"], **env)
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["scenarios"][0]["recovery_ms"], 1000)
        self.assertGreaterEqual(doc["wall_ms"], 7000)
        self.assertGreater(self.last_wall_ms, 0)

    def run_qa(self, args: list[str], **env: str) -> tuple[int, dict]:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shim = root / "ssh"
            shim.write_text(FAKE_SSH, encoding="utf-8")
            shim.chmod(0o755)
            if env.get("FAKE_CLOCK", "1") != "0":
                # PATH, not a production timestamp override, owns the test clock.
                # It is the default so no verdict depends on runner speed; only
                # the real-timeout reproductions opt out with FAKE_CLOCK="0".
                for name, text in (("python3", CLOCK_SHIM), ("sleep", SLEEP_SHIM)):
                    path = root / name
                    path.write_text(text, encoding="utf-8")
                    path.chmod(0o755)
            out = root / "result.json"
            command = [str(self.script), "--out", str(out)]
            if "--readiness-only" not in args:
                command += ["--receiver", "/opt/aa/recv", "--display", "/opt/aa/disp"]
            command += args
            run_env = dict(os.environ)
            run_env["PATH"] = f"{directory}:{run_env['PATH']}"
            run_env["EVIDENCE_WAIT_MS"] = "300"
            run_env["FAKE_SSH_STATE"] = str(root / "state")
            run_env["FAKE_SSH_LOG"] = str(root / "ssh.log")
            run_env["FAKE_OUTCOMES"] = str(root / "outcomes.log")
            run_env["REAL_PYTHON"] = sys.executable
            run_env.update(env)
            started = time.monotonic_ns()
            result = subprocess.run(command, capture_output=True, text=True,
                                     timeout=TIMEOUT_S, env=run_env)
            self.last_wall_ms = (time.monotonic_ns() - started) / 1_000_000
            document = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {}
            self.last_stderr = result.stderr
            self.last_calls = Path(run_env["FAKE_SSH_LOG"]).read_text() if Path(run_env["FAKE_SSH_LOG"]).exists() else ""
            outcomes = root / "outcomes.log"
            self.last_outcomes = outcomes.read_text().splitlines() if outcomes.exists() else []
            frames = root / "state" / "frames_trace"
            self.last_frames = [json.loads(line)["frames_painted"] for line in frames.read_text().splitlines()] if frames.exists() else []
            return result.returncode, document

    # ---- P2-C: exact DRM status matching ----
    def test_display_connected_passes_readiness(self):
        code, doc = self.run_qa(["--readiness-only"], FAKE_DISPLAY="connected")
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["status"], "READY")

    def test_display_disconnected_fails_readiness(self):
        code, doc = self.run_qa(["--readiness-only"], FAKE_DISPLAY="disconnected")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "display_disconnected")

    def test_display_card_prefixed_disconnected_fails(self):
        code, doc = self.run_qa(["--readiness-only"], FAKE_DISPLAY="card0 disconnected")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["blocked_on"], "display_disconnected")

    # ---- P2: observed evidence per scenario (or BLOCKED) ----
    def test_unknown_phone_without_rejection_is_blocked(self):
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW="")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["evidence"], "rejection_unobserved")

    def test_unknown_phone_with_observed_rejection_passes(self):
        attributed = self.refusal()
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=attributed,
                                FAKE_ATTEMPT_LOG=self.attempt_log())
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["status"], "PASS")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertIn("rejection", rows["unknown_phone"]["evidence"])

    def test_numeric_302_rejection_without_attribution_is_blocked(self):
        window = '{"event":"diag","code":302,"detail":"readmit_refused"}'
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=window,
                                FAKE_ATTEMPT_LOG=window)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["evidence"], "rejection_unattributed")

    def test_quoted_302_shape_is_not_a_rejection_signal(self):
        window = '{"event":"diag","code":"302","detail":"readmit_refused"}'
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=window,
                                FAKE_ATTEMPT_LOG=window)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["evidence"], "rejection_unobserved")

    def test_unknown_phone_absent_is_blocked(self):
        alone = "FAKEDEV1 device usb:1-2.1 product:fake model:Fake device:fake"
        code, doc = self.run_qa(["--only", "unknown_phone"], FAKE_ADB_LONG=alone)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertIn("second_device_absent", doc["blocked_on"])

    # ---- no second device: the approved phone, left off a copy of the list ----
    ALONE = "FAKEAPPROVED device usb:1-2.1 product:fake model:Fake device:fake"
    STORE = "/home/x/approved-phones.json"

    def run_unlisted(self, **env: str) -> tuple[int, dict, dict]:
        code, doc = self.run_qa(["--only", "unknown_phone", "--store", self.STORE],
                                **({"FAKE_ADB_LONG": self.ALONE, "FAKE_ATTEMPT_LOG": self.attempt_log()} | env))
        return code, doc, doc["scenarios"][0]

    def test_unlisted_approved_phone_is_refused_then_accepted_with_the_real_list(self) -> None:
        code, doc, row = self.run_unlisted()
        self.assertEqual((code, row["status"]), (0, "PASS"), doc)
        self.assertEqual(row["evidence"], "attributed_rejection+approved_control")
        self.assertEqual(row["detail"], "approved_phone_refused_while_unlisted")
        calls = self.last_calls
        # The order is the claim: stop the live receiver, return to phone mode,
        # refuse with the copy, return to phone mode, project with the real list.
        order = [calls.index("kill 4242"), calls.index("svc usb setFunctions mtp"), calls.index("mkdtemp"),
                 calls.index("--no-bus --duration-ms"), calls.rindex("svc usb setFunctions mtp"), calls.rindex("nohup"), calls.rindex("rm -rf -- /dev/shm/aa-unlisted-test1")]
        self.assertEqual(order, sorted(order), calls)
        attempt = next(line for line in calls.splitlines() if "--no-bus --duration-ms" in line)
        self.assertIn("aa-unlisted-test1/phones.json", attempt)
        self.assertNotIn(self.STORE, attempt)
        # The receiver refuses a socket outside a private folder of its user.
        for name in ("video", "input"):
            self.assertIn(f"--{name}-socket /run/user/$(id -u)/aa-attempt-{name}.sock", attempt)
        control = [line for line in calls.splitlines() if "nohup" in line and "aa-wired-receiver.log" in line][-1]
        self.assertIn(self.STORE, control)
        self.assertNotIn("aa-unlisted", control)

    def test_unlisted_approved_phone_never_passes_without_its_evidence(self) -> None:
        accepted = '{"event":"connecting","port":"id-0123456789abcdef"}\n{"event":"active"}'
        for name, env, expected, detail in (
                ("admitted", {"FAKE_ATTEMPT_RC": "0", "FAKE_ATTEMPT_LOG": accepted}, "FAILED", "unknown_device_admitted"),
                ("no refusal", {"FAKE_ATTEMPT_LOG": ""}, "BLOCKED", "no_rejection_observed_cannot_claim_fail_closed"),
                ("no copy", {"FAKE_UNLISTED_DIR": "", "FAKE_UNLISTED_RC": "1"}, "BLOCKED", "approval_of_attached_phone_not_found"),
                ("odd copy path", {"FAKE_UNLISTED_DIR": "/home/x"}, "BLOCKED", "approval_of_attached_phone_not_found"),
                ("accessory mode", {"FAKE_STUCK_ACCESSORY": "1"}, "BLOCKED", "phone_did_not_leave_accessory_mode"),
                ("receiver still up", {"FAKE_RECV_ALIVE": "1"}, "BLOCKED", "receiver_did_not_stop"),
                ("control", {"FAKE_CONTROL_FAILS": "1"}, "BLOCKED", "approved_control_not_projecting"),
                ("lost control log", {"FAKE_LOG_MISSING": "gen2"}, "BLOCKED", "receiver_log_incomplete"),
                ("lost attempt log", {"FAKE_LOG_MISSING": "attempt"}, "BLOCKED", "receiver_log_incomplete")):
            with self.subTest(name):
                code, doc, row = self.run_unlisted(**env)
                self.assertNotEqual(code, 0, doc)
                self.assertEqual(row["status"], expected, doc)
                self.assertTrue(row["detail"].startswith(detail), doc)
                self.assertNotIn("rm -rf -- /home", self.last_calls)

    def test_unlisted_google_phone_in_its_own_mode_is_not_in_accessory_mode(self) -> None:
        code, doc, _ = self.run_unlisted(FAKE_PHONE="18d1:4ee2")
        self.assertEqual(code, 0, doc)

    def test_unlisted_refusal_past_its_deadline_fails_without_a_control(self) -> None:
        code, doc, row = self.run_unlisted(SETTLE_MS="0", FAKE_TERMINAL_MS="6000",
                                           FAKE_LOG_AUDIT_gen2=self.audit(max_delivery_lag_ms=900))
        self.assertEqual((code, row["status"], row["detail"]), (1, "FAILED", "recovery_exceeded_budget"), doc)
        self.assertEqual(sum("nohup" in line and "aa-wired-receiver.log" in line for line in self.last_calls.splitlines()), 1)

    def test_unlisted_copy_changes_only_the_attached_phones_serial(self) -> None:
        text = self.script.read_text(encoding="utf-8")
        code = text.split("UNLISTED_STORE_PY='", 1)[1].split("\n'\n", 1)[0]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "1-2.1").mkdir()
            (root / "1-2.1" / "serial").write_text("TESTSERIAL0\n", encoding="utf-8")
            code = code.replace("/sys/bus/usb/devices/", f"{root}/").replace('dir="/dev/shm"', f'dir="{root}"')
            wired = {"kind": "wired", "usb_vendor_id": "04e8", "usb_product_id": "6860", "usb_serial": "TESTSERIAL0",
                     "aoa_manufacturer": "é", "aoa_model": "m", "aoa_serial": "", "port_context": "1-2.1"}
            wireless = {"kind": "wireless", "bond_address": "02:00:00:00:00:01", "adapter": "hci0"}
            doc = {"schema_version": 3, "next_phone_id": 3, "phones": [
                {"phone_id": 1, "identity": wired, "strength": "serial-backed"},
                {"phone_id": 2, "identity": wireless, "strength": "bond-backed"}]}
            store = root / "approved.json"
            store.write_text(json.dumps(doc), encoding="utf-8")
            before = store.read_bytes()
            run = lambda: subprocess.run([sys.executable, "-I", "-c", code, str(store), "1-2.1"],
                                         capture_output=True, text=True, timeout=TIMEOUT_S)
            done = run()
            self.assertEqual(done.returncode, 0, done.stderr)
            copy = Path(done.stdout.strip()) / "phones.json"
            self.assertEqual((copy.stat().st_mode & 0o777, copy.parent.stat().st_mode & 0o777), (0o600, 0o700))
            wired["usb_serial"] = "TESTSERIAL1"
            self.assertEqual(json.loads(copy.read_text(encoding="utf-8")), doc)
            self.assertEqual(store.read_bytes(), before)
            # A list that does not name the attached phone proves nothing.
            store.write_text(json.dumps(doc), encoding="utf-8")
            self.assertNotEqual(run().returncode, 0)
            # A serial that survives anywhere else would leave the phone approved.
            wired["usb_serial"] = "TESTSERIAL0"
            doc["phones"].append({"phone_id": 3, "identity": {"kind": "opaque", "key": "w1:TESTSERIAL0"}, "strength": "opaque"})
            store.write_text(json.dumps(doc), encoding="utf-8")
            self.assertNotEqual(run().returncode, 0)

    # ---- item 2: the unknown-phone case must prove the SECOND device's OWN
    #      attempt is rejected, attributed by identity+port (never shim-only) ----
    def test_unknown_phone_rejection_requires_attribution(self):
        bare = '{"event":"err","detail":"link","code":"transport_unauthorized_peer"}'
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=bare,
                                FAKE_ATTEMPT_LOG=bare)
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["evidence"], "rejection_unattributed")

    def test_unknown_phone_rejection_with_other_port_pseudonym_is_failed(self):
        # The refusal names a port other than the one this attempt was opened
        # on: the same process would have logged the same pseudonym otherwise.
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=self.refusal(),
                                FAKE_ATTEMPT_LOG=self.attempt_log(startup=self.OTHER_PSEUDONYM))
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["detail"],
                         "rejection_attributed_to_other_device")
        self.assertEqual(rows["unknown_phone"]["evidence"], "rejection+other_port")

    def test_unknown_phone_without_startup_pseudonym_is_blocked(self):
        # A refusal that cannot be tied to this attempt's own startup record is
        # not fail-closed evidence: the pairing of the two is what proves it.
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=self.refusal(),
                                FAKE_ATTEMPT_LOG=self.refusal())
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["detail"], "attempt_port_pseudonym_unobserved")

    def test_unknown_phone_drives_second_device_through_admission(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--only", "unknown_phone"],
                                    FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=self.refusal(),
                                    FAKE_ATTEMPT_LOG=self.attempt_log(), FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            attempts = [line for line in logged.splitlines()
                        if "aa-wired-receiver-attempt.log" in line and "--port" in line]
            self.assertTrue(attempts, logged)
            # ADB device selection stays raw-port based and independent of the
            # redacted log fields.
            self.assertIn("--port 1-2.3", attempts[0])
            self.assertNotIn("--port 1-2.1", attempts[0])

    def test_unknown_phone_requires_identity_port_differ_from_approved(self):
        same_serial = ("FAKEAPPROVED device usb:1-2.1 product:fake model:Fake device:fake\n"
                       "FAKEAPPROVED device usb:1-2.3 product:fake model:Fake device:fake")
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_LONG=same_serial,
                                FAKE_LOG_WINDOW=self.refusal(), FAKE_ATTEMPT_LOG=self.attempt_log())
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertIn("second_device_absent", doc["blocked_on"])

    def test_unknown_phone_activation_despite_rejection_is_failed(self):
        window = self.attempt_log() + '\n{"event":"active","startup_ms":100}'
        code, doc = self.run_qa(["--only", "unknown_phone"],
                                FAKE_ADB_COUNT="2", FAKE_LOG_WINDOW=self.refusal(),
                                FAKE_ATTEMPT_LOG=window)
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["unknown_phone"]["detail"], "unknown_device_reached_active")

    def test_recovery_without_observed_dip_is_blocked(self):
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], FAKE_LOG_WINDOW="")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["phone_lock_unlock"]["evidence"], "dip_unobserved")

    # ---- item 3: phone stimuli are fail-closed and the dip must correlate to
    #      the intended device/event via the same identity attribution ----
    def test_phone_stimulus_failure_is_fail_closed(self):
        window = ('{"event":"diag","kind":"session_state_changed","phone_id":"id-approved"}\n'
                  '{"kind":"reconnect","reason":"link lost","status":"pending","phone_id":"id-approved"}')
        code, doc = self.run_qa(["--only", "phone_lock_unlock"],
                                FAKE_ADB_STIMULUS_RC="1", FAKE_LOG_WINDOW=window)
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["phone_lock_unlock"]["detail"], "stimulus_failed")

    def test_phone_stimulus_targets_port_matched_device(self):
        window = ('{"event":"diag","kind":"session_state_changed","phone_id":"id-approved"}\n'
                  '{"kind":"reconnect","reason":"link lost","status":"pending","phone_id":"id-approved"}')
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--only", "phone_lock_unlock"],
                                    FAKE_LOG_WINDOW=window,
                                    FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1",
                                    FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            stimuli = [line for line in logged.splitlines() if "keyevent 26" in line]
            self.assertTrue(stimuli, logged)
            self.assertIn("adb -s FAKEAPPROVED", stimuli[0])

    def test_phone_dip_must_correlate_to_intended_device(self):
        window = ('{"event":"diag","kind":"session_state_changed","phone_id":"id-approved"}\n'
                  '{"kind":"reconnect","reason":"link lost","status":"pending","phone_id":"id-OTHER"}')
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], FAKE_LOG_WINDOW=window)
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["phone_lock_unlock"]["detail"],
                         "dip_not_attributed_to_intended_device")

    # ---- item 4: receiver/display start+validate and an initial projecting
    #      state BEFORE any scenario, including --only runs ----
    def test_only_run_starts_stack_before_scenarios(self):
        window = ('{"event":"diag","kind":"session_state_changed","phone_id":"id-approved"}\n'
                  '{"kind":"reconnect","reason":"link lost","status":"pending","phone_id":"id-approved"}')
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--only", "phone_lock_unlock"],
                                    FAKE_LOG_WINDOW=window,
                                    FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1",
                                    FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            lines = log.read_text(encoding="utf-8").splitlines()
            recv_start = next(i for i, line in enumerate(lines)
                              if "nohup" in line and "aa-wired-receiver.log" in line)
            disp_start = next(i for i, line in enumerate(lines)
                              if "--test-only-autostart" in line)
            stimulus = next(i for i, line in enumerate(lines) if "keyevent 26" in line)
            self.assertLess(recv_start, stimulus, lines)
            self.assertLess(disp_start, stimulus, lines)

    def test_setup_requires_initial_projection(self):
        code, doc = self.run_qa(["--only", "phone_lock_unlock"],
                                FAKE_STATE='string "stopped"', BUDGET_MS="300")
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        names = [row["name"] for row in doc["scenarios"]]
        self.assertNotIn("phone_lock_unlock", names)
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["setup"]["detail"], "no_initial_projection")

    def test_setup_validates_processes(self):
        code, doc = self.run_qa(["--only", "phone_lock_unlock"],
                                FAKE_PROC_ALIVE="0", BUDGET_MS="300")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["setup"]["detail"], "receiver_not_running")

    # ---- item 5: process-death probes track the child PIDs and verify
    #      termination BY PID - the shim's pgrep -f self-matches by design ----
    def test_process_death_verified_by_pid_not_pgrep(self):
        code, doc = self.run_qa(["--only", "receiver_restart"],
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 0, doc)
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["receiver_restart"]["status"], "PASS")
        self.assertEqual(rows["receiver_restart"]["detail"], "recovered")

    def test_death_probe_kills_the_tracked_child_pid(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--only", "consumer_restart"],
                                    FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1",
                                    FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            self.assertIn("kill 4243", logged)
            self.assertNotIn("pkill", logged)
            self.assertNotIn("pgrep", logged)

    # ---- item 6: the cleanup rebinds a port left unbound - the device is
    #      never left unbound after the run ----
    def test_cleanup_rebinds_after_unbind_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--only", "usb_unplug_replug"],
                                    FAKE_BIND_RC="1", FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 1, doc)
            self.assertEqual(doc["status"], "FAILED")
            rows = {row["name"]: row for row in doc["scenarios"]}
            self.assertEqual(rows["usb_unplug_replug"]["detail"],
                             "sysfs_bind_requires_passwordless_sudo")
            logged = log.read_text(encoding="utf-8")
            binds = [line for line in logged.splitlines() if "drivers/usb/bind" in line]
            self.assertGreaterEqual(len(binds), 2, logged)

    # ---- item 7: recovery_ms is ENFORCED against the budget on PASS and
    #      retries are the per-disturbance delta, not the cumulative maximum ----
    def test_recovery_budget_miss_is_failed(self):
        code, doc = self.run_qa(["--only", "consumer_restart"],
                                FAKE_POST_STATE_DELAY="1.6", RESTART_BUDGET_MS="1500",
                                FAKE_FRAMES_BASE="5", FAKE_FRAMES_STEP="2",
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["consumer_restart"]["detail"], "recovery_exceeded_budget")
        self.assertIsNone(rows["consumer_restart"]["recovery_ms"])
        self.assertGreaterEqual(rows["consumer_restart"]["elapsed_ms"], 1500)

    def test_retry_count_is_per_disturbance_delta(self):
        code, doc = self.run_qa(["--only", "consumer_restart"],
                                FAKE_RETRIES_BASE="2", FAKE_RETRIES_STEP="3",
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 0, doc)
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["consumer_restart"]["retries"], 3)

    # ---- item 8: painted frames must GROW past the recorded baseline - a
    #      stuck counter is not post-recovery painting ----
    def test_frames_painted_requires_post_recovery_growth(self):
        stuck = '{"event":"status","frames_painted":7,"render_ok":true}'
        code, doc = self.run_qa(["--only", "consumer_restart"],
                                FAKE_DISPLAY_STATUS=stuck,
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertNotEqual(code, 0, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertIn("media_unobserved", rows["consumer_restart"]["evidence"])

    def test_frames_painted_baseline_is_recorded(self):
        code, doc = self.run_qa(["--only", "consumer_restart"],
                                FAKE_FRAMES_BASE="5", FAKE_FRAMES_STEP="2",
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 0, doc)
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertEqual(rows["consumer_restart"]["frames_painted_baseline"], 5)

    def test_baseline_failure_stops_all_scenarios_before_disturbance(self) -> None:
        # Given: only the baseline fails; later status is stale 7, other media is good.
        stale = '{"event":"status","frames_painted":7,"render_ok":true}'
        cases = (("command_failure", "", "1"), ("failed_with_output", stale, "1"),
                 ("empty", "", "0"), ("malformed_json", "broken", "0"),
                 ("missing", '{"event":"status","render_ok":true}', "0"),
                 ("malformed", '{"frames_painted":7.5,"render_ok":true}', "0"),
                 ("negative", '{"frames_painted":-1,"render_ok":true}', "0"))
        for scenario in self.recovery_scenarios[:-1]:
            for name, status, rc in cases:
                with self.subTest(scenario=scenario, case=name):
                    env = self.passing_env() | {
                        "FAKE_CLOCK": "1", "FAKE_BASELINE_STATUS": status,
                        "FAKE_BASELINE_RC": rc, "FAKE_DISPLAY_STATUS": stale}
                    # When: invoke the real set-e harness, including its receipt finalizer.
                    code, doc = self.run_qa(["--only", scenario], **env)
                    # Then: one honest failed receipt, without a scenario disturbance.
                    self.assertEqual(code, 1, doc)
                    self.assertEqual(doc["status"], "FAILED")
                    self.assertEqual(len(doc["scenarios"]), 1)
                    row = doc["scenarios"][0]
                    self.assertEqual(row["detail"], "frames_baseline_unavailable")
                    self.assertIsNone(row["frames_painted_baseline"])
                    self.assertIsNone(row["elapsed_ms"])
                    calls = self.last_calls.splitlines()
                    # Cleanup kills are allowed, but only AFTER the single status probe.
                    probe = next(i for i, call in enumerate(calls) if '\"event\":\"status\"' in call)
                    self.assertFalse(any("kill 424" in call or "drivers/usb/unbind" in call
                                         or "keyevent 26" in call or "am force-stop" in call
                                         for call in calls[:probe]))
                    self.assertEqual(sum('\"event\":\"status\"' in call for call in calls), 1)
                    self.assertNotIn("drivers/usb/unbind", self.last_calls)
                    self.assertNotIn("keyevent 26", self.last_calls)
                    self.assertNotIn("am force-stop", self.last_calls)

    def test_baseline_zero_with_growth_passes_all_scenarios(self) -> None:
        for scenario in self.recovery_scenarios[:-1]:
            with self.subTest(scenario=scenario):
                # Given: a real zero baseline and positive post-recovery painting.
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_FRAMES_BASE": "0"}
                # When: drive each baseline caller through the CLI.
                code, doc = self.run_qa(["--only", scenario], **env)
                # Then: zero remains valid evidence, not an unavailable sentinel.
                self.assertEqual(code, 0, doc)
                self.assertEqual(doc["scenarios"][0]["frames_painted_baseline"],
                                 2 if scenario in self.rebaselined else 0)
                self.assertEqual(doc["scenarios"][0]["status"], "PASS")

    def test_baseline_shim_failure_leaves_later_stale_status_available(self) -> None:
        # Given: a single failed baseline command, independent later stale 7.
        stale = '{"event":"status","frames_painted":7,"render_ok":true}'
        with tempfile.TemporaryDirectory() as directory:
            env = dict(os.environ, FAKE_SSH_STATE=directory,
                       FAKE_OUTCOMES=f"{directory}/outcomes", FAKE_BASELINE_STATUS="",
                       FAKE_BASELINE_RC="1", FAKE_DISPLAY_STATUS=stale)
            command = ('export DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus"; '
                       'export DISPLAY=:1; grep \'"event":"status"\'')
            # When: run the same fake SSH status command twice.
            first = subprocess.run(["bash", "-c", FAKE_SSH, "ssh", command],
                                   capture_output=True, text=True, env=env, timeout=5)
            later = subprocess.run(["bash", "-c", FAKE_SSH, "ssh", command],
                                   capture_output=True, text=True, env=env, timeout=5)
            # Then: only baseline fails; a later probe is valid and unchanged at 7.
            self.assertEqual((first.returncode, first.stdout), (1, ""))
            self.assertEqual((later.returncode, later.stdout), (0, stale))

    def test_baseline_growth_helper_rejects_invalid_baseline_before_probe(self) -> None:
        for baseline in ("", "-1", "broken", "7.5", "07", "1+1"):
            with self.subTest(baseline=baseline):
                # Given: a valid-looking later frame, but no valid baseline.
                command = ('set -euo pipefail; set --; source "$SCRIPT"; '
                           'remote() { printf unexpected_probe >&2; '
                           'printf \'{"frames_painted":7,"render_ok":true}\'; }; '
                           'if painted_frames_grew "$BASELINE"; then exit 9; fi')
                env = dict(os.environ, SCRIPT=str(self.script), BASELINE=baseline)
                # When: use the shared helper under parent-shell errexit.
                result = subprocess.run(["bash", "-c", command], capture_output=True,
                                        text=True, env=env, timeout=5)
                # Then: invalid arithmetic operands are rejected normally, never accepted.
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr, "")

    def test_baseline_failure_after_consumer_reset_writes_receipt(self) -> None:
        # Given: pre-disturbance status works but the new consumer never answers.
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_POST_STATUS": "", "FAKE_POST_RC": "1",
                                    "RESTART_BUDGET_MS": "1000"}
        # When: restart the consumer.
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        # Then: caught command substitution failure still reaches JSON finalization.
        self.assertEqual(code, 1, doc)
        self.assertIn(doc["scenarios"][0]["detail"],
                      ("frames_baseline_unavailable", "recovery_exceeded_budget"))
        self.assertIsNone(doc["scenarios"][0]["frames_painted_baseline"])
        self.assertIsNone(doc["scenarios"][0]["recovery_ms"])

    def test_baseline_valid_does_not_authorize_invalid_post_status(self) -> None:
        cases = ('{"frames_painted":7.5,"render_ok":true}',
                 '{"frames_painted":7e2,"render_ok":true}',
                 '{"frames_painted":-7,"render_ok":true}',
                 '{"frames_painted":7oops,"render_ok":true}',
                 '{"frames_painted":true,"render_ok":true}',
                 '{"frames_painted":9,"render_ok":false}',
                 '{"frames_painted":9,"render_ok":"true"}',
                 '{"frames_painted":5,"render_ok":true}')
        for status in cases:
            with self.subTest(status=status):
                # Given: valid 7 baseline after the restart and bad/stale post status, audio/input good.
                env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_POST_STATUS": status,
                                            "FAKE_POST_AFTER": "2"}
                # When: recover without restarting the display counter.
                code, doc = self.run_qa(["--only", "receiver_restart"], **env)
                # Then: malformed/negative/stale counters or missing rendering never pass.
                self.assertEqual(code, 1, doc)
                self.assertEqual(doc["scenarios"][0]["status"], "FAILED")
                self.assertEqual(doc["scenarios"][0]["frames_painted_baseline"], 7)

    def test_baseline_valid_does_not_authorize_failed_post_command(self) -> None:
        # Given: valid-looking growth from a command that failed.
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_POST_RC": "1", "FAKE_POST_AFTER": "2",
                                    "FAKE_POST_STATUS": '{"frames_painted":9,"render_ok":true}'}
        # When: the media probe runs after recovery.
        code, doc = self.run_qa(["--only", "receiver_restart"], **env)
        # Then: command success is required as well as payload evidence.
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["scenarios"][0]["status"], "FAILED")

    def test_pictures_up_to_the_disturbance_do_not_count(self) -> None:
        # Given: 100 at the first probe, 109 when the picture freezes; sound and input recover.
        # A display still busy with the disturbance answers only the fourth probe.
        for scenario, busy in ((s, b) for s in self.recovery_scenarios[:-1] for b in ("0", "3")):
            with self.subTest(scenario=scenario, busy=busy):
                env = self.passing_env() | {
                    "FAKE_CLOCK": "1", "FAKE_BUSY_UNTIL": busy,
                    "FAKE_BASELINE_STATUS": '{"event":"status","frames_painted":100,"render_ok":true}',
                    "FAKE_DISPLAY_STATUS": '{"event":"status","frames_painted":109,"render_ok":true}'}
                # When: the scenario runs.
                code, doc = self.run_qa(["--only", scenario], **env)
                # Then: the old session's last pictures are not recovery.
                self.assertEqual(code, 1, doc)
                row = doc["scenarios"][0]
                self.assertEqual((row["status"], row["frames_painted_baseline"]), ("FAILED", 109))
                self.assertIn("media_unobserved", row["evidence"])

    def test_consumer_restart_requires_process_death(self):
        code, doc = self.run_qa(["--only", "consumer_restart"], FAKE_DISP_ALIVE="1")
        self.assertNotEqual(code, 0, doc)
        self.assertEqual(doc["status"], "FAILED")

    # ---- P2-G: GetState=projecting without media is NON-PASS ----
    def test_projecting_without_media_is_not_pass(self):
        code, doc = self.run_qa(
            ["--only", "consumer_restart"],
            FAKE_STATE='string "projecting"', FAKE_DISP_ALIVE="0",
            FAKE_DISPLAY_STATUS='{"event":"status","frames_painted":0,"render_ok":false}',
            FAKE_MEDIA_TIMING="0", FAKE_INPUT_OK="0")
        self.assertNotEqual(code, 0, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertIn("media_unobserved", rows["consumer_restart"]["evidence"])
        self.assertEqual(rows["consumer_restart"]["detail"],
                         "no_media_evidence_after_recovery")

    def test_projecting_with_full_media_evidence_passes(self):
        window = '{"event":"media_timing","av_sync_ms":12,"audio_latency_ms":40}'
        code, doc = self.run_qa(
            ["--only", "consumer_restart"],
            FAKE_STATE='string "projecting"', FAKE_DISP_ALIVE="0",
            FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1",
            FAKE_LOG_WINDOW=window)
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["status"], "PASS")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertIn("frames+pump+input", rows["consumer_restart"]["evidence"])

    def test_painted_frames_zero_is_not_media(self):
        status = '{"event":"status","frames_painted":0,"render_ok":true}'
        code, doc = self.run_qa(
            ["--only", "consumer_restart"],
            FAKE_STATE='string "projecting"', FAKE_DISP_ALIVE="0",
            FAKE_DISPLAY_STATUS=status, FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertNotEqual(code, 0, doc)
        self.assertEqual(doc["status"], "FAILED")
        rows = {row["name"]: row for row in doc["scenarios"]}
        self.assertIn("media_unobserved", rows["consumer_restart"]["evidence"])

    # ---- N1: every media conjunct independently gates the verdict ----
    def test_audio_pump_missing_is_not_media(self):
        for enabled in ("0", "1"):
            with self.subTest(media_timing=enabled):
                code, doc = self.run_qa(
                    ["--only", "consumer_restart"],
                    FAKE_FRAMES_BASE="5", FAKE_FRAMES_STEP="2",
                    FAKE_MEDIA_TIMING=enabled, FAKE_AUDIO_CHUNKS="1", FAKE_INPUT_OK="1")
                row = doc["scenarios"][0]
                probes = [line for line in self.last_outcomes if '\"event\":\"media_timing\"' in line]
                self.assertTrue(probes, self.last_calls)
                self.assertTrue(all(line.startswith(f"{1-int(enabled)}|") for line in probes))
                self.assertEqual(row["frames_painted_baseline"], 5)
                self.assertEqual(self.last_frames[0], 5)
                self.assertGreater(max(self.last_frames), 5)
                self.assertEqual(code, 0 if enabled == "1" else 1, doc)
                self.assertEqual(row["status"], "PASS" if enabled == "1" else "FAILED")
                if enabled == "0":
                    self.assertEqual(row["detail"], "no_media_evidence_after_recovery")
                self.assert_fixture_available("audio_chunks", "FAKE_AUDIO_CHUNKS")

    def test_a_played_sink_write_is_sound_evidence(self) -> None:
        # Relative to the write: starts at once, still ahead when the evidence
        # window ends, from before the disturbance, and unknown.
        for presented, code_wanted in (("+0", 0), ("+900000000", 1), ("123", 1), ("null", 1)):
            with self.subTest(presented=presented):
                env = self.passing_env() | {"FAKE_REAL_LOG": "1", "FAKE_FRESH_AUDIO": "0",
                                            "FAKE_SINK_WRITE": presented}
                code, doc = self.run_qa(["--only", "consumer_restart"], **env)
                self.assertEqual(code, code_wanted, doc)

    def test_input_refused_by_a_starting_session_is_sent_again(self) -> None:
        env = self.passing_env() | {"FAKE_REAL_LOG": "1", "FAKE_REFUSED_INPUTS": "2",
                                    "EVIDENCE_WAIT_MS": "3000"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assertEqual(code, 0, doc)

    def test_every_scenario_starts_from_a_settled_session(self) -> None:
        for settle in ("0", "12000"):
            with self.subTest(settle=settle):
                code, doc = self.run_qa(["--only", "consumer_restart"], **self.passing_env(),
                                        SETTLE_MS=settle)
                self.assertEqual(code, 0, doc)
                # The wait is in the run's wall time, never in the recovery time.
                self.assertGreaterEqual(doc["wall_ms"], int(settle))
                self.assertLess(doc["scenarios"][0]["recovery_ms"], 5000)
        code, _ = self.run_qa(["--only", "consumer_restart"], SETTLE_MS="1;reboot")
        self.assertEqual(code, 2)

    def test_a_session_that_outlives_the_screen_lock_passes(self) -> None:
        env = self.passing_env() | {"FAKE_LOG_WINDOW": '{"event":"diag","phone_id":"id-approved"}'}
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], **env, FAKE_SCREEN="OFF")
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["scenarios"][0]["evidence"], "phone_slept+frames+pump+input")
        # Without media after the unlock the same run fails...
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], **(env | {"FAKE_INPUT_OK": "0"}),
                                FAKE_SCREEN="OFF")
        self.assertEqual(code, 1, doc)
        # ...so does one whose picture froze: frames painted up to the unlock do not count...
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], **env, FAKE_SCREEN="OFF",
                                FAKE_POST_STATUS='{"frames_painted":7,"render_ok":true}')
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["scenarios"][0]["evidence"], "phone_slept+media_unobserved")
        # ...and a phone that never slept proves nothing.
        code, doc = self.run_qa(["--only", "phone_lock_unlock"], **env)
        self.assertEqual(code, 3, doc)

    def test_desktop_session_comes_from_the_environment(self) -> None:
        code, doc = self.run_qa(["--only", "consumer_restart"], **self.passing_env(),
                                AA_DISPLAY=":1.0", AA_XAUTHORITY="/run/user/1000/Xauthority")
        self.assertEqual(code, 0, doc)
        self.assertIn("export DISPLAY=:1.0; export XAUTHORITY=/run/user/1000/Xauthority;", self.last_calls)
        code, _ = self.run_qa(["--only", "consumer_restart"], AA_DISPLAY=":1;reboot")
        self.assertEqual(code, 2)

    def test_final_flush_timing_without_delivered_audio_is_not_media(self) -> None:
        env = self.passing_env() | {"FAKE_CLOCK": "1", "FAKE_AUDIO_CHUNKS": "0"}
        code, doc = self.run_qa(["--only", "consumer_restart"], **env)
        self.assertEqual(code, 1, doc)
        self.assertEqual(doc["scenarios"][0]["detail"], "no_media_evidence_after_recovery")

    def test_input_ok_true_missing_is_not_media(self):
        for enabled in ("0", "1"):
            with self.subTest(input_ok=enabled):
                code, doc = self.run_qa(
                    ["--only", "consumer_restart"],
                    FAKE_FRAMES_BASE="5", FAKE_FRAMES_STEP="2", FAKE_MEDIA_TIMING="1",
                    FAKE_INPUT_OK=enabled, FAKE_INPUT_ANY="1")
                row = doc["scenarios"][0]
                audio = [line for line in self.last_outcomes if '\"event\":\"media_timing\"' in line]
                inputs = [line for line in self.last_outcomes if '\"event\":\"input_forwarded\",\"ok\":\"true\"' in line]
                self.assertTrue(audio, self.last_calls)
                self.assertTrue(all(line.startswith("0|") for line in audio))
                self.assertTrue(inputs, self.last_calls)
                self.assertTrue(all(line.startswith(f"{1-int(enabled)}|") for line in inputs))
                self.assertEqual(self.last_frames[0], 5)
                self.assertGreater(max(self.last_frames), 5)
                self.assertEqual(code, 0 if enabled == "1" else 1, doc)
                self.assertEqual(row["status"], "PASS" if enabled == "1" else "FAILED")
                if enabled == "0":
                    self.assertEqual(row["detail"], "no_media_evidence_after_recovery")
                self.assert_fixture_available("input_forwarded", "FAKE_INPUT_ANY")

    def assert_fixture_available(self, token: str, variable: str) -> None:
        with tempfile.TemporaryDirectory() as directory:
            env = dict(os.environ, FAKE_SSH_STATE=directory,
                       FAKE_OUTCOMES=f"{directory}/outcomes", **{variable: "1"})
            command = ('export DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus"; '
                       f"export DISPLAY=:1; grep -q '{token}'")
            result = subprocess.run(["bash", "-c", FAKE_SSH, "ssh", command],
                                    capture_output=True, env=env, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)

    # ---- P3: subset recording, hostile args, redaction, budget labelling ----
    def test_subset_run_records_only_field_and_verdict(self):
        code, doc = self.run_qa(["--only", "usb_unplug_replug"],
                                FAKE_LOG_WINDOW='{"kind":"reconnect"}',
                                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["only"], "usb_unplug_replug")
        self.assertTrue(doc["subset"])
        self.assertIn("SUBSET", doc["note"])
        self.assertIn("NOT a full-matrix pass", doc["note"])

    def test_full_matrix_run_records_null_only(self):
        code, doc = self.run_qa([], FAKE_LOG_WINDOW='{"kind":"reconnect"}',
                                FAKE_ADB_COUNT="1")
        self.assertIn(doc["only"], (None, "null"))
        self.assertFalse(doc["subset"])
        self.assertNotIn("SUBSET", doc["note"])

    # ---- N3: --only must fail closed on empty/unknown/malformed selection ----
    def assert_only_usage_error(self, args):
        code, doc = self.run_qa(args)
        self.assertEqual(code, 2, doc)
        self.assertEqual(doc, {})
        self.assertIn("accepted values", self.last_stderr)
        self.assertIn("usb_unplug_replug", self.last_stderr)
        self.assertIn("malformed_input", self.last_stderr)

    def test_only_unknown_name_is_usage_error(self):
        self.assert_only_usage_error(["--only", "bogus"])

    def test_only_empty_value_is_usage_error(self):
        self.assert_only_usage_error(["--only", ""])

    def test_only_malformed_list_is_usage_error(self):
        self.assert_only_usage_error(["--only", "usb_unplug_replug "])

    def test_only_trailing_comma_is_usage_error(self):
        self.assert_only_usage_error(["--only", "usb_unplug_replug,"])

    def test_only_missing_value_is_usage_error(self):
        self.assert_only_usage_error(["--only"])

    def test_hostile_host_leading_dash_is_refused(self):
        code, doc = self.run_qa(["--readiness-only", "--host", "-oProxyCommand=touch /tmp/pwned"])
        self.assertEqual(code, 2)
        self.assertEqual(doc, {})

    def test_remote_args_are_shell_escaped(self):
        raw = "1-2.1;echo INJECTED"
        escaped = r"1-2.1\;echo\ INJECTED"
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(["--readiness-only", "--port", raw], FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            self.assertIn(escaped, logged)
            self.assertNotIn(raw, logged)

    def test_host_never_written_raw_to_artifact(self):
        sentinel = "sentinel-host-xyz"
        code, doc = self.run_qa(["--readiness-only", "--host", sentinel])
        self.assertEqual(code, 0, doc)
        dumped = json.dumps(doc)
        self.assertNotIn(sentinel, dumped)
        self.assertTrue(doc.get("host"), doc)
        self.assertTrue(str(doc["host"]).startswith("sha256:"), doc["host"])

    def test_budget_claim_is_labelled_enforced(self):
        code, doc = self.run_qa(["--readiness-only"])
        self.assertEqual(code, 0, doc)
        self.assertIn("ENFORCED", doc["budget_note"])
        self.assertEqual((doc["budget_ms"], doc["restart_budget_ms"]), (5000, 10000))
        self.assertIn("< 5000 ms (receiver_restart, consumer_restart and phone_aa_restart: < 10000 ms)",
                      doc["budget_note"])
        self.assertIn("FAILED", doc["budget_note"])

    def test_display_started_with_real_test_control_flag(self):
        code, doc = self.run_qa(
            ["--only", "consumer_restart"],
            FAKE_STATE='string "projecting"', FAKE_DISP_ALIVE="0",
            FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1")
        self.assertEqual(code, 0, doc)

    def test_result_names_the_programs_that_ran_and_when_it_finished(self):
        before = datetime.now(timezone.utc) - timedelta(seconds=1)
        code, doc = self.run_qa(["--only", "consumer_restart"], **self.passing_env())
        self.assertEqual(code, 0, doc)
        for role, path in (("receiver", "/opt/aa/recv"), ("display", "/opt/aa/disp")):
            self.assertEqual(doc[role + "_sha256"], hashlib.sha256(path.encode()).hexdigest())
        self.assertGreater(datetime.fromisoformat(doc["finished_utc"]), before)
        # Measured before the program starts.
        self.assertLess(self.last_calls.index("sha256sum -- /opt/aa/recv"), self.last_calls.index("nohup /opt/aa/recv"))

    def test_receiver_restart_media_window_covers_fresh_log(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(
                ["--only", "receiver_restart"],
                FAKE_STATE='string "projecting"', FAKE_RECV_ALIVE="0",
                FAKE_MEDIA_TIMING="1", FAKE_INPUT_OK="1",
                FAKE_LOG_SIZE="4096", FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            self.assertIn("tail -c +1 /dev/shm/aa-wired-receiver.log", logged)
            self.assertNotIn("tail -c +4097", logged)


if __name__ == "__main__":
    if len(sys.argv) > 2:
        raise SystemExit("usage: test_recovery_qa_gates.py [<run-wired-recovery-qa.sh>]")
    if len(sys.argv) == 2:
        RecoveryQaGates.script = Path(sys.argv[1])
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    sys.exit(not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful())
