#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify every sharded Python unittest suite is registered completely and exhaustively."""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))

from run_unittest_shard import discover_sorted_cases, select_shard  # noqa: E402

SHARDED_SUITES = [
    ("wired_drive_smoke", 4, ROOT / "tests/wired_qa", "test_drive_smoke.py"),
    ("wireless_qa_transport", 4, ROOT / "tests/wireless_qa", "test_wireless_transport.py"),
    ("wired_qualification", 6, ROOT / "tests/qualification", "test_*.py"),
    ("wired_recovery_qa_gates", 4, ROOT / "tests/wired_e2e", "test_recovery_qa_gates.py"),
]


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(f"usage: {argv[0]} <build-dir>", file=sys.stderr)
        return 2
    ctest_file = Path(argv[1]) / "CTestTestfile.cmake"
    if not ctest_file.is_file():
        print(f"error: missing {ctest_file}", file=sys.stderr)
        return 2
    text = ctest_file.read_text(encoding="utf-8")

    for prefix, total, start_dir, pattern in SHARDED_SUITES:
        expected_cases = discover_sorted_cases(start_dir, pattern)
        expected_ids = [case.id() for case in expected_cases]
        assert expected_ids, f"{prefix}: discovered 0 tests in {start_dir}/{pattern}"
        assert not any("ModuleImportFailure" in tid or "_FailedTest" in tid for tid in expected_ids), (
            f"{prefix}: import/discovery failure in {expected_ids}"
        )

        registered_shards: list[int] = []
        union_ids: list[str] = []
        for idx in range(1, total + 1):
            name = f"{prefix}_{idx}"
            # Verify the CTest registration exists and passes --shard idx/total.
            match = re.search(rf'add_test\((?:\[=\[)?{re.escape(name)}(?:\]=\])?[^\n]*\)', text)
            assert match is not None, f"missing CTest registration for {name}"
            assert f'"{idx}/{total}"' in match.group(0) or f"{idx}/{total}" in match.group(0), (
                f"{name} registration missing --shard {idx}/{total}: {match.group(0)}"
            )
            registered_shards.append(idx)
            union_ids.extend(case.id() for case in select_shard(expected_cases, idx, total))

        assert registered_shards == list(range(1, total + 1)), (prefix, registered_shards)
        assert len(union_ids) == len(set(union_ids)), f"{prefix}: duplicate test IDs across shards"
        assert sorted(union_ids) == expected_ids, f"{prefix}: shard union differs from unittest discover"

    # Verify tight-clock cases remain serial.
    freeze_props = re.search(
        r'set_tests_properties\((?:\[=\[)?wired_perf_measurement_freeze(?:\]=\])?[^\n]*\)',
        text,
    )
    assert freeze_props is not None and 'RUN_SERIAL "TRUE"' in freeze_props.group(0), (
        f"wired_perf_measurement_freeze must be RUN_SERIAL: {freeze_props and freeze_props.group(0)}"
    )
    unit_reg = re.search(r'add_test\((?:\[=\[)?wired_receiver_unit(?:\]=\])?[^\n]*\)', text)
    assert unit_reg is not None, "missing wired_receiver_unit registration"
    assert "StdoutLogLossless" not in unit_reg.group(0), (
        f"StdoutLogLosslessSubmitIsBoundedOnceRunningStopsWithAStuckSink must stay serial: {unit_reg.group(0)}"
    )

    print("unittest shard coverage: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
