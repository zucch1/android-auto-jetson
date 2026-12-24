#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_remote_stop.py
"""A stop reaches the collector on the far side of the ssh session (#137).

The fake pair: a stub ``ssh`` client that starts the "remote" command in its
own session (as sshd would: killing the client never signals it) and runs the
launcher's stop call, the real tools/perf/aa_remote_stop.sh, locally.
"""
from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(ROOT / "tools/wired-qa"))
import aa_drive_smoke as smoke  # noqa: E402
import aa_soak_chain as chain  # noqa: E402

LAUNCHER = ROOT / "tools/perf/aa-projection-perf.sh"
STOP = ROOT / "tools/perf/aa_remote_stop.sh"
COLLECTOR_DIR = ROOT / "tools/perf"
FAKE_RECEIVER = ROOT / "tests/perf/fixtures/wired_perf/fake_receiver.py"
PHONE = "TESTPHONE01"
A, B = "a" * 64, "b" * 64
RUN_LOGS = {
    "receiver.log": '{"event":"log_complete"}\n',
    "display.log": "display diagnostics\n",
    "receiver-pacing-fixture.jsonl": '{"event":"receiver_pacing"}\n',
    "display-pacing-fixture.jsonl": '{"event":"display_pacing"}\n',
}

SSH = r"""#!/usr/bin/env bash
# FAKE_SSH_IGNORE_TERM models an ssh client that ignores TERM (timeout -k then KILLs it).
[[ -n "${FAKE_SSH_IGNORE_TERM:-}" ]] && trap '' TERM
cmd="${@: -1}"
printf '%s\n' "$cmd" >> "$SSH_LOG"
case "$cmd" in
    *"python3 -"*)
        run_file="$(sed -n "s/.*--run-file '\([^']*\)'.*/\1/p" <<<"$cmd")"
        cat >/dev/null  # the collector source
        # The remote side: its own session, as under sshd.
        pacing=""
        [[ "$cmd" != *" --video-pacing"* ]] || pacing=1
        FAKE_VIDEO_PACING="$pacing" setsid "$FAKE_REMOTE" "$run_file" </dev/null &
        wait "$!"
        exit $? ;;
    "bash -s -- "*) eval "$cmd"; exit $? ;;
    *"stat -f -c %T /dev/shm"*) printf '%s\n' "${FAKE_LIVE_RAM-tmpfs 4000000 6000000}"; exit 0 ;;
    "test -d "*"printf 'end"*)
        [[ "${FAKE_LOG_EXPORT:-}" != unreachable ]] || exit 255
        state_dir="$(sed -n "s/.*--state-dir '\([^']*\)'.*/\1/p" "$SSH_LOG" | head -1)"
        [[ -n "$state_dir" && "$cmd" == *"'$state_dir'"* ]] || exit 1
        target="$FAKE_REMOTE_MARKS/../target-logs"
        case "${FAKE_LOG_EXPORT:-}" in
            paused)
                touch "$FAKE_REMOTE_MARKS/copy_started"
                until [[ -e "$FAKE_REMOTE_MARKS/resume_copy" ]]; do sleep 0.05; done ;;
            timeout)
                printf 'display.log 100\npartial'
                sleep 60 ;;
        esac
        # Run the real remote protocol with an isolated destination.
        rm() {
            if [[ -n "${FAKE_LOCAL_LOG:-}" ]]; then
                cmp "$target/receiver.log" "$FAKE_LOCAL_LOG" || return 1
                for dir in "${FAKE_LOCAL_LOG%-receiver.log}"-*-logs; do
                    diff -r "$target" "$dir" || return 1
                done
            fi
            if [[ -n "${FAKE_LOCAL_LOG_DIR:-}" ]]; then
                diff -r "$target" "$FAKE_LOCAL_LOG_DIR" || return 1
            fi
            [[ "${FAKE_LOG_EXPORT:-}" != retire-failed ]] || return 10
            command rm "$@"
        }
        eval "${cmd//"$state_dir"/"$target"}"; exit $? ;;
    *sha256sum*aa-wired-receiver*|*sha256sum*aa-wireless-receiver*) printf '%s  r\n' "$HASH_A"; exit 0 ;;
    *sha256sum*aa-dummy-display*) printf '%s  d\n' "$HASH_B"; exit 0 ;;
    *"adb devices -l"*) printf 'List of devices attached\n%s device usb:1-2.1 model:FAKE\n' "$PHONE"; exit 0 ;;
    *xrandr* | *drm*) printf 'connected\n'; exit 0 ;;
    *pactl* | *pw-cli*) printf '0\tfake\tPipeWire\n'; exit 0 ;;
esac
exit 0
"""
# The remote collector: records its run like the real one, and on TERM cleans
# up for 1 s (or hangs, FAKE_REMOTE_MODE=hung) before acknowledging.
REMOTE = r"""#!/usr/bin/env python3
import os, signal, subprocess, sys, time
run_file, marks, mode = sys.argv[1], os.environ["FAKE_REMOTE_MARKS"], os.environ["FAKE_REMOTE_MODE"]
start = open(f"/proc/{os.getpid()}/stat").read().rsplit(")", 1)[1].split()[19]
try:
    os.setpgid(0, 0)  # as the real collector: lead its own group
except PermissionError:
    pass
if run_file:  # (a launcher without --run-file still starts the remote side)
    fd = os.open(run_file, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w") as out:
        out.write(f"collector {os.getpid()} {start}\ngroup {os.getpgid(0)} {os.getsid(0)}\n"
                  "phone TESTPHONE01\nmedia_package org.example.player\n")
def mark(name):
    open(os.path.join(marks, name), "w").write(str(os.getpid()))
def finish():
    mark("restored")
    directory = os.path.join(marks, "../target-logs")
    os.makedirs(directory, exist_ok=True)
    if os.environ.get("FAKE_LOG_EXPORT") != "missing":
        with open(os.path.join(directory, "receiver.log"), "w") as log:
            log.write('{"event":"log_complete"}\n')
    with open(os.path.join(directory, "display.log"), "w") as log:
        log.write("display diagnostics\n")
    if os.environ.get("FAKE_VIDEO_PACING"):
        for kind in ("receiver", "display"):
            with open(os.path.join(directory, f"{kind}-pacing-fixture.jsonl"), "w") as log:
                log.write('{"event":"' + kind + '_pacing"}\n')
    if os.environ.get("FAKE_LOG_EXPORT") == "unsupported":
        # An unexpected entry can appear after a valid file in the stream.
        os.mkdir(os.path.join(directory, "z-unsupported"))
    if run_file:
        # As the real collector: the cleanup report, then the acknowledgement.
        report = os.environ.get("FAKE_REMOTE_CLEANUP", "")
        if os.environ.get("FAKE_REMOTE_NO_REPORT") != "1":
            with open(run_file + ".cleanup", "w") as out:
                out.write(report + "\n" if report else "")
        os.unlink(run_file)

def on_term(*_):
    mark("cleanup_began")
    if mode == "hung":
        while True:
            time.sleep(1)
    time.sleep(1)
    finish()
    sys.exit(3)

if mode == "finished":
    finish()
    sys.exit(0)

if mode == "adb-stall":
    # The measurement ends; the cleanup's adb command then stalls far past the
    # cleanup budget, and the stalled collector ignores TERM meanwhile.
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    subprocess.run(["adb", "-s", "TESTPHONE01", "shell", "am", "start", "-d", "fixture",
                    "-n", "org.example.player/.Play"], check=True)  # the setup: player playing
    mark("started")
    time.sleep(1)
    mark("cleanup_began")
    if os.environ.get("FAKE_ADB_STALL_FILE"):  # from now on every adb call hangs
        open(os.environ["FAKE_ADB_STALL_FILE"], "w").close()
    child = subprocess.Popen(["sleep", "300"])  # the stalled adb command, in our group
    open(os.path.join(marks, "adb_child"), "w").write(str(child.pid))
    child.wait()
    sys.exit(0)
signal.signal(signal.SIGTERM, on_term)
mark("started")
time.sleep(300)
"""
# The fake phone (media player state, pidof, USB re-enumeration after setFunctions).
ADB = (ROOT / "tests/perf/fixtures/wired_perf/fake_phone_adb.sh").read_text()


def alive(pid: int) -> bool:
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except (OSError, IndexError):
        return False
    return state != "Z"


def wait_for(predicate, seconds: float = 30.0) -> bool:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.05)
    return predicate()


def stubs(root: Path) -> Path:
    bin_dir = root / "bin"
    bin_dir.mkdir()
    for name, body in (("ssh", SSH), ("fake-remote", REMOTE), ("adb", ADB)):
        (bin_dir / name).write_text(body)
        (bin_dir / name).chmod(0o755)
    return bin_dir


