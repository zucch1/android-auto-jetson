#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Presentation pacing against the receiver's schedule (#85 PR 7, docs/gpu-video.md §12).

Report only; it gates nothing. Both inputs are the opt-in pacing files, never
the qualification logs:

* the receiver's (``AA_RECEIVER_PACING_LOG``): one ``video_release`` per held
  frame: ``frame`` (the AU id that crosses the video socket), ``timestamp_ns``
  (the wire timestamp), ``stream_epoch``, ``slot_ns`` (content time + hold),
  ``arrived_ns``, ``released_ns``;
* the display's (``AA_DISPLAY_PACING_LOG``): one ``video_outcome`` per offered
  frame, ``kind`` presented, superseded or discarded, with ``frame``,
  ``timestamp_ns``, ``offered_ns``, ``at_ns`` (drawn, replaced or discarded),
  the replacement (``by_frame``, ``by_timestamp_ns``), the oldest frame owed a
  pass, the last pass and the presenter's refresh at that moment (``null``:
  unknown).

Each file ends with ``pacing_log_end``, its drop count and its ``io_errors``
(records whose write failed, failed flushes; sticky). A file without that
line, or with io_errors or dropped other than 0, is incomplete (a dropped
record, or a gpu_upload report lost before it was written, leaves outcomes
missing or misattributed): ``complete`` is false and
its figures are not evidence. Both use the steady
clock of one host. A display record joins a receiver record only when both
the AU id and the wire timestamp match; a duplicate key is dropped as
ambiguous, and a frame without a match is ``unjoined``, never matched to
another stream.

* lateness of a presented frame = paint - its slot (socket, decode and
  presenter time; nothing is inferred from the frames, so a backlog draining
  slowly stays late and a longer hold is not lateness);
* late: more than LATE_REFRESHES (2) of that paint's refreshes after the slot,
  one for socket and decode and one for the next pass (unknown refresh: not
  judged);
