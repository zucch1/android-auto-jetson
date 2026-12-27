#!/usr/bin/env python3
"""Named video setups (tools/perf/aa_video_setup.py) from the launcher to the verdict."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import aa_perf_report as reporter  # noqa: E402
import aa_perf_schema as schema  # noqa: E402
import aa_projection_collect as collector  # noqa: E402
import aa_soak_chain as chain  # noqa: E402
import aa_video_setup as video_setup  # noqa: E402
import test_build_guard as launcher_fixture  # noqa: E402
import test_v3_av_contract as v3_fixture  # noqa: E402

GPU = "gpu-1080p60"
FLAGS = ["--video-profiles", "1920x1080@60:h264"]
PROVEN = {"name": GPU, "negotiated_profiles": ["1920x1080@60:h264"],
          "presented_paths": ["gpu_zero_copy"]}
PROGRAM = '''#!/usr/bin/env python3
import json, os, signal, sys, time
role = os.path.basename(sys.argv[0])
with open(sys.argv[0] + ".argv", "w") as handle:
    json.dump(sys.argv[1:], handle)
def say(**event):
    print(json.dumps(event), flush=True)
def stop(*_):
    say(event="log_complete" if role == "receiver" else "telemetry_complete")
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
say(event="ready")
if role == "receiver":
    say(event="active", startup_ms=1)
    width, height, fps = json.loads(os.environ["FAKE_PROFILE"])
    say(event="video_profile", width=width, height=height, fps=fps, codec="h264")
while True:
    if role == "display":
        now = time.monotonic_ns()
        say(event="video_presented", scheduled_ns=now, completed_ns=now, video_path=os.environ["FAKE_PATH"])
    time.sleep(0.1)
'''


def collect(root: Path, profile=(1920, 1080, 60), path="gpu_zero_copy", **setup) -> tuple[dict, dict]:
    commands = {}
    for role in ("receiver", "display"):
        (root / role).write_text(PROGRAM, encoding="utf-8")
        (root / role).chmod(0o755)
    args = argparse.Namespace(
        receiver=str(root / "receiver"), display=str(root / "display"), port="1-2.1",
        no_display=False, duration_seconds=1, interval=1, startup_timeout_seconds=3, store=None,
        video_socket=None, input_socket=None, state_dir=str(root / "state"), build_dir=None,
        allow_unoptimized_build=True, **setup)
    with (patch.dict(os.environ, {"FAKE_PROFILE": json.dumps(profile), "FAKE_PATH": path}),
          patch.object(collector, "_display_connected", return_value=True),
          patch.object(collector, "_thermal_zones", return_value=()),
          patch.object(collector, "_target_hardware_state", return_value={})):
        capture = collector.collect(args)
    for role in ("receiver", "display"):
        commands[role] = json.loads((root / f"{role}.argv").read_text())
    return capture, commands


def result(capture_fields: dict, requested: str | None = None) -> dict:
    return reporter.build_result({**v3_fixture.v3(60), **capture_fields}, duration_requested=None,
                                 now="2026-12-23T00:00:00Z", capture_path=None, capture_sha256=None,
                                 requested_setup=requested)


def blocked_on(record: object, requested: str | None = GPU) -> str:
    return result({"video_setup": record}, requested)["blocked_on"] or ""


def test_the_collector_launches_the_setup_and_records_its_proof() -> None:
    with tempfile.TemporaryDirectory(prefix="video-setup-") as directory:
        capture, commands = collect(Path(directory), video_setup=GPU)
    assert commands["receiver"][-3:-1] == FLAGS, commands  # then --require-video-consumer
    assert commands["display"][-3:] == ["--video-path=gpu_zero_copy", *FLAGS], commands
    assert capture["video_setup"] == PROVEN, capture["video_setup"]
    assert "video_setup" not in blocked_on(capture["video_setup"])


def test_a_default_stage_is_launched_and_recorded_as_before() -> None:
    with tempfile.TemporaryDirectory(prefix="video-setup-") as directory:
        capture, commands = collect(Path(directory), profile=(1280, 720, 30), path="software")
    assert not any("--video" in flag for command in commands.values() for flag in command), commands
    assert "video_setup" not in capture


def test_a_stage_without_the_setups_proof_is_blocked() -> None:
    with tempfile.TemporaryDirectory(prefix="video-setup-") as directory:
        capture, _ = collect(Path(directory), profile=(1280, 720, 30), video_setup=GPU)
    assert "run_evidence:video_setup_profile" in blocked_on(capture["video_setup"]), blocked_on(capture["video_setup"])
    for reason, record in (("path", {**PROVEN, "presented_paths": ["gpu_zero_copy", "software"]}),
                           ("path", {**PROVEN, "presented_paths": []}),
                           ("profile", {**PROVEN, "negotiated_profiles": []}),
                           ("mismatch", {**PROVEN, "name": "other"}), ("missing", None),
                           ("mismatch", []), ("mismatch", {}), ("mismatch", {**PROVEN, "name": []})):
        blocked = blocked_on(record)
        assert f"run_evidence:video_setup_{reason}" in blocked, (record, blocked)
        # The document itself stays valid: build_result checks it against its schema.
        assert "run_evidence:video_setup_" in blocked_on(record, None), record


def test_a_requested_setup_must_be_in_the_capture() -> None:
    assert result({})["verdict"] == "PASS"  # a default stage
    assert result({"video_setup": PROVEN}, GPU)["verdict"] == "PASS"
    assert result({}, GPU)["blocked_on"] == "unavailable_metric:run_evidence:video_setup_missing"


def test_the_result_schemas_know_the_record() -> None:
    for path in (schema.SCHEMA_V3, schema.SCHEMA_V4):
        known = json.loads(Path(path).read_text(encoding="utf-8"))["properties"]["video_setup"]
        assert set(known["required"]) == set(PROVEN), path
        assert not schema.validate(PROVEN, known), path


def test_the_chain_passes_the_setup_to_each_stage() -> None:
    base = dict.fromkeys(("media_type", "media_component", "geo_uri", "receiver", "display", "store",
                          "build_dir", "provenance", "display_env", "phone_id", "ap_interface",
                          "ap_channel"))
    args = argparse.Namespace(**base, launcher="launcher", transport="wired", host="h", port="p",
                              phone_serial="s", drive_smoke="d", media_uri="m", interval=5,
                              out=Path("out"))
    assert "--video-setup" not in chain.stage_command(args, 1800)
    args.video_setup = GPU
    command = chain.stage_command(args, 1800)
    assert command[command.index("--video-setup") + 1] == GPU, command


def test_the_launcher_gates_on_the_setup_and_forwards_it() -> None:
    for name in video_setup.SETUPS:
        subprocess.run([sys.executable, "-B", str(ROOT / "tools/perf/aa_video_setup.py"), name], check=True)
    for row, profile in video_setup.LIVE_PROFILES.items():
        setup = video_setup.SETUPS[f"{row}-gpu_zero_copy"]
        assert setup.receiver_flags == ["--video-profiles", profile, "--exact-video-profiles"], setup
        assert setup.display_flags == ["--video-path=gpu_zero_copy", "--video-profiles", profile], setup
    with tempfile.TemporaryDirectory(prefix="video-setup-") as directory:
        root = Path(directory)
        stub_dir, log = launcher_fixture.stub_ssh(root)
        path = launcher_fixture.drive_smoke_record(root)

        def stage(*extra: str) -> subprocess.CompletedProcess:
            log.unlink(missing_ok=True)
            env = {"PATH": f"{stub_dir}:/usr/bin:/bin", "AA_PERF_HOST": "fake.local",
                   "AA_DISPLAY": ":0", "STUB_CAPTURE": str(launcher_fixture.live_capture(root)),
                   "STUB_CACHE": str(launcher_fixture.release(root) / "CMakeCache.txt"),
                   "STUB_RECEIVER_SHA": "a" * 64, "STUB_DISPLAY_SHA": "b" * 64}
            return subprocess.run(
                ["bash", str(launcher_fixture.SHELL), "--mode", "wired", "--duration", "1s",
                 "--out", str(root / "result.json"), "--drive-smoke", str(path),
                 "--phone-serial", "TESTPHONE01", "--media-uri", "file:///sdcard/Music/fixture.opus",
                 "--media-component", "org.example.player/.Play",
                 "--build-dir", str(root / "build-release"), *extra],
                capture_output=True, text=True, timeout=120, env=env, check=False)

        refused = stage("--video-setup", GPU)  # a default smoke
        assert refused.returncode == 3 and "drive_smoke_configuration" in refused.stderr, refused.stderr
        assert "python3 - " not in log.read_text(), "the collector must not start"
        record = json.loads(path.read_text(encoding="utf-8"))
        setup = video_setup.SETUPS[GPU]
        record["video_profiles"] = setup.offer
        record["configuration"].update(receiver_flags=setup.receiver_flags,
                                       display_flags=setup.display_flags)
        record["video_setup"] = PROVEN
        path.write_text(json.dumps(record), encoding="utf-8")
        admitted = stage("--video-setup", GPU)
        assert "drive smoke: PASS" in admitted.stderr, admitted.stderr
        assert f"--video-setup '{GPU}'" in log.read_text()
        # The stand-in's capture proves no setup, so the stage is BLOCKED, live or replayed.
        assert admitted.returncode == 3, admitted.stdout + admitted.stderr
        doc = json.loads((root / "result.json").read_text(encoding="utf-8"))
        assert "run_evidence:video_setup_missing" in doc["blocked_on"], doc["blocked_on"]
        replay = ["bash", str(launcher_fixture.SHELL), "--mode", "wired", "--capture",
                  str(launcher_fixture.NOMINAL), "--out", str(root / "replay.json")]
        for extra, code in (([], 0), (["--video-setup", GPU], 3)):
            done = subprocess.run([*replay, *extra], capture_output=True, text=True, timeout=60,
                                  check=False)
            assert done.returncode == code, (extra, done.stdout, done.stderr)
        assert stage("--video-setup", "4k").returncode == 2


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} video setup tests")
