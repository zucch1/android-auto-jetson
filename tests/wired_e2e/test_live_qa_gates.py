#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/wired_e2e/test_live_qa_gates.py <path-to-run-wired-live-qa.sh>
# noqa: SIZE_OK - one hermetic harness CLI regression suite; limited to this file by task scope.
"""Script-level gate regressions for tools/wired-qa/run-wired-live-qa.sh (findings F3/F5/P2-G).

A fake `ssh` shim is placed on PATH and scripted through environment variables so
the live harness's readiness + verdict logic runs hermetically (no device). Each
case asserts the exact JSON verdict and exit code:

  F5  a DRM status of `disconnected` (or `cardN disconnected`) must fail display
      readiness; only an exact `connected` token passes.
  F3  PASS requires an ACTIVE session AND all three observables; a `projecting`
      D-Bus string without an active session, or any missing observable, is
      FAILED (the session ran) while a missing prerequisite is BLOCKED.
  T30 every remote ssh command must carry the target session environment: an
      explicit DBUS_SESSION_BUS_ADDRESS with a REMOTELY-expanded $(id -u) plus
      DISPLAY=:1; without it `busctl --user` fails and Qt picks xcb.
  P2-G the three observables are REAL media evidence, not marker presence:
      video requires painted frames (frames_painted > 0, render_ok true),
      audio requires audio_chunks plus media_timing (timing alone can be
      emitted at final flush), input requires "ok":"true" (an ok:false
      input_forwarded record is a failed send). `projecting` with no
      observed media is NON-PASS.
"""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TIMEOUT_S = 60
# Delivery window for cases that must reach PASS. The harness loop breaks once
# every observable is true, so a generous budget costs nothing on a pass, while
# launch plus each ~7-round-trip fake-ssh poll iteration can exceed the short
# default on a loaded host. Negative cases keep the short default because they
# run to the deadline and their verdicts do not depend on its length.
PASS_BUDGET_MS = 3000