def assert_ram_warning(output: str) -> None:
    """Logs left on the target: where, that they hold RAM, how to save and remove them."""
    warning = next((line for line in output.splitlines() if "hold the target's RAM" in line), "")
    path = re.search(r"logs left at fake\.local:(/dev/shm/aa-perf-run-[0-9a-f]+-logs) ", warning)
    assert path and re.search(r"about \d+ MB", warning), output
    assert f"scp -rp 'fake.local:{path[1]}' ." in warning, output
    assert f"ssh 'fake.local' rm -rf -- '{path[1]}'" in warning, output


def stop_launcher_mid_stage(mode: str, ack_seconds: str = "30", **extra_env: str) -> dict:
    with tempfile.TemporaryDirectory(prefix="remote-stop-") as directory:
        root = Path(directory)
        bin_dir = stubs(root)
        marks = root / "marks"
        marks.mkdir()
        smoke_record = root / "smoke.json"
        smoke_record.write_text(json.dumps({
            "schema": smoke.SCHEMA, "verdict": "PASS", "display_exit": 0, "duration_s": 600, "video_profiles": None,
            "finished_utc": datetime.now(timezone.utc).isoformat(), "phone_serial": PHONE,
            "configuration": dict(smoke.DEFAULT_CONFIGURATION),
            "binaries": {"receiver": {"sha256": A}, "display": {"sha256": B}}}))
        env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local", "AA_DISPLAY": ":0",
               "SSH_LOG": str(root / "ssh.log"), "FAKE_REMOTE": str(bin_dir / "fake-remote"),
               "FAKE_REMOTE_MARKS": str(marks), "FAKE_REMOTE_MODE": mode,
               "FAKE_ADB_LOG": str(root / "adb.log"), "HASH_A": A, "HASH_B": B, "PHONE": PHONE,
               "AA_REMOTE_STOP_ACK_S": ack_seconds, **extra_env}
        stage_logs = root / "stage-1800s-logs"
        stage_logs.mkdir(mode=0o700)
        env["SOAK_STATE_DIR"] = str(stage_logs)
        env["FAKE_LOCAL_LOG_DIR"] = str(stage_logs)
        launcher = subprocess.Popen(
            ["bash", str(LAUNCHER), "--mode", "wired", "--duration", "1800s", "--video-pacing",
             "--out", str(root / "out.json"), "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play", "--phone-serial", PHONE,
             "--drive-smoke", str(smoke_record)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
            start_new_session=True)
        remote_pid = None
        try:
            assert wait_for(lambda: (marks / "started").exists()), "the remote collector never started"
            remote_pid = int((marks / "started").read_text())
            command = next(line for line in (root / "ssh.log").read_text().splitlines()
                           if "python3 -" in line)
            run_file = command.split("--run-file '")[1].split("'")[0] if "--run-file '" in command else None
            # When the chain stops the stage's local process group.
            started = time.monotonic()
            with patch.object(chain, "STOP_GRACE_S", 60.0):
                outcome = chain.stop_group(launcher)
            output = launcher.stdout.read()
            time.sleep(0.5)  # a remote side that survived the stop is still alive now
            receiver_log = stage_logs / "receiver.log"
            return {"outcome": outcome, "rc": launcher.returncode, "output": output,
                    "receiver_log": receiver_log.read_text() if receiver_log.exists() else None,
                    "elapsed": time.monotonic() - started,
                    "logs": {f.name: f.read_text() for f in stage_logs.iterdir()},
                    "target_ram_held": (root / "target-logs").exists(),
                    "remote_alive": alive(remote_pid), "run_file": run_file,
                    "run_file_left": run_file is not None and Path(run_file).exists(),
                    "marks": sorted(path.name for path in marks.iterdir()),
                    "adb": (root / "adb.log").read_text().splitlines()
                    if (root / "adb.log").exists() else [],
                    "ssh": (root / "ssh.log").read_text().splitlines()}
        finally:
            if launcher.poll() is None:
                os.killpg(launcher.pid, signal.SIGKILL)
                launcher.wait()
            if remote_pid is not None and alive(remote_pid):
                os.kill(remote_pid, signal.SIGKILL)


def test_a_chain_stop_reaches_the_remote_collector_and_waits_for_its_cleanup() -> None:
    # Given a stage whose collector runs on the far side of an ssh session.
    seen = stop_launcher_mid_stage("clean")
    # Then the stop was sent over its own ssh, the remote collector ran its
    # whole cleanup (1 s) and acknowledged, before the stage group was gone.
    assert not seen["remote_alive"], ("the remote collector survived the stop", seen)
    assert seen["marks"] == ["cleanup_began", "restored", "started"], seen
    assert "remote-stop: acknowledged" in seen["output"], seen["output"]
    assert seen["run_file"] is not None and not seen["run_file_left"], seen
    assert seen["outcome"] == "terminated" and seen["rc"] == 143, seen
    assert seen["elapsed"] >= 1.0, seen
    assert any(line.startswith("bash -s -- '/tmp/aa-perf-run-") for line in seen["ssh"]), seen["ssh"]
    assert seen["adb"] == [], "the collector restored the phone itself; no fallback restore"
    assert seen["receiver_log"] == '{"event":"log_complete"}\n', seen
    assert seen["logs"] == RUN_LOGS, seen
    assert not seen["target_ram_held"], seen
    assert "hold the target's RAM" not in seen["output"], seen


def test_a_hung_remote_collector_is_killed_and_the_phone_restored_anyway() -> None:
    # Given a remote collector that hangs in its cleanup (no acknowledgement).
    seen = stop_launcher_mid_stage("hung", ack_seconds="2")
    # Then the fallback KILLs it and restores the phone directly.
    assert not seen["remote_alive"], ("the remote collector survived the stop", seen)
    assert "remote-stop: forced" in seen["output"], seen["output"]
    assert seen["run_file"] is not None and not seen["run_file_left"], seen
    assert "restored" not in seen["marks"] and "cleanup_began" in seen["marks"], seen
    # Media force-stopped and verified first, the USB switch last.
    assert seen["adb"] == [f"-s {PHONE} shell am force-stop org.example.player",
                           f"-s {PHONE} shell pidof org.example.player",
                           f"-s {PHONE} shell pidof org.example.player",
                           f"-s {PHONE} shell svc usb setFunctions mtp"], seen["adb"]
    assert seen["outcome"] == "terminated" and seen["rc"] == 143, seen


def short_budget_launcher(root: Path, stop_budgets: bool = False) -> Path:
    """A copy of the launcher (and the tools it runs) whose three collector
    budgets are seconds, not minutes: only those lines differ. With
    ``stop_budgets`` the remote stop's budgets are shortened the same way."""
    tools = root / "tools"
    shutil.copytree(ROOT / "tools/perf", tools / "perf", ignore=shutil.ignore_patterns("__pycache__"))
    shutil.copytree(ROOT / "tools/wired-qa", tools / "wired-qa", ignore=shutil.ignore_patterns("__pycache__"))
    launcher = tools / "perf/aa-projection-perf.sh"
    text = launcher.read_text()
    for line, short in (("COLLECTOR_STARTUP_BUDGET_S=180", "COLLECTOR_STARTUP_BUDGET_S=2"),
                        ("COLLECTOR_MEASUREMENT_SLACK_S=30", "COLLECTOR_MEASUREMENT_SLACK_S=0"),
                        ("COLLECTOR_CLEANUP_BUDGET_S=240", "COLLECTOR_CLEANUP_BUDGET_S=2")):
        assert text.count(line + "\n") == 1, line
        text = text.replace(line + "\n", short + "\n")
    launcher.write_text(text)
    if stop_budgets:
        stop = tools / "perf/aa_remote_stop.sh"
        text = stop.read_text()
        for line, short in (("ADB_COMMAND_S=15 ", "ADB_COMMAND_S=2 "), ("GROUP_WAIT_S=10 ", "GROUP_WAIT_S=2 "),
                            ("RESTORE_BUDGET_S=85 ", "RESTORE_BUDGET_S=20 ")):
            assert text.count(line) == 1, line
            text = text.replace(line, short)
        stop.write_text(text)
    return launcher


def run_launcher_past_its_budget(mode: str, stop_budgets: bool = False, **extra_env: str) -> dict:
    """Run a 1 s stage whose remote collector outlives the (shortened) ssh bound."""
    with tempfile.TemporaryDirectory(prefix="remote-stop-timeout-") as directory:
        root = Path(directory)
        bin_dir = stubs(root)
        marks = root / "marks"
        marks.mkdir()
        launcher_path = short_budget_launcher(root, stop_budgets)
        if "FAKE_ADB_STALL_FILE" in extra_env:
            extra_env = {**extra_env, "FAKE_ADB_STALL_FILE": str(root / extra_env["FAKE_ADB_STALL_FILE"])}
        stop_limit = int(subprocess.run(
            ["bash", str(launcher_path.parent / "aa_remote_stop.sh"), "--worst-case",
             extra_env.get("AA_REMOTE_STOP_ACK_S", "2"), "0"],
            capture_output=True, text=True, check=True).stdout) + 15
        smoke_record = root / "smoke.json"
        smoke_record.write_text(json.dumps({
            "schema": smoke.SCHEMA, "verdict": "PASS", "display_exit": 0, "duration_s": 600, "video_profiles": None,
            "finished_utc": datetime.now(timezone.utc).isoformat(), "phone_serial": PHONE,
            "configuration": dict(smoke.DEFAULT_CONFIGURATION),
            "binaries": {"receiver": {"sha256": A}, "display": {"sha256": B}}}))
        env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local", "AA_DISPLAY": ":0",
               "SSH_LOG": str(root / "ssh.log"), "FAKE_REMOTE": str(bin_dir / "fake-remote"),
               "FAKE_REMOTE_MARKS": str(marks), "FAKE_REMOTE_MODE": mode,
               "FAKE_ADB_LOG": str(root / "adb.log"), "HASH_A": A, "HASH_B": B, "PHONE": PHONE,
               "AA_REMOTE_STOP_ACK_S": "2", **extra_env}
        started = time.monotonic()
        run = subprocess.run(
            ["bash", str(launcher_path), "--mode", "wired", "--duration", "1s",
             "--out", str(root / "out.json"), "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play", "--phone-serial", PHONE,
             "--drive-smoke", str(smoke_record)],
            capture_output=True, text=True, env=env, timeout=180)
        elapsed = time.monotonic() - started
        remote_pid = int((marks / "started").read_text()) if (marks / "started").exists() else None
        adb_child = int((marks / "adb_child").read_text()) if (marks / "adb_child").exists() else None
        receiver_log = root / "out-receiver.log"
        seen = {"rc": run.returncode, "output": run.stdout + run.stderr, "elapsed": elapsed,
                "receiver_log": receiver_log.read_text() if receiver_log.exists() else None,
                "stop_limit": stop_limit,
                "remote_alive": remote_pid is not None and alive(remote_pid),
                "adb_child_alive": adb_child is not None and alive(adb_child),
                "marks": sorted(path.name for path in marks.iterdir()),
                "result": json.loads((root / "out.json").read_text()) if (root / "out.json").exists() else None,
                "adb": (root / "adb.log").read_text().splitlines() if (root / "adb.log").exists() else []}
        for pid in (remote_pid, adb_child):
            if pid is not None and alive(pid):
                os.kill(pid, signal.SIGKILL)
        return seen