* spacing error: |paint spacing - slot spacing| of consecutive presented frames;
* the cause of each frame not presented, the first that applies:
  ``discarded`` (the presenter dropped it at a stream end),
  ``stream_change`` (it and its replacement belong to different receiver streams),
  ``presenter_stall`` (no pass for 1.5 refreshes since the oldest frame owed one),
  ``unjoined`` (no slot for it or for its replacement),
  ``late`` (it entered the mailbox more than a refresh after its slot),
  ``source_burst`` (the two slots are under half a refresh apart),
  ``phase_collision`` (both on time, at most a refresh after their slots, and
  the presenter's next expected pass after the first fell before the second
  arrived; the anchor is the last pass at the current refresh, which the
  display forgets on a refresh change or a stream end, and no older than
  ANCHOR_REFRESHES periods before the first offer),
  ``indeterminate`` (anything else, including an unknown refresh or no pass
  yet to give the presenter's phase).
"""
from __future__ import annotations

import argparse
import json
import sys
from collections import Counter
from collections.abc import Iterable
from pathlib import Path

CAUSES = ("discarded", "stream_change", "presenter_stall", "unjoined", "late", "source_burst",
          "phase_collision", "indeterminate")
LATE_REFRESHES = 2
ANCHOR_REFRESHES = 4


def read_jsonl(path: Path) -> list[dict]:
    out = []
    for line in path.read_text(errors="replace").splitlines():
        if not line.startswith("{"):
            continue
        try:
            value = json.loads(line)
        except ValueError:
            continue
        if isinstance(value, dict):
            out.append(value)
    return out


def _int(value) -> int | None:
    return value if type(value) is int else None


def _positive(value) -> int | None:
    value = _int(value)
    return value if value is not None and value > 0 else None


def _percentile(values: list[int], share: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * share))] / 1e6


def releases_by_key(receiver: Iterable[dict]) -> tuple[dict[tuple[int, int], dict], int]:
    """Release records by (AU id, wire timestamp); a key seen twice is ambiguous and dropped."""
    out: dict[tuple[int, int], dict] = {}
    ambiguous: set[tuple[int, int]] = set()
    for event in receiver:
        if event.get("event") != "video_release":
            continue
        frame, stamp, slot = _int(event.get("frame")), _int(event.get("timestamp_ns")), _int(event.get("slot_ns"))
        if frame is None or stamp is None or slot is None:
            continue
        key = (frame, stamp)
        if key in out or key in ambiguous:
            ambiguous.add(key)
            out.pop(key, None)
            continue
        out[key] = event
    return out, len(ambiguous)


def _key(frame, stamp) -> tuple[int, int] | None:
    frame, stamp = _int(frame), _int(stamp)
    return None if frame is None or stamp is None else (frame, stamp)


def classify(outcome: dict, releases: dict[tuple[int, int], dict]) -> str:
    if outcome.get("kind") == "discarded":
        return "discarded"
    a = releases.get(_key(outcome.get("frame"), outcome.get("timestamp_ns")))
    b = releases.get(_key(outcome.get("by_frame"), outcome.get("by_timestamp_ns")))
    if a is not None and b is not None and a.get("stream_epoch") != b.get("stream_epoch"):
        return "stream_change"
    refresh = _positive(outcome.get("refresh_ns"))
    at, owed = _int(outcome.get("at_ns")), _int(outcome.get("owed_since_ns"))
    if refresh is not None and at is not None and owed is not None and 2 * (at - owed) >= 3 * refresh:
        return "presenter_stall"
    if a is None or b is None:
        return "unjoined"
    if refresh is None:
        return "indeterminate"
    offered = _int(outcome.get("offered_ns"))
    if offered is None or at is None:
        return "indeterminate"
    if offered - a["slot_ns"] > refresh:
        return "late"
    if 2 * (b["slot_ns"] - a["slot_ns"]) < refresh:
        return "source_burst"
    last_pass = _positive(outcome.get("last_pass_ns"))
    if last_pass is None or at - b["slot_ns"] > refresh or offered - last_pass > ANCHOR_REFRESHES * refresh:
        return "indeterminate"
    # The presenter's next expected pass after the first frame arrived.
    expected = last_pass + ((offered - last_pass) // refresh + 1) * refresh
    if offered < expected <= at:
        return "phase_collision"
    return "indeterminate"


def analyze(receiver: Iterable[dict], display: Iterable[dict]) -> dict:
    receiver, display = list(receiver), list(display)
    releases, ambiguous = releases_by_key(receiver)
    outcomes = [e for e in display if e.get("event") == "video_outcome"]
    receiver_end = next((e for e in receiver if e.get("event") == "pacing_log_end"), None)
    display_end = next((e for e in display if e.get("event") == "pacing_log_end"), None)

    lateness: list[int] = []
    late = unjudged = unjoined = 0
    spacing: list[int] = []
    previous: tuple[int, int] | None = None
    presented = 0
    causes = Counter({cause: 0 for cause in CAUSES})
    for outcome in outcomes:
        if outcome.get("kind") != "presented":
            causes[classify(outcome, releases)] += 1
            continue
        presented += 1
        release = releases.get(_key(outcome.get("frame"), outcome.get("timestamp_ns")))
        at = _int(outcome.get("at_ns"))
        if release is None or at is None:
            unjoined += 1
            previous = None
            continue
        value = at - release["slot_ns"]
        lateness.append(value)
        refresh = _positive(outcome.get("refresh_ns"))
        if refresh is None:
            unjudged += 1
        elif value > LATE_REFRESHES * refresh:
            late += 1
        if previous is not None:
            spacing.append(abs((at - previous[0]) - (release["slot_ns"] - previous[1])))
        previous = (at, release["slot_ns"])

    return {
        "release_records": len(releases),
        "ambiguous_keys": ambiguous,
        "outcomes": len(outcomes),
        "presented": presented,
        "presented_joined": len(lateness),
        "presented_unjoined": unjoined,
        "late": late if lateness else None,
        "late_unjudged": unjudged,
        "lateness_ms": {"p50": _percentile(lateness, 0.50), "p99": _percentile(lateness, 0.99),
                        "max": max(lateness) / 1e6 if lateness else None},
        "spacing_error_ms": {"p50": _percentile(spacing, 0.50), "p99": _percentile(spacing, 0.99),
                             "max": max(spacing) / 1e6 if spacing else None},
        "lost": len(outcomes) - presented,
        "causes": dict(causes),
        "receiver_dropped": _int(receiver_end.get("dropped")) if receiver_end else None,
        "display_dropped": _int(display_end.get("dropped")) if display_end else None,
        "receiver_io_errors": _int(receiver_end.get("io_errors")) if receiver_end else None,
        "display_io_errors": _int(display_end.get("io_errors")) if display_end else None,
        "complete": all(end is not None and _int(end.get("io_errors")) == 0 and _int(end.get("dropped")) == 0
                        for end in (receiver_end, display_end)),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--receiver", type=Path, required=True, help="receiver pacing file")
    parser.add_argument("--display", type=Path, required=True, help="display pacing file")
    args = parser.parse_args(argv)
    print(json.dumps(analyze(read_jsonl(args.receiver), read_jsonl(args.display)), sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