FAKE_SSH = r"""#!/usr/bin/env bash
set -euo pipefail
if [ -n "${FAKE_SSH_LOG:-}" ]; then
    printf '%s\n' "$*" >> "$FAKE_SSH_LOG"
fi
cmd="${@: -1}"
# T30 env guard: every harness ssh invocation must carry the target session
# environment, with $(id -u) left unexpanded for the TARGET shell to resolve.
all_args="$*"
case "$all_args" in
    *'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus'*) ;;
    *) echo "fake-ssh: remote command missing target bus address: $all_args" >&2; exit 98 ;;
esac
case "$all_args" in
    *'DISPLAY=:1'*) ;;
    *) echo "fake-ssh: remote command missing DISPLAY=:1: $all_args" >&2; exit 98 ;;
esac
if [[ "$cmd" == *nohup* || "$cmd" == *kill* ]]; then
    if [[ "${FAKE_PROCESSES:-0}" == 1 ]]; then
        cmd="${cmd//\/tmp\/aa-disp.in/$FAKE_TARGET/aa-disp.in}"
        cmd="${cmd//\/tmp\/aa-wired-receiver.log/$FAKE_TARGET/aa-wired-receiver.log}"
        cmd="${cmd//\/tmp\/aa-wired-display.log/$FAKE_TARGET/aa-wired-display.log}"
        cmd="${cmd//\/opt\/aa\/recv/$FAKE_TARGET/recv}"
        cmd="${cmd//\/opt\/aa\/disp/$FAKE_TARGET/disp}"
        if [[ "$cmd" == *nohup*disp* && "${FAKE_LAUNCH_FAILURE:-0}" == 1 ]]; then
            exit 55
        fi
        if [[ "$cmd" == *nohup*disp* ]]; then
            if [[ "${FAKE_STARTUP_TERM:-0}" == 1 ]]; then
                export BASH_ENV="$FAKE_TARGET/startup-trap"
                cat > "$BASH_ENV" <<'EOF'
if [[ "$0" == aa-wired-display-supervisor ]]; then
    startup_term() {
        [[ "$BASH_COMMAND" == 'child=$!' ]] || return 0
        for _ in $(seq 1 100); do
            [[ -s "$FAKE_TARGET/grandchild.actual-pid" ]] && break
            sleep 0.01
        done
        touch "$FAKE_TARGET/startup-term"
        kill -TERM "$$"
    }
    trap startup_term DEBUG
fi
EOF
            fi
            if [[ "${FAKE_WAIT_RACE:-0}" == 1 ]]; then
                # Force the interrupted-wait interleaving after Bash has reaped
                # the display. A second wait must retrieve its recorded status.
                cmd='wait() {
                    if [[ ! -e "$FAKE_TARGET/interrupted-wait" ]]; then
                        local rc=0
                        builtin wait "$@" || rc=$?
                        [[ "$rc" == 143 ]] || return "$rc"
                        builtin wait "$@" || true
                        touch "$FAKE_TARGET/interrupted-wait"
                        return 143
                    fi
                    builtin wait "$@"
                }; export -f wait; '"$cmd"
            fi
            supervisor=$(bash -euc "$cmd")
            if [[ "${FAKE_STARTUP_TERM:-0}" == 1 ]]; then
                for _ in $(seq 1 200); do
                    if [[ -s "$FAKE_TARGET/aa-wired-display.exit" ]]; then
                        touch "$FAKE_TARGET/startup-exit-published"
                        break
                    fi
                    sleep 0.01
                done
            fi
            if [[ "${FAKE_PAUSE_SUPERVISOR:-0}" == 1 ]]; then
                for _ in $(seq 1 100); do
                    [[ -s "$FAKE_TARGET/grandchild.actual-pid" ]] && break
                    sleep 0.01
                done
                printf '%s\n' "$supervisor" > "$FAKE_TARGET/supervisor.actual-pid"
                kill -STOP "$supervisor"
            fi
            printf '%s\n' "$supervisor"
            exit 0
        fi
        if [[ "$cmd" == *kill* && "${FAKE_PAUSE_SUPERVISOR:-0}" == 1 ]]; then
            # Exercise the outer escalation without a wall-clock 10 s delay.
            cmd='seq() { command seq 1 2; }; '"$cmd"
        fi
        bash -euc "$cmd"
        exit $?
    fi
fi
if [[ "$cmd" == *'mktemp -d -p'* ]]; then
    # The fixture root is already private and unpredictable; stand in for the
    # target's per-run XDG_RUNTIME_DIR workspace.
    printf '%s\n' "$FAKE_TARGET"
    exit 0
fi
if [ "$cmd" = "true" ]; then
    [ "${FAKE_SSH_FAIL:-0}" = "1" ] && exit 255
    exit 0
fi
if [[ "$cmd" == *nohup*--test-only-autostart* ]]; then
    [[ "${FAKE_DISPLAY_LAUNCH_FAIL:-0}" == 1 ]] && exit 41
    cmd="${cmd//\/tmp\/aa-disp.in/$FAKE_TARGET/aa-disp.in}"
    cmd="${cmd//\/tmp\/aa-wired-receiver.log/$FAKE_TARGET/aa-wired-receiver.log}"
    cmd="${cmd//\/tmp\/aa-wired-display.log/$FAKE_TARGET/aa-wired-display.log}"
    # Execute the launch shell/redirections, validating the actual display CLI
    # and FIFO stdin rather than accepting any command containing 'nohup'.
    bash -euc 'nohup() {
        [[ "$#" == 3 && "$2" == --test-only-autostart && "$3" == --test-only-control-stdin ]]
        [[ -p /dev/stdin && "${FAKE_CONTROL_READY:-1}" == 1 ]]
        touch "$FAKE_TARGET/control-ready"
        return "${FAKE_DISPLAY_EXIT:-0}"
    }; export -f nohup; '"$cmd"'; wait' >/dev/null
    if [[ "${FAKE_DISPLAY_EXIT_MISSING:-0}" == 1 ]]; then
        rm -f "$FAKE_TARGET/aa-wired-display.exit"
    fi
    echo 4343
    exit 0
fi
if [[ "$cmd" == *aa-disp.in* ]]; then
    [[ -f "$FAKE_TARGET/control-ready" && -p "$FAKE_TARGET/aa-disp.in" ]] || exit 97
    cmd="${cmd//\/tmp\/aa-disp.in/$FAKE_TARGET/aa-disp.in}"
    cmd="${cmd//\/tmp\/aa-wired-receiver.log/$FAKE_TARGET/aa-wired-receiver.log}"
    cmd="${cmd//\/tmp\/aa-wired-display.log/$FAKE_TARGET/aa-wired-display.log}"
    # Keep a real FIFO reader open, then execute the exact remote writes/grep.
    # The status grep consumes the request before producing the fixture reply.
    bash -euc 'exec 9<>"$FAKE_TARGET/aa-disp.in"
        grep() {
            IFS= read -r -t 0.1 -u 9 request
            [[ "$request" == status || "$request" == "status "* ]]
            # The display echoes the request id (#90 review 4); FAKE_STATUS_UNCORRELATED
            # models a reply that is not this request'"'"'s (an older status line).
            id="${request#status}"; id="${id# }"
            [[ "${FAKE_STATUS_UNCORRELATED:-0}" != 1 ]] || id="older"
            printf "{\"event\":\"status\",\"frames_presented\":3,\"frames_painted\":%s,\"render_ok\":%s,\"request\":\"%s\"}\n" \
                "${FAKE_FRAMES_PAINTED:-3}" "${FAKE_RENDER_OK:-true}" "$id" > "$FAKE_TARGET/aa-wired-display.log"
            command grep "$@"
        }
        '"$cmd"'
        if IFS= read -r -t 0.01 -u 9 press; then
            IFS= read -r -t 0.1 -u 9 release
            [[ "$press" == "key a press" && "$release" == "key a release" ]]
            command grep -q '\''"event":"active"'\'' "$FAKE_LOG_ROOT/receiver.log"
            count=0
            [[ -f "$FAKE_LOG_ROOT/keys" ]] && count="$(cat "$FAKE_LOG_ROOT/keys")"
            printf "%s" "$((count + 1))" > "$FAKE_LOG_ROOT/keys"
        fi'
    exit $?
fi
if [[ "$cmd" == *grep* ]]; then
    sleep "${FAKE_PROBE_DELAY_S:-0}"
    counter="$FAKE_LOG_ROOT/polls"
    count=0
    [[ -f "$counter" ]] && count="$(cat "$counter")"
    printf '%s' "$((count + 1))" > "$counter"
    log="$FAKE_LOG_ROOT/receiver.log"
    : > "$log"
    if ((count >= ${FAKE_DELAY_POLLS:-0})); then
        [[ "${FAKE_ACTIVE:-1}" == 1 ]] && printf '%s\n' '{"event":"active"}' >> "$log"
        [[ "${FAKE_OBS_VIDEO:-1}" == 1 ]] && printf '%s\n' '{"event":"video_sent"}' >> "$log"
        [[ "${FAKE_OBS_AUDIO:-1}" == 1 ]] && printf '%s\n' '{"event":"audio_chunks"}' >> "$log"
        if [[ "${FAKE_FINAL_MEDIA_TIMING:-0}" == 1 || ( "${FAKE_OBS_AUDIO:-1}" == 1 && "${FAKE_OBS_PUMP:-1}" == 1 ) ]]; then
            printf '%s\n' '{"event":"media_timing","audio_latency_ms":1,"av_sync_ms":1}' >> "$log"
        fi
        keys=0
        [[ -f "$FAKE_LOG_ROOT/keys" ]] && keys="$(cat "$FAKE_LOG_ROOT/keys")"
        if [[ "${FAKE_OBS_INPUT:-1}" == 1 ]] && ((keys >= ${FAKE_INPUT_AFTER_KEYS:-1})); then
            printf '%s\n' "{\"event\":\"input_forwarded\",\"ok\":\"${FAKE_INPUT_OK:-true}\"}" >> "$log"
        fi
    fi
    [[ -z "${FAKE_LOG_DROPS:-}" ]] || printf '%s\n' "$FAKE_LOG_DROPS" >> "$log"
    if [[ "${FAKE_NO_LOG_COMPLETE:-0}" != 1 ]]; then
        printf '%s\n' "${FAKE_LOG_COMPLETE:-{\"event\":\"log_complete\",\"runtime_dropped\":0,\"state_overflow\":0,\"media_rate_limited\":0,\"media_backpressure\":0,\"shutdown_dropped\":0,\"max_delivery_lag_ms\":1\}}" >> "$log"
    fi
    [[ -z "${FAKE_AFTER_COMPLETE:-}" ]] || printf '%s\n' "$FAKE_AFTER_COMPLETE" >> "$log"
    cmd="${cmd//\/tmp\/aa-wired-receiver.log/$log}"
    cmd="${cmd//"$FAKE_TARGET/aa-wired-receiver.log"/$log}"
    bash -c "$cmd"
    exit $?
fi
case "$cmd" in
    *idVendor*) printf '%s' "${FAKE_PHONE:-04e8:6860}"; exit 0 ;;
    *"/sys/class/drm"*) printf '%s' "${FAKE_DISPLAY:-connected}"; exit 0 ;;
    *xrandr*) printf '%s' "${FAKE_XRANDR-}"; exit "${FAKE_XRANDR_EXIT:-0}" ;;
    *pactl*|*pw-cli*) printf '%s' "${FAKE_SINK:-sink1}"; exit 0 ;;
    *70-android-auto-receiver.rules*) printf '%s' "${FAKE_POLICY:-installed}"; exit 0 ;;
    *nohup*) echo 4242; exit 0 ;;
    *busctl*) printf '%s' "${FAKE_STATE:-string \"projecting\"}"; exit 0 ;;
    *kill*)
        # A SIGTERMed display drains and ends its telemetry with
        # telemetry_complete (#90 review 4), unless the case says otherwise.
        if [[ "$cmd" == *"kill 4343"* && "${FAKE_NO_TELEMETRY_COMPLETE:-0}" != 1 ]]; then
            if [[ -n "${FAKE_REAL_DISPLAY_LOG:-}" ]]; then
                cat "$FAKE_REAL_DISPLAY_LOG" >> "$FAKE_TARGET/aa-wired-display.log"
            else
                printf '%s\n' '{"event":"telemetry_complete"}' >> "$FAKE_TARGET/aa-wired-display.log"
            fi
            # A second completion record (#90 review 5): the first was not terminal.
            [[ "${FAKE_TELEMETRY_COMPLETE_TWICE:-0}" != 1 ]] ||
                printf '%s\n' '{"event":"telemetry_complete"}' >> "$FAKE_TARGET/aa-wired-display.log"
        fi
        bash -c 'kill() { printf "kill %s\n" "$*" >> "$FAKE_SSH_LOG"; [[ "$1" != -0 ]]; }; '"$cmd"
        exit $? ;;
    *) exit 96 ;;
esac
"""