def test_a_collector_timeout_runs_the_remote_stop() -> None:
    # Given a remote collector still running when the ssh bound expires (exit 124).
    seen = run_launcher_past_its_budget("clean")
    assert seen["receiver_log"] == '{"event":"log_complete"}\n', seen
    # Then the launcher stopped it on the target and confirmed its cleanup, and
    # the stage is BLOCKED collector_timeout (never collector_failed, never PASS).
    assert "the ssh bound of 5 s expired" in seen["output"], seen["output"]
    assert "remote-stop: acknowledged" in seen["output"], seen["output"]
    assert not seen["remote_alive"] and "restored" in seen["marks"], seen
    assert seen["rc"] == 3 and seen["result"]["blocked_on"] == "collector_timeout", seen


def test_a_term_resistant_ssh_past_its_bound_is_still_a_collector_timeout() -> None:
    # Given an ssh client that ignores TERM, so timeout's KILL grace expires (exit 137).
    seen = run_launcher_past_its_budget("clean", FAKE_SSH_IGNORE_TERM="1")
    # Then it is classified as the ssh bound expiring, and the target is still cleaned up.
    assert "the ssh bound of 5 s expired" in seen["output"], seen["output"]
    assert "remote-stop: acknowledged" in seen["output"], seen["output"]
    assert not seen["remote_alive"] and "restored" in seen["marks"], seen
    assert seen["rc"] == 3 and seen["result"]["blocked_on"] == "collector_timeout", seen


def test_an_adb_cleanup_stall_past_the_budget_is_killed_and_the_phone_restored() -> None:
    # Given a collector whose cleanup adb command stalls past the cleanup budget
    # (shortened stop budgets; production budgets are covered by
    # test_every_adb_call_stalling_still_restores_usb_and_reports_within_the_limit).
    seen = run_launcher_past_its_budget("adb-stall", stop_budgets=True)
    # Then the remote stop's fallback killed the collector's group, the stalled
    # adb command with it, and restored the phone itself in order.
    assert "remote-stop: forced" in seen["output"], seen["output"]
    assert not seen["remote_alive"] and not seen["adb_child_alive"], seen
    assert seen["adb"][1:] == [f"-s {PHONE} shell am force-stop org.example.player",
                               f"-s {PHONE} shell pidof org.example.player",
                               f"-s {PHONE} shell pidof org.example.player",
                               f"-s {PHONE} shell svc usb setFunctions mtp"], seen["adb"]
    assert seen["rc"] == 3 and seen["result"]["blocked_on"] == "collector_timeout", seen
    # And when that restore cannot be confirmed, the result says so.
    seen = run_launcher_past_its_budget("adb-stall", stop_budgets=True, FAKE_ADB_STUCK="org.example.player")
    assert "remote-stop: failed: forced: media_stop_unverified" in seen["output"], seen["output"]
    assert seen["result"]["blocked_on"] == "collector_timeout,remote_cleanup_unconfirmed", seen["result"]


def test_an_acknowledged_stop_relays_the_collectors_cleanup_failures() -> None:
    # Given a collector whose own restore could not verify the media stop.
    seen = stop_launcher_mid_stage("clean", FAKE_REMOTE_CLEANUP="media_stop_unverified: x")
    # Then the stop is not reported clean: named, rc 1, and the launcher says so.
    assert ("remote-stop: failed: acknowledged with cleanup failures: media_stop_unverified: x"
            in seen["output"]), seen["output"]
    assert "the remote stop reported a failure (rc 1)" in seen["output"], seen["output"]
    assert not seen["remote_alive"] and seen["rc"] == 143, seen
    assert seen["target_ram_held"] and "stop unconfirmed" in seen["output"], seen
    assert_ram_warning(seen["output"])
    # A collector that acknowledges without any cleanup report is not clean either.
    seen = stop_launcher_mid_stage("clean", FAKE_REMOTE_NO_REPORT="1")
    assert "cleanup_not_reported" in seen["output"], seen["output"]


DIAGNOSTIC_OPTIONS = ("--diagnostic-timing", "--audio-max-unacked", "7", "--video-max-unacked", "8")


