#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exhaustive-by-construction unittest shard runner.

Discovers every TestCase under --start-dir matching --pattern, sorts cases
deterministically by unittest test ID, and runs shard K/N (1-based, round-robin
by index). Because sharding operates on the full discovered inventory rather
than a hardcoded list of classes or files, newly added TestCase classes and
test*.py modules (unittest's default pattern) are always included.
"""
from __future__ import annotations

import argparse
import sys
import unittest
from pathlib import Path


def _flatten_suite(suite: unittest.TestSuite) -> list[unittest.TestCase]:
    cases: list[unittest.TestCase] = []
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            cases.extend(_flatten_suite(item))
        else:
            cases.append(item)
    return cases


def discover_sorted_cases(start_dir: Path, pattern: str = "test*.py") -> list[unittest.TestCase]:
    resolved = str(start_dir.resolve())
    loader = unittest.TestLoader()
    suite = loader.discover(start_dir=resolved, top_level_dir=resolved, pattern=pattern)
    cases = _flatten_suite(suite)
    cases.sort(key=lambda case: case.id())
    return cases


def parse_shard(spec: str) -> tuple[int, int]:
    parts = spec.split("/", 1)
    if len(parts) != 2:
        raise ValueError(f"invalid --shard {spec!r}: expected K/N")
    shard_idx, shard_total = int(parts[0]), int(parts[1])
    if shard_total < 1 or not (1 <= shard_idx <= shard_total):
        raise ValueError(f"invalid --shard {spec!r}: require 1 <= K <= N")
    return shard_idx, shard_total


def select_shard(cases: list[unittest.TestCase], shard_idx: int, shard_total: int) -> list[unittest.TestCase]:
    return [case for i, case in enumerate(cases) if (i % shard_total) + 1 == shard_idx]


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run shard K/N of a unittest discover inventory.")
    parser.add_argument("--start-dir", required=True, type=Path)
    parser.add_argument("--pattern", default="test*.py")
    parser.add_argument("--shard", required=True, help="1-based shard spec K/N")
    return parser.parse_args(argv)


def select_cases_for_argv(argv: list[str] | None = None) -> tuple[argparse.Namespace, list[unittest.TestCase], list[unittest.TestCase]]:
    """Parse runner CLI arguments, discover all cases, and return (args, all_cases, selected_cases)."""
    args = parse_args(argv)
    shard_idx, shard_total = parse_shard(args.shard)
    cases = discover_sorted_cases(args.start_dir, args.pattern)
    selected = select_shard(cases, shard_idx, shard_total)
    return args, cases, selected


def main(argv: list[str] | None = None) -> int:
    args, cases, selected = select_cases_for_argv(argv)
    if not cases:
        print(f"error: no unittest cases discovered in {args.start_dir} ({args.pattern})", file=sys.stderr)
        return 2
    result = unittest.TextTestRunner(verbosity=2).run(unittest.TestSuite(selected))
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
