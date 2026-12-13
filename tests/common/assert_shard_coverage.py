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
    ("wired_drive_smoke", 4, ROOT / "tests/wired_qa", "test*.py"),
    ("wireless_qa_transport", 4, ROOT / "tests/wireless_qa", "test*.py"),
    ("wired_qualification", 6, ROOT / "tests/qualification", "test*.py"),
    ("wired_recovery_qa_gates", 4, ROOT / "tests/wired_e2e", "test_recovery_qa_gates.py"),
]

SECOND_MODULE_FIXTURES = {
    "wired_drive_smoke": "test_drive_smoke.py",
    "wireless_qa_transport": "test_wireless_transport.py",
    "wired_qualification": "test_privacy.py",
}

SERIAL_WIRED_RECEIVER_TIMING_CASES = (
    "WiredReceiver.StdoutLogLosslessSubmitIsBoundedOnceRunningStopsWithAStuckSink",
    "WiredReceiver.StdoutLogFinishIsBoundedWhenTheSinkNeverReturns",
    "WiredReceiver.StdoutLogMediaTelemetryNeverBlocksOnAStalledSink",
    "WiredReceiver.VideoOutletPerAccessUnitObserverNeverBlocksOnAFullStalledStdoutQueue",
    "WiredReceiver.StdoutLogShutdownWaitStillDeliversOnAHealthySink",
    "WiredReceiver.StdoutLogShutdownDropFailsFinishAfterSinkRecoversAndDrains",
    "WiredReceiver.StdoutLogFinishAbandonsStalledSinkWithParkedRecords",
)

SERIAL_TARGET_SAFETY_TIMING_SUITES = (
    "target_safety_acquire_blockers",
    "target_safety_acquire_integrity",
    "target_safety_ceiling_budget",
    "target_safety_ceiling_guard",
    "target_safety_ceiling_stdin",
    "target_safety_ceiling_window",
    "target_safety_diag_frames",
    "target_safety_diag_heartbeat",
    "target_safety_diag_writer",
    "target_safety_sizing_collector",
    "target_safety_sizing_rss_lifecycle",
)

_CMAKE_TOKEN_RE = re.compile(r'\[=\[(.*?)\]=\]|"((?:[^"\\]|\\.)*)"|([^\s()]+)')


def _parse_add_test_tokens(text: str, name: str) -> list[str]:
    match = re.search(rf'add_test\((?:\[=\[{re.escape(name)}\]=\]|{re.escape(name)})(?=\s)([^\n]*)\)', text)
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


def _assert_second_module_selected(suite_prefix: str, total: int, src: Path, pattern: str) -> None:
    """Verify a newly added second test module in a directory-wide suite is selected by a shard."""
    extra_mod_name = "testOtherRegression"
    extra_cls_name = "_ExtraModuleTestCase"
    extra_case_name = "test_second_module_is_selected"
    extra_code = (
        "import unittest\n\n\n"
        f"class {extra_cls_name}(unittest.TestCase):\n"
        f"    def {extra_case_name}(self):\n"
        "        pass\n"
    )
    saved_orig = sys.modules.pop(src.stem, None)
    saved_extra = sys.modules.pop(extra_mod_name, None)
    saved_path = list(sys.path)
    try:
        with tempfile.TemporaryDirectory(prefix=f"aa-{suite_prefix}-mod-check-") as tmp:
            tmp_dir = Path(tmp)
            shutil.copy2(src, tmp_dir / src.name)
            (tmp_dir / f"{extra_mod_name}.py").write_text(extra_code, encoding="utf-8")

            union_ids: list[str] = []
            for idx in range(1, total + 1):
                _, _, selected = select_cases_for_argv([
                    "--start-dir",
                    str(tmp_dir),
                    "--pattern",
                    pattern,
                    "--shard",
                    f"{idx}/{total}",
                ])
                union_ids.extend(case.id() for case in selected)

            expected_extra_id = f"{extra_mod_name}.{extra_cls_name}.{extra_case_name}"
            assert union_ids.count(expected_extra_id) == 1, (
                f"{suite_prefix}: expected {expected_extra_id} in exactly one shard, got {union_ids.count(expected_extra_id)}"
            )
            assert len(union_ids) == len(set(union_ids)), f"{suite_prefix}: duplicate test IDs in scratch shards"
    finally:
        sys.modules.pop(src.stem, None)
        sys.modules.pop(extra_mod_name, None)
        if saved_orig is not None:
            sys.modules[src.stem] = saved_orig
        if saved_extra is not None:
            sys.modules[extra_mod_name] = saved_extra
        sys.path[:] = saved_path


def _extract_gtest_filter(tokens: list[str], name: str) -> str:
    for token in tokens:
        if token.startswith("--gtest_filter="):
            return token.split("=", 1)[1]
    raise AssertionError(f"{name}: missing --gtest_filter= in {tokens}")


def _assert_run_serial(text: str, name: str) -> None:
    props = re.search(
        rf'set_tests_properties\((?:\[=\[{re.escape(name)}\]=\]|{re.escape(name)})(?=\s)[^\n]*\)',
        text,
    )
    assert props is not None and 'RUN_SERIAL "TRUE"' in props.group(0), (
        f"{name} must be RUN_SERIAL: {props and props.group(0)}"
    )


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
        if prefix in SECOND_MODULE_FIXTURES:
            _assert_second_module_selected(prefix, total, start_dir / SECOND_MODULE_FIXTURES[prefix], pattern)

    _assert_second_recovery_testcase_selected()

    # Verify tight-clock cases remain serial.
    _assert_run_serial(text, "wired_perf_measurement_freeze")
    _assert_run_serial(text, "wired_receiver")
    for suite in SERIAL_TARGET_SAFETY_TIMING_SUITES:
        _assert_run_serial(text, suite)

    # #418: wired_receiver is split into disjoint explicit-case entries plus the exact complement,
    # so every WiredReceiver/ReceiverAudioDispatch case still runs in exactly one entry. All of
    # them keep real-clock bounds, so all are RUN_SERIAL.
    split_names = ("wired_receiver_unit", "wired_receiver_stall", "wired_receiver_real_clock")
    split_cases: dict[str, list[str]] = {}
    for split in split_names:
        split_filter = _extract_gtest_filter(_parse_add_test_tokens(text, split), split)
        split_cases[split] = split_filter.split(":")
        assert all(re.fullmatch(r"WiredReceiver\.[A-Za-z0-9_]+", case) for case in split_cases[split]), (
            f"{split} must list explicit positive WiredReceiver cases: {split_filter}"
        )
        assert len(split_cases[split]) == len(set(split_cases[split])), f"{split}: duplicate case"
    all_split = [case for split in split_names for case in split_cases[split]]
    assert len(all_split) == len(set(all_split)), "a case is listed in more than one wired_receiver split entry"
    serial_tokens = _parse_add_test_tokens(text, "wired_receiver")
    serial_filter = _extract_gtest_filter(serial_tokens, "wired_receiver")
    assert serial_filter == "WiredReceiver.*:ReceiverAudioDispatch.*-" + ":".join(all_split), (
        f"wired_receiver must be the exact complement of its split entries: {serial_filter}"
    )
    for split in ("wired_receiver_stall", "wired_receiver_real_clock"):
        _assert_run_serial(text, split)
    unit_cases = set(split_cases["wired_receiver_unit"])
    for case in SERIAL_WIRED_RECEIVER_TIMING_CASES:
        assert case not in unit_cases, f"{case} must stay in a serial wired_receiver entry, not wired_receiver_unit"

    print("unittest shard coverage: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