class LiveQaGates(unittest.TestCase):
    script = ""
    display = None

    def run_qa(self, readiness_only: bool, *, projection_timeout_ms: int = 300,
               **env: str) -> tuple[int, dict]:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shim = root / "ssh"
            shim.write_text(FAKE_SSH, encoding="utf-8")
            shim.chmod(0o755)
            out = root / "result.json"
            command = [str(self.script), "--out", str(out), "--projection-timeout-ms",
                       str(projection_timeout_ms)]
            if readiness_only:
                command.append("--readiness-only")
            else:
                command += ["--receiver", "/opt/aa/recv", "--display", "/opt/aa/disp"]
            run_env = dict(os.environ)
            run_env["PATH"] = f"{directory}:{run_env['PATH']}"
            run_env["FAKE_TARGET"] = directory
            run_env["FAKE_LOG_ROOT"] = directory
            run_env["FAKE_SSH_LOG"] = str(root / "ssh.log")
            run_env.update(env)
            result = subprocess.run(command, capture_output=True, text=True,
                                    timeout=TIMEOUT_S, env=run_env)
            document = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {}
            return result.returncode, document

    # ---- F5: exact DRM status matching ----
    def test_display_connected_passes_readiness(self):
        code, doc = self.run_qa(True, FAKE_DISPLAY="connected")
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["status"], "READY")

    def test_display_disconnected_fails_readiness(self):
        code, doc = self.run_qa(True, FAKE_DISPLAY="disconnected")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "display_disconnected")

    def test_display_card_prefixed_disconnected_fails(self):
        code, doc = self.run_qa(True, FAKE_DISPLAY="card0 disconnected")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["blocked_on"], "display_disconnected")

    def test_xrandr_connected_passes_when_drm_is_disconnected(self) -> None:
        # Given a stale NVIDIA DRM connector and a live X output.
        output = "DP-0 connected primary 1920x1080+0+0 (normal left inverted right x axis y axis)"
        # When the real readiness CLI probes the scripted target.
        code, doc = self.run_qa(True, FAKE_DISPLAY="disconnected", FAKE_XRANDR=output)
        # Then readiness passes without claiming projection or delivery.
        self.assertEqual((code, doc["status"], doc["blocked_on"]), (0, "READY", ""))
        self.assertFalse(any(value for key, value in doc["observables"].items()
                             if key != "startup_budget_ms"))

    def test_xrandr_nonpositive_or_failed_probe_stays_blocked(self) -> None:
        # Given no positive DRM evidence and empty, negative, malformed, or failed X probes.
        for output, exit_code in (("", "0"), ("DP-0 disconnected", "0"),
                                  ("DP-0 connectedness", "0"), ("connected DP-0", "0"),
                                  ("", "1"), ("", "127"), ("DP-0 connected 1920x1080+0+0", "1")):
            with self.subTest(output=output, exit_code=exit_code):
                # When readiness runs with the probe's actual stdout and exit status.
                code, doc = self.run_qa(True, FAKE_DISPLAY="disconnected",
                                       FAKE_XRANDR=output, FAKE_XRANDR_EXIT=exit_code)
                # Then the existing fail-closed display verdict remains intact.
                self.assertEqual((code, doc["status"], doc["blocked_on"]),
                                 (3, "BLOCKED", "display_disconnected"))

    # ---- F3: session activation + observable gates ----
    def test_all_observables_pass(self):
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_AUDIO="1", FAKE_OBS_INPUT="1")
        self.assertEqual(code, 0, doc)
        self.assertEqual(doc["status"], "PASS")
        obs = doc["observables"]
        self.assertTrue(obs["projection_reached"] and obs["video_present"]
                        and obs["audio_present"] and obs["input_evidence"])

    def test_real_default_display_completion_passes_wired_gate(self):
        if self.display is None:
            self.skipTest("pass the built aa-dummy-display path to enable this test")
        with tempfile.TemporaryDirectory(prefix="aa-display-log-") as directory:
            root = Path(directory)
            env = dict(os.environ, QT_QPA_PLATFORM="offscreen", XDG_RUNTIME_DIR=directory,
                       PULSE_SERVER="/nonexistent", PIPEWIRE_REMOTE="/nonexistent")
            result = subprocess.run(
                ["dbus-run-session", "--", self.display, "--test-only-control-stdin",
                 "--video-socket", str(root / "video.sock"), "--input-socket", str(root / "input.sock")],
                env=env, input="quit\n", capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            log = root / "display.log"
            log.write_text(result.stdout, encoding="utf-8")
            code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                    FAKE_REAL_DISPLAY_LOG=str(log))
            self.assertEqual((code, doc["status"]), (0, "PASS"), doc)
            self.assertEqual(result.stdout.splitlines()[-1], '{"event":"telemetry_complete"}')

    def complete(self, **counts: int) -> str:
        record = {"event": "log_complete", "runtime_dropped": 0, "state_overflow": 0,
                  "media_rate_limited": 0, "media_backpressure": 0, "shutdown_dropped": 0,
                  "max_delivery_lag_ms": 1}
        record.update(counts)
        return json.dumps(record, separators=(",", ":"))

    def test_pass_requires_the_receiver_log_completion_proof(self) -> None:
        # Given: every observable seen, but the receiver never proved its log
        # complete (logger timeout, KILL at teardown) (#90 review).
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_STATE='string "projecting"', FAKE_NO_LOG_COMPLETE="1")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "receiver_log_incomplete")

    def test_missing_observable_with_lost_records_is_blocked_not_failed(self) -> None:
        for counts in ({"runtime_dropped": 2}, {"media_backpressure": 1},
                       {"runtime_dropped": 1, "state_overflow": 1}, {"max_delivery_lag_ms": 900}):
            with self.subTest(**counts):
                code, doc = self.run_qa(False, FAKE_OBS_INPUT="0",
                                        FAKE_LOG_COMPLETE=self.complete(**counts))
                self.assertEqual(code, 3, doc)
                self.assertEqual(doc["blocked_on"], "receiver_log_lost_or_late")

    def test_missing_observable_with_a_clean_log_is_a_confirmed_failure(self) -> None:
        code, doc = self.run_qa(False, FAKE_OBS_INPUT="0")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")

    def test_reported_loss_or_lag_blocks_a_pass(self) -> None:
        # #90 review 4 probe: every observable seen, but the log reports state
        # overflow, media loss or 4 s of lag: the observables were timed by log
        # arrival, so the run is BLOCKED, never PASS.
        for counts in ({"runtime_dropped": 5}, {"runtime_dropped": 1, "state_overflow": 1},
                       {"media_backpressure": 1}, {"max_delivery_lag_ms": 4000},
                       {"runtime_dropped": 2, "state_overflow": 2, "media_rate_limited": 3,
                        "max_delivery_lag_ms": 4000}):
            with self.subTest(**counts):
                code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                        FAKE_STATE='string "projecting"',
                                        FAKE_LOG_COMPLETE=self.complete(**counts))
                self.assertEqual((code, doc["status"]), (3, "BLOCKED"), doc)
                self.assertEqual(doc["blocked_on"], "receiver_log_lost_or_late")

    def test_receiver_completion_record_must_be_terminal(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_STATE='string "projecting"', FAKE_AFTER_COMPLETE='{"event":"audio_chunks"}')
        self.assertEqual((code, doc["status"], doc["blocked_on"]), (3, "BLOCKED", "receiver_log_incomplete"), doc)

    def test_pass_requires_the_display_telemetry_completion_proof(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_STATE='string "projecting"', FAKE_NO_TELEMETRY_COMPLETE="1")
        self.assertEqual((code, doc["status"], doc["blocked_on"]), (3, "BLOCKED", "display_log_incomplete"), doc)

    def test_display_completion_record_must_be_single(self) -> None:
        # Two completion records, the last one terminal: the first was not.
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_STATE='string "projecting"', FAKE_TELEMETRY_COMPLETE_TWICE="1")
        self.assertEqual((code, doc["status"], doc["blocked_on"]), (3, "BLOCKED", "display_log_incomplete"), doc)

    # #90 review 5 P2: the display answered every status request with no
    # painted frames, and every receiver observable was seen: receiver log lag
    # or loss cannot downgrade that confirmed display failure.
    def test_display_failure_survives_receiver_log_lag(self) -> None:
        for counts in ({"max_delivery_lag_ms": 900}, {"media_backpressure": 1}):
            with self.subTest(**counts):
                # The budget lets audio and input arrive despite each status
                # request's wait: video is the only missing observable.
                code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                        FAKE_STATE='string "projecting"', FAKE_FRAMES_PAINTED="0",
                                        FAKE_LOG_COMPLETE=self.complete(**counts))
                self.assertEqual((code, doc["status"], doc["blocked_on"]),
                                 (4, "FAILED", "observable_missing"), doc)
                obs = doc["observables"]
                self.assertEqual((obs["video_present"], obs["audio_present"], obs["input_evidence"]),
                                 (False, True, True), obs)
        # But a missing video the display never answered for (its status
        # request waits for the receiver's video_sent record, or the reply was
        # not this request's) still rests on the receiver log: lag keeps it BLOCKED.
        for extra in ({"FAKE_OBS_VIDEO": "0"}, {"FAKE_STATUS_UNCORRELATED": "1"}):
            with self.subTest(**extra):
                code, doc = self.run_qa(False, FAKE_STATE='string "projecting"',
                                        FAKE_LOG_COMPLETE=self.complete(max_delivery_lag_ms=900), **extra)
                self.assertEqual((code, doc["status"], doc["blocked_on"]),
                                 (3, "BLOCKED", "receiver_log_lost_or_late"), doc)

    def test_status_reply_must_answer_this_request(self) -> None:
        # A status line that does not carry this request's id (an older line)
        # is not painted-frames evidence.
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_STATUS_UNCORRELATED="1")
        self.assertNotEqual(doc["status"], "PASS", doc)
        self.assertFalse(doc["observables"]["video_present"])

    def test_teardown_waits_for_the_logger_before_killing(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                        FAKE_STATE='string "projecting"', FAKE_SSH_LOG=str(log))
            logged = log.read_text(encoding="utf-8")
        self.assertIn("seq 1 100", logged)
        self.assertNotIn("seq 1 20)", logged)

    def test_failed_input_attempt_is_not_delivery(self) -> None:
        code, doc = self.run_qa(False, FAKE_INPUT_OK="false")
        self.assertEqual(code, 4, doc)
        self.assertFalse(doc["observables"]["input_evidence"])

    def test_video_requires_painted_frames_and_successful_render(self) -> None:
        # Given video_sent and presented frames, but no positive paint/render evidence.
        for frames, render in (("0", "true"), ("3", "false")):
            with self.subTest(frames=frames, render=render):
                # When the harness requests status over its real FIFO command.
                code, doc = self.run_qa(False, FAKE_FRAMES_PAINTED=frames,
                                       FAKE_RENDER_OK=render)
                # Then receiver-side video alone cannot qualify delivery.
                self.assertEqual((code, doc["status"], doc["blocked_on"]),
                                 (4, "FAILED", "observable_missing"))
                self.assertFalse(doc["observables"]["video_present"])

    def test_audio_chunks_without_successful_pump_is_failed(self) -> None:
        # Given successful delivery chunks but no media_timing measurement.
        # When the harness runs its normal delivery probes.
        code, doc = self.run_qa(False, FAKE_OBS_AUDIO="1", FAKE_OBS_PUMP="0")
        # Then chunks alone cannot satisfy both required audio observables.
        self.assertEqual((code, doc["status"], doc["blocked_on"]),
                         (4, "FAILED", "observable_missing"))
        self.assertFalse(doc["observables"]["audio_present"])

    def test_final_timing_after_failed_pump_without_chunks_is_failed(self) -> None:
        # Given a failed pump whose final timing export has no delivered chunks.
        # When all other delivery paths succeed through the normal CLI.
        # One full poll iteration must fit for the other observables to be seen.
        code, doc = self.run_qa(False, projection_timeout_ms=1500, FAKE_OBS_AUDIO="0",
                               FAKE_OBS_PUMP="0", FAKE_FINAL_MEDIA_TIMING="1")
        # Then timing alone must not produce the old false PASS.
        self.assertEqual((code, doc["status"], doc["blocked_on"]),
                         (4, "FAILED", "observable_missing"), doc)
        self.assertFalse(doc["observables"]["audio_present"])
        for observable in ("projection_reached", "video_present", "input_evidence"):
            self.assertTrue(doc["observables"][observable], doc)

    def test_audio_chunks_and_timing_qualify_delivery(self) -> None:
        # Given successful written frames and a periodic timing measurement.
        # When the normal CLI observes both records without a final export.
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                               FAKE_OBS_AUDIO="1", FAKE_OBS_PUMP="1",
                               FAKE_FINAL_MEDIA_TIMING="0")
        # Then real delivery still qualifies.
        self.assertEqual((code, doc["status"]), (0, "PASS"), doc)
        self.assertTrue(doc["observables"]["audio_present"])

    def test_control_channel_absent_cannot_qualify_input(self) -> None:
        # Given a display that never enables its test-only channel.
        # When the exact remote FIFO writes run without a control consumer.
        code, doc = self.run_qa(False, FAKE_CONTROL_READY="0")
        # Then no input delivery is invented by the SSH fixture.
        self.assertEqual((code, doc["status"]), (4, "FAILED"))
        self.assertFalse(doc["observables"]["input_evidence"])

    def test_fifo_launch_status_and_keys_retry_until_delivery(self) -> None:
        # Given input that succeeds only after a second key pair.
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            # When the normal harness launches and stimulates the display across
            # the two poll iterations this needs.
            code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                    FAKE_INPUT_AFTER_KEYS="2", FAKE_SSH_LOG=str(log))
            # Then the real FIFO/CLI contract was used, not an unconditional input marker.
            self.assertEqual((code, doc["status"]), (0, "PASS"), doc)
            commands = log.read_text(encoding="utf-8")
            self.assertIn("--test-only-autostart --test-only-control-stdin", commands)
            # The status request carries its id; the reply is matched by it.
            self.assertRegex(commands, r"printf 'status q[0-9]+r[0-9]+\\n' > /\S+/aa-disp\.in")
            self.assertRegex(commands, r"grep '\"request\":\"q[0-9]+r[0-9]+\"'")
            self.assertGreaterEqual(commands.count(r"printf 'key a press\nkey a release\n'"), 2)
            self.assertNotIn("/tmp/aa-disp.in", commands)

    def test_input_is_not_stimulated_before_active(self) -> None:
        # Given a projecting control service without an ACTIVE phone session.
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            # When delivery polling reaches its unchanged short test deadline.
            code, doc = self.run_qa(False, FAKE_ACTIVE="0", FAKE_SSH_LOG=str(log))
            # Then no premature key events or input delivery are claimed.
            self.assertEqual((code, doc["blocked_on"]), (4, "session_not_active"))
            self.assertNotIn("key a press", log.read_text(encoding="utf-8"))
            self.assertFalse(doc["observables"]["input_evidence"])

    def test_control_fixture_rejects_invalid_flag_or_non_fifo_stdin(self) -> None:
        # Given incorrect display CLI flags or a regular file in place of the FIFO.
        for flag, fifo in (("--test-only-control", True), ("", True),
                           ("--test-only-control-stdin", False)):
            with self.subTest(flag=flag, fifo=fifo), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                shim = root / "ssh"
                shim.write_text(FAKE_SSH, encoding="utf-8")
                env = dict(os.environ, FAKE_TARGET=directory)
                session = ('export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus; '
                           'export DISPLAY=:1;')
                setup = "mkfifo" if fifo else "touch"
                launch = (f"{setup} /tmp/aa-disp.in; nohup /opt/aa/disp --test-only-autostart "
                          f"{flag} <>/tmp/aa-disp.in > /tmp/aa-wired-display.log 2>&1 & echo $!")
                # When the same fixture executes launch redirection and a status request.
                subprocess.run(["bash", str(shim), session, launch], env=env,
                               capture_output=True, timeout=TIMEOUT_S, check=True)
                result = subprocess.run(
                    ["bash", str(shim), session, "printf 'status\n' > /tmp/aa-disp.in"],
                    env=env, capture_output=True, timeout=TIMEOUT_S,
                )
                # Then the invalid launch cannot manufacture control-channel evidence.
                self.assertEqual(result.returncode, 97)

    def test_delayed_streams_and_activation_are_polled(self) -> None:
        # This checks eventual evidence, not a 300 ms host scheduling budget.
        with tempfile.TemporaryDirectory() as directory:
            code, doc = self.run_qa(
                False, projection_timeout_ms=PASS_BUDGET_MS, FAKE_LOG_ROOT=directory,
                FAKE_DELAY_POLLS="4", FAKE_PROBE_DELAY_S="0.04",
            )
            self.assertEqual(code, 0, doc)
            self.assertEqual(doc["status"], "PASS")
            self.assertGreater(int((Path(directory) / "polls").read_text()), 4)

    def test_teardown_terminates_and_checks_both_target_pids(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                    FAKE_SSH_LOG=str(log))
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            for pid in (4242, 4343):
                self.assertIn(f"kill {pid}\n", logged)
                self.assertIn(f"kill -0 {pid}\n", logged)

    def test_second_launch_failure_still_cleans_receiver(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, _ = self.run_qa(False, FAKE_SSH_LOG=str(log), FAKE_DISPLAY_LAUNCH_FAIL="1")
            self.assertNotEqual(code, 0)
            self.assertIn("kill 4242\n", log.read_text(encoding="utf-8"))

    def test_projecting_without_active_session_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="0",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_AUDIO="1", FAKE_OBS_INPUT="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "session_not_active")

    def test_missing_video_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="0", FAKE_OBS_AUDIO="1", FAKE_OBS_INPUT="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["video_present"])

    def test_missing_audio_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_PUMP="0", FAKE_OBS_INPUT="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["audio_present"])

    def test_missing_input_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_AUDIO="1", FAKE_OBS_INPUT="0")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["input_evidence"])

    # ---- P2-G: real media evidence, not marker presence (pre-fix FAILs) ----
    def test_video_requires_painted_frames(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_PUMP="1", FAKE_OBS_INPUT="1",
                                FAKE_FRAMES_PAINTED="0")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["video_present"])

    def test_audio_chunks_without_pump_success_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_AUDIO="1", FAKE_OBS_INPUT="1",
                                FAKE_OBS_PUMP="0")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["audio_present"])

    def test_final_flush_timing_without_delivered_audio_is_failed(self) -> None:
        code, doc = self.run_qa(False, FAKE_OBS_AUDIO="0", FAKE_OBS_PUMP="1",
                               FAKE_FINAL_MEDIA_TIMING="1")
        self.assertEqual(code, 4, doc)
        self.assertFalse(doc["observables"]["audio_present"])

    def test_input_forwarded_without_ok_true_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_PUMP="1", FAKE_INPUT_ANY="1",
                                FAKE_OBS_INPUT="0")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "observable_missing")
        self.assertFalse(doc["observables"]["input_evidence"])

    def test_projecting_with_no_media_is_non_pass(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "projecting"', FAKE_ACTIVE="1",
                                FAKE_OBS_VIDEO="1", FAKE_OBS_AUDIO="1", FAKE_INPUT_ANY="1",
                                FAKE_OBS_INPUT="0", FAKE_OBS_PUMP="0", FAKE_FRAMES_PAINTED="0")
        self.assertEqual(code, 4, doc)
        self.assertNotEqual(doc["status"], "PASS")

    def test_target_pids_are_terminated_on_success_and_launch_failure(self) -> None:
        for failure in ("0", "1"):
            with self.subTest(launch_failure=failure), tempfile.TemporaryDirectory() as directory:
                target = Path(directory)
                for name in ("recv", "disp"):
                    program = target / name
                    program.write_text(
                        '#!/usr/bin/env bash\nset -euo pipefail\n'
                        'printf "%s\\n" "$$" > "${0}.actual-pid"\n'
                        'if [[ "$0" == */disp ]]; then\n'
                        '  [[ "$#" == 2 && "$1" == --test-only-autostart && "$2" == --test-only-control-stdin && -p /dev/stdin ]] || exit 2\n'
                        '  touch "$FAKE_TARGET/control-ready"\n'
                        # The shipped display drains its telemetry on SIGTERM.
                        '  trap \'kill "$!" 2>/dev/null; printf "%s\\n" "{\\"event\\":\\"telemetry_complete\\"}"; exit 0\' TERM\n'
                        '  sleep 60 & wait\n'
                        'fi\nexec sleep 60\n',
                        encoding="utf-8",
                    )
                    program.chmod(0o755)
                log = target / "commands.log"
                try:
                    code, doc = self.run_qa(
                        False, projection_timeout_ms=PASS_BUDGET_MS, FAKE_PROCESSES="1",
                        FAKE_TARGET=directory,
                        FAKE_LAUNCH_FAILURE=failure, FAKE_SSH_LOG=str(log),
                    )
                    self.assertEqual(code, 0 if failure == "0" else 55, doc)
                    self.assertTrue((target / "recv.actual-pid").exists())
                    for actual in target.glob("*.actual-pid"):
                        pid = int(actual.read_text(encoding="utf-8"))
                        proc = Path(f"/proc/{pid}/stat")
                        self.assertTrue(not proc.exists() or proc.read_text().split()[2] == "Z",
                                        f"target process {pid} survived teardown")
                    self.assertIn("kill -0", log.read_text(encoding="utf-8"))
                finally:
                    for actual in target.glob("*.actual-pid"):
                        pid = int(actual.read_text(encoding="utf-8"))
                        try:
                            os.kill(pid, signal.SIGKILL)
                        except ProcessLookupError:
                            continue

    def test_projection_not_reached_is_failed(self):
        code, doc = self.run_qa(False, FAKE_STATE='string "idle"')
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "session_not_active")

    # ---- missing prerequisites stay BLOCKED ----
    def test_absent_phone_is_blocked(self):
        code, doc = self.run_qa(True, FAKE_PHONE=":")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "phone_absent_on_port")

    def test_ssh_unreachable_is_blocked(self):
        code, doc = self.run_qa(True, FAKE_SSH_FAIL="1")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "ssh_unreachable")

    # ---- P3: remote args escaped, host/IP values never land raw ----
    def test_default_report_uses_private_xdg_runtime_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            runtime = root / "runtime"
            runtime.mkdir()
            shim = root / "ssh"
            shim.write_text(FAKE_SSH, encoding="utf-8")
            shim.chmod(0o755)
            env = dict(os.environ, PATH=f"{directory}:{os.environ['PATH']}",
                       XDG_RUNTIME_DIR=str(runtime), FAKE_TARGET=directory,
                       FAKE_LOG_ROOT=directory, FAKE_SSH_LOG=str(root / "ssh.log"))
            result = subprocess.run([str(self.script), "--readiness-only"],
                                    capture_output=True, text=True, timeout=TIMEOUT_S, env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            prefix = "wrote "
            line = next(line for line in result.stdout.splitlines() if line.startswith(prefix))
            output = Path(line[len(prefix):].split(" (status=", 1)[0])
            self.assertEqual(output.parent.parent, runtime)
            self.assertTrue(output.parent.name.startswith("aa-wired-live-qa."))
            self.assertEqual(output.parent.stat().st_mode & 0o777, 0o700)
            self.assertEqual(output.stat().st_mode & 0o777, 0o600)
            self.assertEqual(json.loads(output.read_text())["status"], "READY")

    def exercise_explicit_output(self, kind):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shim = root / "ssh"
            shim.write_text(FAKE_SSH, encoding="utf-8")
            shim.chmod(0o755)
            parent = root / "reports"
            parent.mkdir(mode=0o700)
            output = parent / "result.json"
            target = root / "sentinel"
            target.write_text("untouched", encoding="utf-8")
            if kind == "symlink":
                output.symlink_to(target)
            elif kind == "dangling-symlink":
                target.unlink()
                output.symlink_to(target)
            elif kind == "world-writable":
                parent.chmod(0o777)
            elif kind == "existing":
                output.write_text("untouched", encoding="utf-8")
            env = dict(os.environ, PATH=f"{directory}:{os.environ['PATH']}",
                       FAKE_TARGET=directory, FAKE_LOG_ROOT=directory,
                       FAKE_SSH_LOG=str(root / "ssh.log"))
            result = subprocess.run([str(self.script), "--readiness-only", "--out", str(output)],
                                    capture_output=True, text=True, timeout=TIMEOUT_S, env=env)
            if kind == "private":
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(json.loads(output.read_text())["status"], "READY")
                self.assertEqual(output.stat().st_mode & 0o777, 0o600)
            else:
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn(str(output), result.stderr)
                self.assertIn("Refusing report output", result.stderr)
                if kind in ("symlink", "dangling-symlink"):
                    self.assertTrue(output.is_symlink())
                elif kind == "existing":
                    self.assertEqual(output.read_text(), "untouched")
                else:
                    self.assertFalse(output.exists())
            if kind == "dangling-symlink":
                self.assertFalse(target.exists())
            else:
                self.assertEqual(target.read_text(), "untouched")

    def test_explicit_symlink_output_is_refused(self):
        self.exercise_explicit_output("symlink")

    def test_explicit_dangling_symlink_output_is_refused(self):
        self.exercise_explicit_output("dangling-symlink")

    def test_explicit_world_writable_parent_is_refused(self):
        self.exercise_explicit_output("world-writable")

    def test_explicit_private_output_works(self):
        self.exercise_explicit_output("private")

    def test_explicit_existing_output_is_not_overwritten(self):
        self.exercise_explicit_output("existing")

    def test_remote_args_are_shell_escaped(self):
        # remote() runs its command string through the TARGET shell: a
        # metacharacter in --port must arrive escaped (literal), never execute.
        raw = "1-2.1;echo INJECTED"
        escaped = r"1-2.1\;echo\ INJECTED"
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "ssh.log"
            code, doc = self.run_qa(True, FAKE_SSH_LOG=str(log), PORT=raw)
            self.assertEqual(code, 0, doc)
            logged = log.read_text(encoding="utf-8")
            self.assertIn(escaped, logged)
            self.assertNotIn(raw, logged)

    def test_host_never_written_raw_to_artifact(self):
        sentinel = "sentinel-host-xyz"
        code, doc = self.run_qa(True, HOST=sentinel)
        self.assertEqual(code, 0, doc)
        dumped = json.dumps(doc)
        self.assertNotIn(sentinel, dumped)
        self.assertTrue(doc.get("host"), doc)
        self.assertNotEqual(doc["host"], sentinel)

    # ---- #174: display exit code gate ----
    def test_nonzero_display_exit_after_telemetry_complete_is_failed(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_DISPLAY_EXIT="3")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "display_exit_3")

    def test_nonzero_display_exit_without_telemetry_complete_is_failed(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_DISPLAY_EXIT="3", FAKE_NO_TELEMETRY_COMPLETE="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "display_exit_3")

    def test_missing_display_exit_turns_pass_into_failed(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_DISPLAY_EXIT_MISSING="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "display_exit_missing")

    def test_missing_display_exit_does_not_override_blocked(self) -> None:
        code, doc = self.run_qa(False, projection_timeout_ms=PASS_BUDGET_MS,
                                FAKE_DISPLAY_EXIT_MISSING="1", FAKE_NO_TELEMETRY_COMPLETE="1")
        self.assertEqual(code, 3, doc)
        self.assertEqual(doc["status"], "BLOCKED")
        self.assertEqual(doc["blocked_on"], "display_log_incomplete")

    def test_early_display_crash_with_missing_video_and_log_is_failed_not_blocked(self) -> None:
        # #174 review P3: a confirmed nonzero display exit must be FAILED, never
        # BLOCKED on display_log_incomplete, even when video was never painted.
        code, doc = self.run_qa(False, projection_timeout_ms=300,
                                FAKE_OBS_VIDEO="0", FAKE_DISPLAY_EXIT="3",
                                FAKE_NO_TELEMETRY_COMPLETE="1")
        self.assertEqual(code, 4, doc)
        self.assertEqual(doc["status"], "FAILED")
        self.assertEqual(doc["blocked_on"], "display_exit_3")

    def test_real_display_supervisor_traps_term_and_gates_exit_status(self) -> None:
        # #174 review P3: supervisor owns the display child, forwards TERM so a
        # healthy display exits 0, publishes exit status before exiting, and fails
        # both an early crash (exit 3) and a shutdown exit 3 after telemetry_complete.
        start_descendants = (
            'bash -c \'sleep 60 & echo "$!" > "$FAKE_TARGET/grandchild.actual-pid"; wait\' &\n'
            'echo "$!" > "$FAKE_TARGET/child.actual-pid"\n'
            'while [[ ! -s "$FAKE_TARGET/grandchild.actual-pid" ]]; do sleep 0.01; done\n'
        )
        wedged = 'trap "" TERM\n' + start_descendants + 'wait\n'
        for label, disp_body, expect_code, expect_status, expect_reason in (
            ("graceful_term_exit_0",
             'trap \'printf "%s\\n" "{\\"event\\":\\"telemetry_complete\\"}"; exit 0\' TERM\n'
             + start_descendants + 'wait\n',
             0, "PASS", ""),
            ("shutdown_exit_3_after_complete",
             'trap \'printf "%s\\n" "{\\"event\\":\\"telemetry_complete\\"}"; exit 3\' TERM\n'
             + start_descendants + 'wait\n',
             4, "FAILED", "display_exit_3"),
            ("early_crash_exit_3",
             start_descendants + 'exit 3\n',
             4, "FAILED", "display_exit_3"),
            ("wedged_ignores_term_killed_not_orphaned",
             wedged,
             4, "FAILED", "display_exit_137"),
            ("teardown_escalates_when_supervisor_cannot_forward_term",
             wedged,
             3, "BLOCKED", "display_log_incomplete"),
            ("startup_term_before_child_assignment",
             'trap "exit 3" TERM\n' + start_descendants + 'wait\n',
             4, "FAILED", "display_exit_3"),
            ("term_interrupts_wait_after_display_is_reaped",
             'trap \'printf "%s\\n" "{\\"event\\":\\"telemetry_complete\\"}"; exit 0\' TERM\n'
             'while true; do sleep 0.05; done\n',
             0, "PASS", ""),
        ):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as directory:
                target = Path(directory)
                recv = target / "recv"
                recv.write_text('#!/usr/bin/env bash\nexec sleep 60\n', encoding="utf-8")
                recv.chmod(0o755)
                disp = target / "disp"
                disp.write_text(
                    '#!/usr/bin/env bash\nset -euo pipefail\n'
                    'printf "%s\\n" "$$" > "${0}.actual-pid"\n'
                    'touch "$FAKE_TARGET/control-ready"\n' + disp_body,
                    encoding="utf-8",
                )
                disp.chmod(0o755)
                try:
                    code, doc = self.run_qa(
                        False, projection_timeout_ms=PASS_BUDGET_MS, FAKE_PROCESSES="1",
                        FAKE_TARGET=directory, AA_DISPLAY_STOP_GRACE_STEPS="5",
                        FAKE_PAUSE_SUPERVISOR=str(int(label.startswith("teardown_escalates"))),
                        FAKE_STARTUP_TERM=str(int(label.startswith("startup_term"))),
                        FAKE_WAIT_RACE=str(int(label.startswith("term_interrupts"))),
                    )
                    if start_descendants in disp_body:
                        self.assertTrue((target / "grandchild.actual-pid").exists())
                    if label.startswith("term_interrupts"):
                        self.assertTrue((target / "interrupted-wait").exists())
                    if label.startswith("startup_term"):
                        self.assertTrue((target / "startup-term").exists())
                        self.assertTrue((target / "startup-exit-published").exists(),
                                        "the pending TERM needed a second signal from teardown")
                    for actual in target.glob("*.actual-pid"):
                        pid = int(actual.read_text(encoding="utf-8"))
                        proc = Path(f"/proc/{pid}/stat")
                        try:
                            state = proc.read_text().rsplit(")", 1)[1].split()[0]
                        except FileNotFoundError:
                            continue
                        self.assertEqual(state, "Z", f"display process {actual.name} ({pid}) was orphaned")
                    self.assertEqual(code, expect_code, doc)
                    self.assertEqual(doc["status"], expect_status, doc)
                    self.assertEqual(doc["blocked_on"], expect_reason, doc)
                finally:
                    for actual in target.glob("*.actual-pid"):
                        try:
                            os.kill(int(actual.read_text(encoding="utf-8")), signal.SIGKILL)
                        except ProcessLookupError:
                            pass


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: test_live_qa_gates.py <run-wired-live-qa.sh>")
    LiveQaGates.script = Path(sys.argv[1])
    if len(sys.argv) > 2:
        LiveQaGates.display = str(Path(sys.argv[2]).resolve())
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(LiveQaGates)
    sys.exit(not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful())