def finished_stage(root: Path, export: str = "", *, wireless: bool = False,
                   pacing: bool = False, duration: str = "1s", **extra_env: str) -> subprocess.Popen:
    bin_dir = stubs(root)
    marks = root / "marks"
    marks.mkdir()
    smoke_record = root / "smoke.json"
    record = {
        "schema": smoke.SCHEMA, "verdict": "PASS", "display_exit": 0,
        "duration_s": 600, "video_profiles": None,
        "finished_utc": datetime.now(timezone.utc).isoformat(), "phone_serial": PHONE,
        "configuration": dict(smoke.DEFAULT_CONFIGURATION),
        "binaries": {"receiver": {"sha256": A}, "display": {"sha256": B}},
    }
    transport_args = ["--mode", "wired"]
    if wireless:
        clean = {"readable": True, "phone_attached": True, "aoa_attached": False}
        power = {"usb_powered": True, "level": 80, "status": 2, "temperature_c": 29.0}
        record.update(transport="wireless", phone_id=7, ap_interface="wlan0", ap_channel=36,
                      link={"phone_usb_cabled": True, "adb_bound": True, "adb_bound_after": True,
                            "phone_power": {"before": power, "after": power},
                            "host_usb": {"before": clean, "after": clean,
                                         "during": [{**clean, "t_s": t} for t in range(10, 601, 10)]}})
        transport_args = ["--mode", "wireless", "--phone-id", "7", "--ap-interface", "wlan0",
                          "--store", str(root / "approved-phones.json"), *DIAGNOSTIC_OPTIONS]
    smoke_record.write_text(json.dumps(record))
    env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local", "AA_DISPLAY": ":0",
           "SSH_LOG": str(root / "ssh.log"), "FAKE_REMOTE": str(bin_dir / "fake-remote"),
           "FAKE_REMOTE_MARKS": str(marks), "FAKE_REMOTE_MODE": "finished",
           "FAKE_ADB_LOG": str(root / "adb.log"), "HASH_A": A, "HASH_B": B, "PHONE": PHONE,
           "FAKE_LOG_EXPORT": export, "FAKE_LOCAL_LOG": str(root / "out-receiver.log"),
           **extra_env}
    launcher = LAUNCHER
    if export == "timeout":
        launcher = short_budget_launcher(root)
        text = launcher.read_text()
        assert "RUN_LOG_SSH_TIMEOUT_S=300\n" in text
        launcher.write_text(text.replace("RUN_LOG_SSH_TIMEOUT_S=300\n",
                                         "RUN_LOG_SSH_TIMEOUT_S=2\n"))
    return subprocess.Popen(
        ["bash", str(launcher), *transport_args, *(["--video-pacing"] if pacing else []),
         "--duration", duration,
         "--out", str(root / "out.json"), "--media-uri", "file:///sdcard/Music/fixture.opus",
         "--media-component", "org.example.player/.Play", "--phone-serial", PHONE,
         "--drive-smoke", str(smoke_record)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env, start_new_session=True)


def test_a_failed_export_cannot_leave_a_previous_runs_sidecar() -> None:
    for export, message in (("missing", "receiver log export missing"),
                            ("timeout", "run log export failed (rc 124)"),
                            ("unsupported", "run log export failed (rc 1)")):
        with tempfile.TemporaryDirectory(prefix="remote-log-rerun-") as directory:
            root = Path(directory)
            sidecar = root / "out-receiver.log"
            sidecar.write_text('{"event":"log_complete","run":"previous"}\n')
            with finished_stage(root, export, pacing=True) as launcher:
                output, _ = launcher.communicate(timeout=20)
            assert launcher.returncode == 3, output  # no capture from the fake collector
            assert message in output and "fake.local:/dev/shm/aa-perf-run-" in output, output
            assert not sidecar.exists() and not list(root.glob("out-receiver.log.*")), output
            assert (root / "target-logs" / "display.log").exists(), output
            assert_ram_warning(output)
            if export == "missing":
                logs, = root.glob("out-*-logs")
                assert {f.name: f.read_text() for f in logs.iterdir()} == {
                    name: data for name, data in RUN_LOGS.items() if name != "receiver.log"
                }
            else:
                assert not list(root.glob("out-*-logs*")), output


def test_all_standalone_logs_are_saved_before_target_retirement() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-log-standalone-") as directory:
        root = Path(directory)
        with finished_stage(root, pacing=True) as launcher:
            output, _ = launcher.communicate(timeout=20)
        logs, = root.glob("out-*-logs")
        assert {f.name: f.read_text() for f in logs.iterdir()} == RUN_LOGS, output
        assert (root / "out-receiver.log").samefile(logs / "receiver.log"), output
        assert not (root / "target-logs").exists(), output


def test_a_retirement_failure_is_reported_after_the_local_save() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-log-retire-") as directory:
        root = Path(directory)
        with finished_stage(root, "retire-failed") as launcher:
            output, _ = launcher.communicate(timeout=20)
        assert "target log removal unconfirmed (rc 10)" in output, output
        assert_ram_warning(output)
        assert (root / "target-logs" / "receiver.log").read_bytes() == (root / "out-receiver.log").read_bytes()


def test_live_logs_go_to_ram_and_an_unreachable_target_is_reported() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-log-ram-") as directory:
        root = Path(directory)
        with finished_stage(root, "unreachable") as launcher:
            output, _ = launcher.communicate(timeout=20)
        command = next(line for line in (root / "ssh.log").read_text().splitlines() if "python3 -" in line)
        assert "--state-dir '/dev/shm/aa-perf-run-" in command, command
        assert_ram_warning(output)
        assert (root / "target-logs" / "receiver.log").exists(), output


def test_the_ram_query_survives_its_shells() -> None:
    # The fake ssh answers the query without running it: run the exact command
    # the launcher sent through a shell, as sshd would.
    with tempfile.TemporaryDirectory(prefix="remote-log-query-") as directory:
        root = Path(directory)
        with finished_stage(root) as launcher:
            launcher.communicate(timeout=20)
        query = next(line for line in (root / "ssh.log").read_text().splitlines() if "stat -f" in line)
    answer = subprocess.run(["sh", "-c", query], capture_output=True, text=True, timeout=10, check=True)
    kind, free, available = answer.stdout.split()
    tmpfs = os.statvfs("/dev/shm")
    assert kind == "tmpfs" and answer.stderr == "", answer
    assert 0 < int(free) <= tmpfs.f_blocks * tmpfs.f_frsize // 1024, answer
    total = int(re.search(r"^MemTotal:\s+(\d+)", Path("/proc/meminfo").read_text(), re.M)[1])
    assert 0 < int(available) <= total, answer


def test_a_stage_without_ram_for_its_logs_is_blocked_before_launch() -> None:
    # Two hours need 262144 + 7200 * 200 = 1702144 KiB, both free in the tmpfs
    # and available as memory. An unreadable answer is not enough RAM.
    for ram, blocked in (("tmpfs 1702143 9000000", True), ("tmpfs 9000000 1702143", True),
                         ("ext2/ext3 9000000 9000000", True), ("", True), ("tmpfs  9000000", True),
                         ("tmpfs 1702144 1702144", False)):
        with tempfile.TemporaryDirectory(prefix="remote-log-space-") as directory:
            root = Path(directory)
            with finished_stage(root, duration="2h", FAKE_LIVE_RAM=ram) as launcher:
                output, _ = launcher.communicate(timeout=20)
            started = "python3 -" in (root / "ssh.log").read_text()
            assert launcher.returncode == 3 and started is not blocked, (ram, output)
            reason = json.loads((root / "out.json").read_text())["blocked_on"]
            assert (reason == "live_log_ram_unavailable") is blocked, (ram, reason)


def test_a_stop_during_log_export_is_latched_until_cleanup_finishes() -> None:
    for signum, code in ((signal.SIGTERM, 143), (signal.SIGINT, 130)):
        with tempfile.TemporaryDirectory(prefix="remote-log-cancel-") as directory:
            root = Path(directory)
            with finished_stage(root, "paused") as launcher:
                try:
                    assert wait_for(lambda: (root / "marks" / "copy_started").exists(), 10)
                    assert not (root / "out-receiver.log").exists()
                    os.killpg(launcher.pid, signum)
                finally:
                    (root / "marks" / "resume_copy").touch()
                output, _ = launcher.communicate(timeout=20)
            assert launcher.returncode == code and not (root / "out.json").exists(), output
            assert (root / "out-receiver.log").read_text() == '{"event":"log_complete"}\n'
            assert not (root / "target-logs").exists(), output


def test_diagnostic_options_reach_the_wireless_collector() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-diagnostic-options-") as directory:
        root = Path(directory)
        with finished_stage(root, wireless=True) as launcher:
            output, _ = launcher.communicate(timeout=20)
        commands = (root / "ssh.log").read_text().splitlines()
        command = next((line for line in commands if "python3 -" in line), None)
        assert command, output
        args = shlex.split(command)
        assert args[args.index("--transport") + 1] == "wireless", args
        assert tuple(args[args.index("--diagnostic-timing"):]) == DIAGNOSTIC_OPTIONS, args


def test_each_diagnostic_option_requires_a_live_wireless_stage() -> None:
    for stage in (["--mode", "wired"], ["--mode", "wireless", "--capture", "fixture.json"],
                  ["--mode", "wireless", "--readiness-only"]):
        for option in (DIAGNOSTIC_OPTIONS[:1], DIAGNOSTIC_OPTIONS[1:3], DIAGNOSTIC_OPTIONS[3:]):
            run = subprocess.run(["bash", str(LAUNCHER), *stage, *option],
                                 capture_output=True, text=True, timeout=10)
            assert run.returncode == 2 and "require a live wireless stage" in run.stderr, run


def forced_restore(stall: bool = False, *, transport: str | None = None,
                   caller_transport: str | None = None,
                   stop_budgets: bool = False,
                   **knobs: str) -> tuple[subprocess.CompletedProcess, list[str], bool]:
    """The fallback restore alone: the recorded collector is already gone.

    With ``stall`` every adb call of the stop hangs until its own timeout.
    With ``stop_budgets`` the stop script's budgets are shortened (same as
    ``short_budget_launcher``)."""
    with tempfile.TemporaryDirectory(prefix="remote-stop-restore-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        (bin_dir / "adb").write_text(ADB)
        (bin_dir / "adb").chmod(0o755)
        log = root / "adb.log"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}", "FAKE_ADB_LOG": str(log),
               **knobs}
        subprocess.run([str(bin_dir / "adb"), "-s", PHONE, "shell", "am", "start", "-d", "x",
                        "-n", "org.example.player/.Play"], env=env, check=True)
        run_file = root / "run"
        transport_line = f"transport {transport}\n" if transport else ""
        run_file.write_text(
            f"collector 999999999 1\n{transport_line}phone {PHONE}\nmedia_package org.example.player\n")
        if stall:
            (root / "stall").touch()
            env["FAKE_ADB_STALL_FILE"] = str(root / "stall")
        stop_script = STOP
        if stop_budgets:
            stop_script = root / "aa_remote_stop.sh"
            text = STOP.read_text()
            for line, short in (("ADB_COMMAND_S=15 ", "ADB_COMMAND_S=2 "), ("GROUP_WAIT_S=10 ", "GROUP_WAIT_S=2 "),
                                ("RESTORE_BUDGET_S=85 ", "RESTORE_BUDGET_S=20 ")):
                assert text.count(line) == 1, line
                text = text.replace(line, short)
            stop_script.write_text(text)
        # Under the launcher's own bound for this call (its worst case + 15 s).
        limit = int(subprocess.run(["bash", str(stop_script), "--worst-case", "1", "1"], capture_output=True,
                                   text=True, check=True).stdout) + 15
        cmd = ["timeout", str(limit), "bash", str(stop_script), str(run_file), "1", "1"]
        if caller_transport is not None:
            cmd.append(caller_transport)
        started = time.monotonic()
        stop = subprocess.run(cmd, capture_output=True, text=True, timeout=limit + 30, env=env)
        stop.elapsed, stop.limit = time.monotonic() - started, limit
        running = (root / "adb.log.phone" / "running.org.example.player").exists()
        return stop, log.read_text().splitlines()[1:], running


