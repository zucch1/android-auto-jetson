#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Strict thermal coverage and retirement of the Nano availability exception."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

from test_v2_coverage import result, synthetic
import aa_perf_schema as schema

RETIRED = "orin-nano-cv-unavailable/1"
ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools/perf"


def six_zone_capture() -> dict:
    raw = synthetic(20)
    for sample in raw["samples"]:
        sample["thermal_zones"] = [
            {"zone": f"thermal_zone{index}:{family}-thermal", "temp_c": 45.0 + index}
            for index, family in enumerate(("cpu", "gpu", "soc0", "soc1", "soc2", "tj"))
        ]
    return raw


def test_strict_accepts_current_six_zone_inventory() -> None:
    doc = result(six_zone_capture())
    assert doc["verdict"] == "PASS", doc["blocked_on"]
    coverage = doc["measurement_coverage"]
    assert coverage["policy"] == "active-window-coverage/1"
    assert coverage["thermal"]["valid"] == coverage["sampling"]["count"]
    assert doc["thermal_state"]["peak_c"] == 50.0
    assert len(doc["thermal_state"]["zones"]) == 6
    assert not schema.validate(doc, schema.load_schema(schema.DEFAULT_SCHEMA))


def test_missing_reading_blocks_even_in_a_cv_zone() -> None:
    for index in (0, 6):
        raw = six_zone_capture()
        for sample in raw["samples"]:
            sample["thermal_zones"].append({"zone": "thermal_zone6:cv0-thermal", "temp_c": 47.0})
        raw["samples"][1]["thermal_zones"][index]["temp_c"] = None
        doc = result(raw)
        assert doc["verdict"] == "BLOCKED"
        assert "coverage:thermal" in doc["named_gaps"]
        assert doc["measurement_coverage"]["thermal"]["missing"] == 1


def test_zone_appearing_or_disappearing_blocks_coverage() -> None:
    for appears in (False, True):
        raw = six_zone_capture()
        zones = raw["samples"][1]["thermal_zones"]
        if appears:
            zones.append({"zone": "thermal_zone6:cv0-thermal", "temp_c": 47.0})
        else:
            zones.pop()
        doc = result(raw)
        assert doc["verdict"] == "BLOCKED"
        assert "coverage:thermal" in doc["named_gaps"]
        assert doc["measurement_coverage"]["thermal"]["missing"] == 1


def test_retired_selection_fails_at_every_entry_point() -> None:
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "output"
        output_args = ["--out", str(out)]
        commands = [
            ["bash", str(TOOLS / "aa-projection-perf.sh"), *output_args],
            [sys.executable, "-B", str(TOOLS / "aa_perf_report.py"),
             "--capture", str(out), *output_args],
            [sys.executable, "-B", str(TOOLS / "aa_projection_collect.py"),
             "--receiver", "unused", "--port", "1-2.1", "--duration-seconds", "20", "--state-dir", str(out)],
            [sys.executable, "-B", str(TOOLS / "aa_soak_chain.py"), *output_args,
             "--phone-serial", "unused", "--drive-smoke", "unused", "--media-uri", "unused",
             "--media-component", "unused"],
        ]
        for command in commands:
            process = subprocess.run(command + ["--thermal-policy", RETIRED], capture_output=True,
                                     text=True, timeout=15, check=False)
            assert process.returncode == 2, (command, process.stderr)
            assert f"{RETIRED} is retired" in process.stderr
            assert "strict-all-zones" in process.stderr
            assert not out.exists()


def test_offline_replay_reports_retirement_without_relabeling() -> None:
    raw = six_zone_capture()
    with tempfile.TemporaryDirectory() as directory:
        source, output = Path(directory) / "input.json", Path(directory) / "output.json"
        source.write_text(json.dumps(raw), encoding="utf-8")
        command = ["bash", str(TOOLS / "aa-projection-perf.sh"), "--mode", "wired",
                   "--capture", str(source), "--out", str(output)]
        strict = subprocess.run(command + ["--thermal-policy", "strict-all-zones"],
                                capture_output=True, text=True, timeout=15, check=False)
        assert strict.returncode == 0, strict.stderr
        assert json.loads(output.read_text(encoding="utf-8"))["qualification_status"] == "OFFLINE_ONLY"
        output.unlink()

        raw["thermal_policy"] = {"profile": RETIRED}
        source.write_text(json.dumps(raw), encoding="utf-8")
        retired = subprocess.run(command, capture_output=True, text=True, timeout=15, check=False)
        assert retired.returncode == 4, retired.stderr
        assert f"{RETIRED} is retired" in retired.stderr
        assert not output.exists()


def test_offline_report_validation_names_retired_coverage_policy() -> None:
    doc = result(six_zone_capture())
    doc["measurement_coverage"]["policy"] = f"active-window-coverage/{RETIRED}"
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "report.json"
        report.write_text(json.dumps(doc), encoding="utf-8")
        process = subprocess.run(
            [sys.executable, "-B", str(TOOLS / "aa_perf_schema.py"), "validate-default", str(report)],
            capture_output=True, text=True, timeout=15, check=False,
        )
        assert process.returncode == 1, process.stderr
        assert f"{RETIRED} is retired" in process.stderr


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} thermal retirement tests")
