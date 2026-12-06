#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify every sharded Python unittest suite is registered completely and exhaustively."""
from __future__ import annotations

import re
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUNNER = Path(__file__).resolve().parent / "run_unittest_shard.py"
sys.path.insert(0, str(Path(__file__).resolve().parent))

from run_unittest_shard import discover_sorted_cases, parse_shard, select_cases_for_argv  # noqa: E402

SHARDED_SUITES = [
    ("wired_drive_smoke", 4, ROOT / "tests/wired_qa", "test_drive_smoke.py"),
    ("wireless_qa_transport", 4, ROOT / "tests/wireless_qa", "test_wireless_transport.py"),
    ("wired_qualification", 6, ROOT / "tests/qualification", "test_*.py"),
    ("wired_recovery_qa_gates", 4, ROOT / "tests/wired_e2e", "test_recovery_qa_gates.py"),
]

_CMAKE_TOKEN_RE = re.compile(r'\[=\[(.*?)\]=\]|"((?:[^"\\]|\\.)*)"|([^\s()]+)')


def _parse_add_test_tokens(text: str, name: str) -> list[str]:
    match = re.search(rf'add_test\((?:\[=\[)?{re.escape(name)}(?:\]=\])?([^\n]*)\)', text)
    assert match is not None, f"missing CTest registration for {name}"
    tokens: list[str] = []
    for bracket, quoted, bare in _CMAKE_TOKEN_RE.findall(match.group(1)):
        if bracket:
            tokens.append(bracket)
        elif quoted:
            tokens.append(quoted.replace('\\"', '"').replace("\\\\", "\\"))
        else:
            tokens.append(bare)
    return tokens


def _extract_runner_argv(tokens: list[str], name: str) -> list[str]:
    for idx, token in enumerate(tokens):
        try:
            if Path(token).resolve() == RUNNER:
                return tokens[idx + 1 :]
        except OSError:
            continue
    raise AssertionError(
        f"{name} must invoke {RUNNER} so discovery and selection match coverage checks: {tokens}"
    )


def _assert_second_recovery_testcase_selected() -> None:
    """Verify a newly added second TestCase in test_recovery_qa_gates.py is selected by a shard."""
    src = ROOT / "tests/wired_e2e/test_recovery_qa_gates.py"
    extra_case_name = "test_second_case_is_selected"
    extra_cls_name = "_ExtraRecoveryQaTestCase"
    extra_code = (
        f"\n\nclass {extra_cls_name}(unittest.TestCase):\n"
        f"    def {extra_case_name}(self):\n"
        f"        pass\n"
    )
    saved_mod = sys.modules.pop("test_recovery_qa_gates", None)
    saved_path = list(sys.path)
    try:
        with tempfile.TemporaryDirectory(prefix="aa-recovery-shard-check-") as tmp:
            tmp_dir = Path(tmp)
            dst = tmp_dir / "test_recovery_qa_gates.py"
            shutil.copy2(src, dst)
            with dst.open("a", encoding="utf-8") as fh:
                fh.write(extra_code)

            union_ids: list[str] = []
            for idx in range(1, 5):
                _, _, selected = select_cases_for_argv([
                    "--start-dir",
                    str(tmp_dir),
                    "--pattern",
                    "test_recovery_qa_gates.py",
                    "--shard",
                    f"{idx}/4",
                ])
                union_ids.extend(case.id() for case in selected)

            expected_extra_id = f"test_recovery_qa_gates.{extra_cls_name}.{extra_case_name}"
            assert union_ids.count(expected_extra_id) == 1, (
                f"expected {expected_extra_id} to be selected in exactly one shard, got {union_ids.count(expected_extra_id)}"
            )
            assert len(union_ids) == len(set(union_ids)), "duplicate test IDs in scratch recovery shards"
    finally:
        sys.modules.pop("test_recovery_qa_gates", None)
        if saved_mod is not None:
            sys.modules["test_recovery_qa_gates"] = saved_mod
        sys.path[:] = saved_path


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
            tokens = _parse_add_test_tokens(text, name)
            runner_argv = _extract_runner_argv(tokens, name)
            args, _, selected = select_cases_for_argv(runner_argv)
            assert args.start_dir.resolve() == start_dir.resolve(), (
                f"{name} --start-dir mismatch: {args.start_dir} != {start_dir}"
            )
            assert args.pattern == pattern, f"{name} --pattern mismatch: {args.pattern!r} != {pattern!r}"
            assert parse_shard(args.shard) == (idx, total), (
                f"{name} --shard mismatch: {args.shard!r} != '{idx}/{total}'"
            )
            registered_shards.append(idx)
            union_ids.extend(case.id() for case in selected)

        assert registered_shards == list(range(1, total + 1)), (prefix, registered_shards)
        assert len(union_ids) == len(set(union_ids)), f"{prefix}: duplicate test IDs across shards"
        assert sorted(union_ids) == expected_ids, f"{prefix}: shard union differs from unittest discover"

    _assert_second_recovery_testcase_selected()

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