def test_stdin_script_rechecks_after_settle_and_finishes() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-stop-stdin-") as directory:
        root = Path(directory)
        bin_dir = stubs(root)
        log = root / "adb.log"
        run_file = root / "run"
        run_file.write_text(f"collector 999999999 1\ntransport wireless\nphone {PHONE}\n"
                            "media_package org.example.player\n")
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}", "FAKE_ADB_LOG": str(log)}
        with STOP.open() as script:
            stop = subprocess.run(["bash", "-s", "--", str(run_file), "1", "1", "wireless"],
                                  stdin=script, capture_output=True, text=True, timeout=20, env=env)
        adb = log.read_text().splitlines()
        assert adb == [f"-s {PHONE} shell am force-stop org.example.player",
                       f"-s {PHONE} shell pidof org.example.player",
                       f"-s {PHONE} shell pidof org.example.player"], adb
        assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", stop
        assert not run_file.exists()


def test_every_adb_call_stalling_still_restores_usb_and_reports_within_the_limit() -> None:
    # Sol's reproduction: every adb call hangs until its own timeout. With the
    # production budgets and explicit wired context, the stop still issues the
    # USB restore last and reports, inside its own worst case (so strictly inside the launcher's).
    stop, adb, running = forced_restore(stall=True, caller_transport="wired")
    worst = stop.limit - 15
    assert stop.returncode == 1, (stop.returncode, stop.stdout, stop.stderr, stop.elapsed)
    assert stop.elapsed < worst, (stop.elapsed, worst)
    assert adb[-1] == f"-s {PHONE} shell svc usb setFunctions mtp", adb
    assert stop.stdout.startswith("remote-stop: failed: forced: media_stop_unverified: "
                                  "org.example.player after 1 attempts: restore budget exhausted"), stop.stdout
    assert "usb_reset_failed" in stop.stdout, stop.stdout  # (the stalled switch itself timed out)
    assert running


def test_a_term_resistant_adb_is_killed_and_the_restore_still_completes() -> None:
    # Sol's reproduction: every adb call hangs and ignores TERM (only KILL ends
    # it). With shortened stop budgets and explicit wired context, each call is
    # KILLed ADB_KILL_GRACE_S after its TERM, the USB restore is still issued last
    # and the outcome reported, inside the script's own worst case.
    stop, adb, running = forced_restore(
        stall=True, caller_transport="wired", stop_budgets=True, FAKE_ADB_IGNORE_TERM="1"
    )
    worst = stop.limit - 15
    assert stop.returncode == 1 and stop.elapsed < worst, (stop.returncode, stop.elapsed, worst, stop.stdout)
    assert adb[-1] == f"-s {PHONE} shell svc usb setFunctions mtp", adb
    assert stop.stdout.startswith("remote-stop: failed: forced: media_stop_unverified: "
                                  "org.example.player after 1 attempts: restore budget exhausted"), stop.stdout
    assert "usb_reset_failed" in stop.stdout, stop.stdout


def monotonic_copy(root: Path) -> tuple[Path, Path]:
    """A copy of the stop script whose one clock source is a file the test writes."""
    clock = root / "uptime"
    script = root / "aa_remote_stop.sh"
    text = STOP.read_text()
    assert text.count("MONOTONIC_SOURCE=/proc/uptime ") == 1
    script.write_text(text.replace("MONOTONIC_SOURCE=/proc/uptime ", f"MONOTONIC_SOURCE={clock} "))
    return script, clock


def test_every_deadline_uses_the_monotonic_clock() -> None:
    # The script reads no wall clock: bash's EPOCHREALTIME/EPOCHSECONDS/SECONDS
    # are gettimeofday()-based and `date` is wall time; /proc/uptime is the
    # kernel's boot-time clock, which settimeofday/NTP steps never move.
    text = STOP.read_text()
    code = "\n".join(line.split("#", 1)[0] for line in text.splitlines())
    for wall in ("EPOCHREALTIME", "EPOCHSECONDS", "$SECONDS", "${SECONDS", "date ", "printf '%("):
        assert wall not in code, wall
    assert "MONOTONIC_SOURCE=/proc/uptime " in text and code.count("$MONOTONIC_SOURCE") == 1
    # And the deadlines move with that source only: frozen, a 1 s wait does not
    # end however much real time passes; a simulated step forward or backward
    # of anything else changes nothing; advancing the source ends it.
    import threading
    with tempfile.TemporaryDirectory(prefix="remote-stop-clock-") as directory:
        root = Path(directory)
        script, clock = monotonic_copy(root)
        clock.write_text("1000.00 0.00\n")
        stop = subprocess.Popen(["bash", str(script), str(root / "missing"), "1", "1"],
                                stdout=subprocess.PIPE, text=True)
        time.sleep(2.5)  # 2.5 s of real (and wall) time: the frozen source has not moved
        assert stop.poll() is None, "a deadline followed something other than its clock"
        clock.write_text("1000.50 0.00\n")
        time.sleep(0.5)
        assert stop.poll() is None, "ended before its 1 s on the source"
        clock.write_text("1001.20 0.00\n")
        out, _ = stop.communicate(timeout=10)
        assert out.strip() == "remote-stop: no-run", out
    # The real source: a 1 s appearance wait takes about 1 s.
    started = time.monotonic()
    stop = subprocess.run(["bash", str(STOP), "/nonexistent/aa-run", "1", "1"],
                          capture_output=True, text=True, timeout=30)
    assert stop.stdout.strip() == "remote-stop: no-run" and 0.9 < time.monotonic() - started < 3


def test_the_launcher_bounds_its_stop_above_the_scripts_worst_case() -> None:
    # Given a collector past its ssh bound whose cleanup adb stalls, and a fake
    # phone on which every later adb call stalls too (shortened stop budgets).
    seen = run_launcher_past_its_budget("adb-stall", stop_budgets=True, FAKE_ADB_STALL_FILE="stall")
    # Then the stop still restored USB and reported, before the launcher's bound.
    assert "restore budget exhausted" in seen["output"], seen["output"]
    assert seen["adb"][-1] == f"-s {PHONE} shell svc usb setFunctions mtp", seen["adb"]
    assert "no answer" not in seen["output"], seen["output"]
    assert seen["result"]["blocked_on"] == "collector_timeout,remote_cleanup_unconfirmed", seen["result"]
    assert seen["elapsed"] < 5 + seen["stop_limit"] + 10, seen
    assert not seen["remote_alive"] and not seen["adb_child_alive"], seen
    # The production launcher's bound is the production script's worst case + 15 s.
    launcher = LAUNCHER.read_text()
    assert "REMOTE_STOP_SSH_MARGIN_S=15\n" in launcher
    assert 'timeout -k "$SSH_KILL_GRACE_S" $((worst + REMOTE_STOP_SSH_MARGIN_S)) ssh' in launcher


def test_the_fallback_stops_and_verifies_media_before_the_usb_switch() -> None:
    stop, adb, running = forced_restore(caller_transport="wired")
    assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", stop
    assert not running
    assert adb == [f"-s {PHONE} shell am force-stop org.example.player",
                   f"-s {PHONE} shell pidof org.example.player",
                   f"-s {PHONE} shell pidof org.example.player",
                   f"-s {PHONE} shell svc usb setFunctions mtp"], adb
    # A player that re-spawns is stopped again (bounded), still before the switch.
    stop, adb, running = forced_restore(caller_transport="wired", FAKE_ADB_RESPAWN="org.example.player:1")
    assert stop.returncode == 0 and not running, stop
    assert [line.split()[3] for line in adb] == ["am", "pidof", "am", "pidof", "pidof", "svc"], adb
    # One that never goes away is a named failure (rc 1), the USB switch still last.
    stop, adb, running = forced_restore(caller_transport="wired", FAKE_ADB_STUCK="org.example.player")
    assert stop.returncode == 1 and running, stop
    assert stop.stdout.startswith("remote-stop: failed: forced: media_stop_unverified: "
                                  "org.example.player after 3 attempts"), stop.stdout
    assert [line.split()[3] for line in adb] == ["am", "pidof"] * 3 + ["svc"], adb


LATE_START_ADB = r"""#!/usr/bin/env bash
# A phone with one `am start` already delivered: the player is absent for the
# first pidof after a force-stop and appears before the second, LATE_STARTS times.
printf '%s\n' "$*" >> "$FAKE_ADB_LOG"
state="$FAKE_ADB_LOG"
case "$*" in
    *'am force-stop'*) rm -f "$state.running" "$state.probed" ;;
    *pidof*)
        [[ -e "$state.running" ]] && { echo 42424; exit 0; }
        if [[ ! -e "$state.probed" ]]; then
            touch "$state.probed"
            late="$(cat "$state.late" 2>/dev/null || echo 0)"
            if ((late < LATE_STARTS)); then
                echo $((late + 1)) > "$state.late"
                touch "$state.running"
            fi
        fi
        exit 1 ;;
esac
exit 0
"""


def late_start_restore(late_starts: int) -> tuple[subprocess.CompletedProcess, list[str], bool]:
    with tempfile.TemporaryDirectory(prefix="remote-stop-late-") as directory:
        root = Path(directory)
        (root / "adb").write_text(LATE_START_ADB)
        (root / "adb").chmod(0o755)
        log = root / "adb.log"
        run_file = root / "run"
        run_file.write_text(f"collector 999999999 1\ntransport wired\nphone {PHONE}\n"
                            "media_package org.example.player\n")
        stop = subprocess.run(["bash", str(STOP), str(run_file), "1", "1", "wired"],
                              capture_output=True, text=True, timeout=60,
                              env={**os.environ, "PATH": f"{root}:{os.environ['PATH']}",
                                   "FAKE_ADB_LOG": str(log), "LATE_STARTS": str(late_starts)})
        return stop, [line.split()[3] for line in log.read_text().splitlines()], \
            Path(f"{log}.running").exists()


def test_the_fallback_catches_a_player_launched_after_the_first_pidof() -> None:
    # Given an `am start` the phone already had when the host adb was KILLed:
    # the first pidof is empty, the next sees the late player.
    stop, adb, running = late_start_restore(1)
    # Then it is stopped again before the stop reports and before the USB switch.
    assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", stop
    assert not running
    assert adb == ["am", "pidof", "pidof", "am", "pidof", "pidof", "svc"], adb
    # A player that keeps coming back is a named failure, the USB switch still last.
    stop, adb, running = late_start_restore(9)
    assert stop.returncode == 1 and running, stop
    assert stop.stdout.startswith("remote-stop: failed: forced: media_stop_unverified: org.example.player "
                                  "after 3 attempts: reappeared or unverified after settle"), stop.stdout
    assert adb == ["am", "pidof", "pidof"] * 3 + ["svc"], adb


DISPLAY = """#!/usr/bin/env python3
import sys
for line in sys.stdin:
    pass
"""
XRANDR = """#!/bin/sh
printf 'HDMI-0 connected 1920x1080+0+0\\n'
"""


def test_the_real_collector_acknowledges_a_remote_stop_after_its_cleanup() -> None:
    # Given the real collector (fake receiver, display, adb and xrandr) running a
    # moving-map stage with a run file, as the launcher starts it on the target.
    with tempfile.TemporaryDirectory(prefix="remote-stop-collector-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        for name, body in (("adb", ADB), ("fake-display", DISPLAY), ("xrandr", XRANDR)):
            (bin_dir / name).write_text(body)
            (bin_dir / name).chmod(0o755)
        run_file = root / "run"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}",
               "FAKE_ADB_LOG": str(root / "adb.log")}
        collector = subprocess.Popen(
            [sys.executable, "-B", str(COLLECTOR_DIR / "aa_projection_collect.py"),
             "--receiver", str(FAKE_RECEIVER), "--display", str(bin_dir / "fake-display"),
             "--port", "1-2.1", "--duration-seconds", "120", "--interval", "1",
             "--state-dir", str(root / "state"), "--allow-unoptimized-build",
             "--phone-serial", PHONE, "--workload", "moving-map",
             "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play", "--run-file", str(run_file)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
            start_new_session=True)
        try:
            assert wait_for(lambda: run_file.exists() and "display " in run_file.read_text(), 60), \
                collector.stderr.read() if collector.poll() is not None else "no display yet"
            record = {line.split()[0]: line.split()[1:] for line in run_file.read_text().splitlines()}
            assert record["collector"][0] == str(collector.pid) and record["phone"] == [PHONE]
            assert record["group"][0] == str(collector.pid), record  # leads its own group
            assert record["media_package"] == ["org.example.player"]
            children = [int(record[role][0]) for role in ("receiver", "display")]
            assert all(alive(pid) for pid in children)
            # When the stop runs on the "target".
            stop = subprocess.run(["bash", str(STOP), str(run_file), "30", "5"],
                                  capture_output=True, text=True, timeout=90, env=env)
            # Then the collector stopped its receiver and display, restored the
            # phone, and only then removed its run file: acknowledged.
            assert stop.stdout.strip() == "remote-stop: acknowledged", (stop.stdout, stop.stderr)
            assert collector.wait(timeout=10) == 3
            assert not run_file.exists()
            assert not [pid for pid in children if alive(pid)], children
            adb = (root / "adb.log").read_text().splitlines()
            assert adb[-4:] == [f"-s {PHONE} shell am force-stop org.example.player",
                                f"-s {PHONE} shell pidof org.example.player",
                                f"-s {PHONE} shell pidof org.example.player",
                                f"-s {PHONE} shell svc usb setFunctions mtp"], adb
        finally:
            if collector.poll() is None:
                os.killpg(collector.pid, signal.SIGKILL)
                collector.wait()


SLOW_ADB = ADB  # FAKE_ADB_SLOW: the media launch stays in flight for 4 s


def test_a_forced_stop_kills_an_in_flight_adb_command_before_restoring() -> None:
    # Sol's reproduction: the real collector, started as sshd would (under a
    # shell in its own session, so the collector must make its own group), is
    # frozen while its media-launch adb child is in flight.
    with tempfile.TemporaryDirectory(prefix="remote-stop-adb-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        for name, body in (("adb", SLOW_ADB), ("fake-display", DISPLAY), ("xrandr", XRANDR)):
            (bin_dir / name).write_text(body)
            (bin_dir / name).chmod(0o755)
        run_file, adb_marker, adb_log = root / "run", root / "adb-child", root / "adb.log"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}", "FAKE_ADB_LOG": str(adb_log),
               "FAKE_ADB_SLOW": str(adb_marker)}
        collector_cmd = " ".join(f"'{part}'" for part in (
            sys.executable, "-B", str(COLLECTOR_DIR / "aa_projection_collect.py"),
            "--receiver", str(FAKE_RECEIVER), "--display", str(bin_dir / "fake-display"),
            "--port", "1-2.1", "--duration-seconds", "120", "--interval", "1",
            "--state-dir", str(root / "state"), "--allow-unoptimized-build",
            "--phone-serial", PHONE, "--workload", "moving-map",
            "--media-uri", "file:///sdcard/Music/fixture.opus",
            "--media-component", "org.example.player/.Play", "--run-file", str(run_file)))
        session = subprocess.Popen(["bash", "-c", f"{collector_cmd} >/dev/null 2>&1; exit 7"],
                                   env=env, start_new_session=True)
        collector_pid = adb_pid = None
        try:
            assert wait_for(lambda: adb_marker.exists() and adb_marker.read_text().strip(), 30)
            adb_pid = int(adb_marker.read_text())
            record = {line.split()[0]: line.split()[1:] for line in run_file.read_text().splitlines()}
            collector_pid = int(record["collector"][0])
            assert collector_pid != session.pid and record["group"][0] == str(collector_pid)
            assert record["group"][1] == str(session.pid)  # the shell's session, not its group
            os.kill(collector_pid, signal.SIGSTOP)  # the hung collector
            stop = subprocess.run(["bash", str(STOP), str(run_file), "2", "5"],
                                  capture_output=True, text=True, timeout=90, env=env)
            restored_at = len(adb_log.read_text().splitlines()) if adb_log.exists() else 0
            # Then the in-flight adb command died with the collector's group,
            # before the restore; the session's shell was not touched.
            assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", stop
            assert not alive(adb_pid), "the in-flight adb command survived the forced stop"
            assert not run_file.exists()
            assert session.wait(timeout=10) == 7, "the ssh session's shell was killed"
            # And nothing reaches the phone after the restore, then or later.
            time.sleep(5)  # past the moment the adb child would have landed
            adb = adb_log.read_text().splitlines()
            assert adb[-4:] == [f"-s {PHONE} shell am force-stop org.example.player",
                                f"-s {PHONE} shell pidof org.example.player",
                                f"-s {PHONE} shell pidof org.example.player",
                                f"-s {PHONE} shell svc usb setFunctions mtp"], adb
            assert len(adb) == restored_at and not any("fixture.opus" in line for line in adb), adb
        finally:
            for pid in (collector_pid, adb_pid):
                if pid is not None and alive(pid):
                    os.kill(pid, signal.SIGKILL)
            if session.poll() is None:
                os.killpg(session.pid, signal.SIGKILL)
                session.wait()


GROUP_COLLECTOR = r"""#!/usr/bin/env python3
import os, signal, subprocess, sys, time
run_file = sys.argv[1]
os.setpgid(0, 0)
signal.signal(signal.SIGTERM, signal.SIG_IGN)  # hung: never acknowledges
child = subprocess.Popen(["sleep", "60"])  # an in-flight command in its group
start = open(f"/proc/{os.getpid()}/stat").read().rsplit(")", 1)[1].split()[19]
with open(run_file, "w") as out:
    out.write(f"collector {os.getpid()} {start}\ngroup {os.getpgid(0)} {os.getsid(0)}\n"
              f"phone TESTPHONE01\nchild {child.pid}\n")
time.sleep(60)
"""


def test_a_survivor_of_the_kill_is_reported_as_a_failure() -> None:
    # Given a hung collector group whose processes survive the KILL (modelled
    # by sending no signal), the stop must not report success.
    with tempfile.TemporaryDirectory(prefix="remote-stop-survivor-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        (bin_dir / "adb").write_text(ADB)
        (bin_dir / "adb").chmod(0o755)
        (root / "collector").write_text(GROUP_COLLECTOR)
        (root / "collector").chmod(0o755)
        run_file = root / "run"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}",
               "FAKE_ADB_LOG": str(root / "adb.log")}
        collector = subprocess.Popen([str(root / "collector"), str(run_file)], env=env)
        try:
            assert wait_for(lambda: run_file.exists() and "child" in run_file.read_text())
            child = int(run_file.read_text().split("child ")[1].split()[0])
            # Model survival with a copy whose fallback sends no signal; the
            # production script's signal is fixed (see the test below).
            production = STOP.read_text()
            assert production.count("\nkill_signal=KILL\n") == 1
            no_signal = root / "aa_remote_stop_no_signal.sh"
            no_signal.write_text(production.replace("\nkill_signal=KILL\n", "\nkill_signal=0\n"))
            stop = subprocess.run(["bash", str(no_signal), str(run_file), "1", "1"], capture_output=True,
                                  text=True, timeout=60, env=env)
            assert stop.returncode == 1, stop
            assert stop.stdout.startswith("remote-stop: failed: forced: survivors"), stop.stdout
            assert str(child) in stop.stdout and str(collector.pid) in stop.stdout, stop.stdout
        finally:
            try:
                os.killpg(collector.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            collector.wait()


def test_production_stop_signal_cannot_be_overridden_from_the_environment() -> None:
    # The fallback must always KILL: no inherited variable may weaken it.
    production = STOP.read_text()
    assert "\nkill_signal=KILL\n" in production
    assert "AA_REMOTE_STOP_SIGNAL" not in production
    assert "kill_signal=\"$" not in production and "kill_signal=${" not in production


def test_a_finished_runs_cleanup_report_is_relayed_and_removed() -> None:
    # The launcher runs the stop after every collector exit: for a run that
    # already finished, only its cleanup report is relayed (and removed).
    with tempfile.TemporaryDirectory(prefix="remote-stop-finished-") as directory:
        run_file = Path(directory) / "run"
        report = Path(f"{run_file}.cleanup")
        for content, rc, line in (("", 0, "remote-stop: finished"),
                                  ("media_stop_unverified: x\n", 1,
                                   "remote-stop: failed: finished with cleanup failures: media_stop_unverified: x")):
            report.write_text(content)
            stop = subprocess.run(["bash", str(STOP), str(run_file), "1", "0"],
                                  capture_output=True, text=True, timeout=30)
            assert (stop.returncode, stop.stdout.strip()) == (rc, line), stop
            assert not report.exists()


def test_stop_script_never_signals_a_reused_pid_and_reports_no_run() -> None:
    with tempfile.TemporaryDirectory(prefix="remote-stop-script-") as directory:
        root = Path(directory)
        # No run file at all: nothing to stop.
        stop = subprocess.run(["bash", str(STOP), str(root / "missing"), "1", "1"],
                              capture_output=True, text=True, timeout=30)
        assert stop.stdout.strip() == "remote-stop: no-run", stop
        # A recorded PID whose start time does not match is another process now.
        bystander = subprocess.Popen(["sleep", "30"])
        try:
            (root / "run").write_text(f"collector {bystander.pid} 1\nreceiver {bystander.pid} 1\n")
            stop = subprocess.run(["bash", str(STOP), str(root / "run"), "1", "1"],
                                  capture_output=True, text=True, timeout=30)
            assert stop.stdout.strip() == "remote-stop: forced", stop
            assert bystander.poll() is None, "a reused PID was signalled"
            assert not (root / "run").exists()
        finally:
            bystander.kill()
            bystander.wait()


def test_wireless_forced_restore_stops_media_without_usb_switch() -> None:
    # Wireless kill-path restore reaches the cabled phone over USB adb, stops
    # and verifies the media package, and NEVER runs `svc usb setFunctions`.
    stop, adb, running = forced_restore(transport="wireless")
    assert stop.returncode == 0, (stop.returncode, stop.stdout, stop.stderr)
    assert stop.stdout.strip() == "remote-stop: forced", stop.stdout
    assert not running
    assert any(line == f"-s {PHONE} shell am force-stop org.example.player" for line in adb), adb
    assert any(line == f"-s {PHONE} shell pidof org.example.player" for line in adb), adb
    assert not [line for line in adb if "setFunctions" in line], adb


def test_untyped_or_unknown_transport_never_switches_usb_unless_caller_wired() -> None:
    # Finding 6: missing or unknown transport in a run file must NEVER trigger
    # `svc usb setFunctions mtp` unless the caller explicitly says wired.
    for transport in (None, "unknown-mode"):
        stop, adb, running = forced_restore(transport=transport)
        assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", (transport, stop)
        assert not running
        assert not [line for line in adb if "setFunctions" in line], (transport, adb)
    # Explicit wired caller context preserves legacy wired USB restore.
    stop, adb, running = forced_restore(transport=None, caller_transport="wired")
    assert stop.returncode == 0 and not running, stop
    assert adb[-1] == f"-s {PHONE} shell svc usb setFunctions mtp", adb
    # Explicit wireless caller overrides even a conflicting run file safely.
    stop, adb, running = forced_restore(transport="wired", caller_transport="wireless")
    assert stop.returncode == 0 and not running, stop
    assert not [line for line in adb if "setFunctions" in line], adb


def test_phone_restore_not_reached_triggers_fallback_cleanup() -> None:
    # Finding 1: if a collector exits on TERM and writes `phone_restore_not_reached`
    # while leaving a receiver running and media playing, aa_remote_stop.sh must
    # still run its own fallback to kill the receiver and stop media over adb.
    with tempfile.TemporaryDirectory(prefix="remote-stop-fallback-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        (bin_dir / "adb").write_text(ADB)
        (bin_dir / "adb").chmod(0o755)
        log = root / "adb.log"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}", "FAKE_ADB_LOG": str(log)}
        subprocess.run([str(bin_dir / "adb"), "-s", PHONE, "shell", "am", "start", "-d", "x",
                        "-n", "org.example.player/.Play"], env=env, check=True)
        receiver = subprocess.Popen(["sleep", "60"], start_new_session=True)
        collector_script = root / "bad_collector.py"
        collector_script.write_text(
            "import os, signal, sys, time\n"
            "run_file = sys.argv[1]\n"
            "def on_term(*_):\n"
            "    with open(run_file + '.cleanup', 'w') as h: h.write('phone_restore_not_reached\\n')\n"
            "    os.unlink(run_file)\n"
            "    sys.exit(3)\n"
            "signal.signal(signal.SIGTERM, on_term)\n"
            "time.sleep(60)\n"
        )
        collector = subprocess.Popen([sys.executable, "-B", str(collector_script), str(root / "run")],
                                     start_new_session=True)
        try:
            c_start = Path(f"/proc/{collector.pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
            r_start = Path(f"/proc/{receiver.pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
            run_file = root / "run"
            run_file.write_text(
                f"collector {collector.pid} {c_start}\n"
                f"group {os.getpgid(collector.pid)} {os.getsid(collector.pid)}\n"
                f"transport wireless\n"
                f"phone {PHONE}\n"
                f"media_package org.example.player\n"
                f"receiver {receiver.pid} {r_start}\n"
            )
            stop = subprocess.run(["bash", str(STOP), str(run_file), "5", "1", "wireless"],
                                  capture_output=True, text=True, timeout=60, env=env)
            assert stop.returncode == 0 and stop.stdout.strip() == "remote-stop: forced", stop
            assert not alive(receiver.pid), "receiver survived phone_restore_not_reached fallback"
            assert not (root / "adb.log.phone" / "running.org.example.player").exists()
            adb = log.read_text().splitlines()[1:]
            assert f"-s {PHONE} shell am force-stop org.example.player" in adb, adb
            assert not [line for line in adb if "setFunctions" in line], adb
        finally:
            for proc in (receiver, collector):
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()


def test_term_during_setup_reaps_in_flight_adb_and_rechecks_after_settle() -> None:
    # P1 regression: TERM arriving during setup while `am start` (media launch)
    # is in flight must terminate/reap the host adb child BEFORE restore begins
    # and re-check after a short settle (~2 s) so a late launch cannot leave
    # media running after the real stopper acknowledges cleanup.
    with tempfile.TemporaryDirectory(prefix="remote-stop-setup-term-") as directory:
        root = Path(directory)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        state_dir = root / "phone"
        state_dir.mkdir()
        adb_log = root / "adb.log"
        in_flight_marker = root / "am-start.pid"
        fake_adb = bin_dir / "adb"
        fake_adb.write_text(
            "#!/usr/bin/env bash\n"
            "set -u\n"
            f"log='{adb_log}'\n"
            f"state='{state_dir}'\n"
            f"marker='{in_flight_marker}'\n"
            "printf '%s\\n' \"$*\" >> \"$log\"\n"
            "case \"$*\" in\n"
            "  *'am start'*'fixture.opus'*)\n"
            "    echo $$ > \"$marker\"\n"
            "    sleep 2\n"
            "    touch \"$state/running.org.example.player\"\n"
            "    exit 0 ;;\n"
            "  *'am force-stop org.example.player'*)\n"
            "    rm -f \"$state/running.org.example.player\"\n"
            "    # Simulate a remote am start that was already delivered to Android\n"
            "    # and brings media back 0.8 s after the FIRST force-stop only.\n"
            "    if [[ ! -f \"$state/respawned_once\" ]]; then\n"
            "      touch \"$state/respawned_once\"\n"
            "      ( sleep 0.8; touch \"$state/running.org.example.player\" ) >/dev/null 2>&1 &\n"
            "    fi\n"
            "    exit 0 ;;\n"
            "  *'pidof org.example.player'*)\n"
            "    if [[ -f \"$state/running.org.example.player\" ]]; then\n"
            "      echo 42424\n"
            "      exit 0\n"
            "    fi\n"
            "    exit 1 ;;\n"
            "esac\n"
            "exit 0\n"
        )
        fake_adb.chmod(0o755)
        (bin_dir / "fake-display").write_text(DISPLAY)
        (bin_dir / "fake-display").chmod(0o755)
        (bin_dir / "xrandr").write_text(XRANDR)
        (bin_dir / "xrandr").chmod(0o755)
        run_file = root / "run"
        env = {**os.environ, "PATH": f"{bin_dir}:{os.environ['PATH']}"}
        collector = subprocess.Popen(
            [sys.executable, "-B", str(COLLECTOR_DIR / "aa_projection_collect.py"),
             "--receiver", str(FAKE_RECEIVER), "--display", str(bin_dir / "fake-display"),
             "--port", "1-2.1", "--duration-seconds", "120", "--interval", "1",
             "--state-dir", str(root / "state"), "--allow-unoptimized-build",
             "--phone-serial", PHONE, "--workload", "moving-map",
             "--media-uri", "file:///sdcard/Music/fixture.opus",
             "--media-component", "org.example.player/.Play", "--run-file", str(run_file)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
            start_new_session=True)
        try:
            assert wait_for(lambda: in_flight_marker.exists() and in_flight_marker.read_text().strip(), 30), \
                collector.stderr.read() if collector.poll() is not None else "am start never launched"
            in_flight_pid = int(in_flight_marker.read_text().strip())
            # Send the real remote stopper while `am start` is still sleeping.
            stop = subprocess.run(["bash", str(STOP), str(run_file), "30", "5"],
                                  capture_output=True, text=True, timeout=90, env=env)
            assert stop.returncode == 0, (stop.stdout, stop.stderr)
            assert stop.stdout.strip() in ("remote-stop: acknowledged", "remote-stop: finished"), \
                (stop.stdout, stop.stderr)
            assert collector.wait(timeout=15) == 3
            assert not alive(in_flight_pid), "in-flight am start adb client survived TERM"
            # Wait past the original 2 s delay to confirm media never comes back.
            time.sleep(2.5)
            assert not (state_dir / "running.org.example.player").exists(), \
                "media was running after remote-stop acknowledged cleanup"
            adb = adb_log.read_text().splitlines()
            force_stops = [line for line in adb if "am force-stop org.example.player" in line]
            assert len(force_stops) >= 2, (
                "settle re-check should have caught the 0.8 s respawn and issued a second force-stop", adb
            )
            assert not any("com.google.android.apps.maps" in line for line in adb), adb
        finally:
            if collector.poll() is None:
                os.killpg(collector.pid, signal.SIGKILL)
                collector.wait()


if __name__ == "__main__":
    all_tests = [(name, value) for name, value in list(globals().items()) if name.startswith("test_")]
    groups = {
        "launcher": {
            "test_a_chain_stop_reaches_the_remote_collector_and_waits_for_its_cleanup",
            "test_a_hung_remote_collector_is_killed_and_the_phone_restored_anyway",
            "test_a_collector_timeout_runs_the_remote_stop",
            "test_a_failed_export_cannot_leave_a_previous_runs_sidecar",
            "test_a_retirement_failure_is_reported_after_the_local_save",
            "test_all_standalone_logs_are_saved_before_target_retirement",
            "test_live_logs_go_to_ram_and_an_unreachable_target_is_reported",
            "test_the_ram_query_survives_its_shells",
            "test_a_stage_without_ram_for_its_logs_is_blocked_before_launch",
            "test_a_stop_during_log_export_is_latched_until_cleanup_finishes",
            "test_diagnostic_options_reach_the_wireless_collector",
            "test_each_diagnostic_option_requires_a_live_wireless_stage",
            "test_a_term_resistant_ssh_past_its_bound_is_still_a_collector_timeout",
            "test_an_adb_cleanup_stall_past_the_budget_is_killed_and_the_phone_restored",
            "test_an_acknowledged_stop_relays_the_collectors_cleanup_failures",
            "test_the_launcher_bounds_its_stop_above_the_scripts_worst_case",
        },
        "production_budget": {
            "test_every_adb_call_stalling_still_restores_usb_and_reports_within_the_limit",
        },
    }
    groups["fallback"] = {name for name, _ in all_tests} - groups["launcher"] - groups["production_budget"]
    if len(sys.argv) == 1:
        selected = [value for _, value in all_tests]
    elif len(sys.argv) == 2 and sys.argv[1] in groups:
        wanted = groups[sys.argv[1]]
        selected = [value for name, value in all_tests if name in wanted]
    else:
        raise SystemExit(f"usage: {sys.argv[0]} [launcher|fallback|production_budget]")
    for test in selected:
        test()
    print(f"PASS {len(selected)} remote stop tests")
