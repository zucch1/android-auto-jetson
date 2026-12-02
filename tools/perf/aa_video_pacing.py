#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Presentation pacing against the receiver's schedule (#85 PR 7, docs/gpu-video.md §12).

Report only; it gates nothing. The receiver logs, for every frame it held,
the slot it scheduled it for (``video_release``: ``timestamp_ns``, the wire
timestamp; ``slot_ns``, content time + hold; ``arrived_ns``; ``released_ns``;
``stream_epoch``). The display logs what it did with each frame:
``video_presented`` (``scheduled_ns`` is the same wire timestamp,
``completed_ns`` the paint end), and for every frame it never drew a
``video_superseded`` or ``video_stream_discarded`` record (offered and lost
times, the frame that replaced it, the oldest frame owed a pass, the last pass
and the presenter's refresh, ``null`` when unknown). Both use the steady clock
of one host. This joins the two on the wire timestamp:

* lateness of a presented frame = paint end - its slot. It includes socket,
  decode and presenter time; nothing is inferred from the frames themselves,
  so a backlog draining slowly stays late and a longer hold is not lateness;
* late: painted more than LATE_REFRESHES (2) presenter refreshes after the
  slot: one refresh is allowed for socket and decode, one for waiting for the
  next pass (unknown refresh: not judged);
* spacing error: for consecutive presented frames, |paint spacing - slot
  spacing| (smoothness against the schedule);
* the cause of each lost frame, the first that applies:
  ``stream_end`` (the stream ended while it was pending),
  ``stream_change`` (it and its replacement belong to different receiver streams),
  ``presenter_stall`` (no pass for 1.5 refreshes since the oldest frame owed one),
  ``unjoined`` (no slot for it or, where needed, for its replacement),
  ``indeterminate`` (refresh unknown, or no pass yet in this stream to show
  the presenter's phase),
  ``late`` (it entered the mailbox more than a refresh after its slot),
  ``source_burst`` (the two slots are under half a refresh apart),
  ``phase_collision`` (both on schedule and spaced, but no pass fell between).

Receiver media telemetry is rate-limited and may drop records (counted in its
media_telemetry_dropped records); a frame without a slot is reported as
unjoined, never guessed.
"""
from __future__ import annotations

import argparse
import json
import sys
from collections import Counter
from collections.abc import Iterable
from pathlib import Path

CAUSES = ("stream_end", "stream_change", "presenter_stall", "unjoined", "indeterminate", "late",
          "source_burst", "phase_collision")
LOST_EVENTS = ("video_superseded", "video_stream_discarded")
LATE_REFRESHES = 2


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


def _percentile(values: list[int], share: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    index = min(len(ordered) - 1, int(len(ordered) * share))
    return ordered[index] / 1e6


def slots_by_timestamp(receiver: Iterable[dict]) -> tuple[dict[int, dict], int]:
    """Release records by wire timestamp; a timestamp seen twice is ambiguous and dropped."""
    slots: dict[int, dict] = {}
    ambiguous: set[int] = set()
    for event in receiver:
        if event.get("event") != "video_release":
            continue
        stamp, slot = _int(event.get("timestamp_ns")), _int(event.get("slot_ns"))
        if stamp is None or slot is None:
            continue
        if stamp in slots or stamp in ambiguous:
            ambiguous.add(stamp)
            slots.pop(stamp, None)
            continue
        slots[stamp] = event
    return slots, len(ambiguous)


def classify(lost: dict, slots: dict[int, dict]) -> str:
    if lost.get("event") == "video_stream_discarded":
        return "stream_end"
    a = slots.get(_int(lost.get("timestamp_ns")))
    b = slots.get(_int(lost.get("by_timestamp_ns")))
    if a is not None and b is not None and a.get("stream_epoch") != b.get("stream_epoch"):
        return "stream_change"
    refresh = _int(lost.get("refresh_ns"))
    if refresh is not None and refresh <= 0:
        refresh = None
    lost_ns, owed = _int(lost.get("lost_ns")), _int(lost.get("owed_since_ns"))
    if refresh is not None and lost_ns is not None and owed is not None and 2 * (lost_ns - owed) >= 3 * refresh:
        return "presenter_stall"
    if a is None:
        return "unjoined"
    if refresh is None:
        return "indeterminate"
    offered = _int(lost.get("offered_ns"))
    if offered is not None and offered - a["slot_ns"] > refresh:
        return "late"
    if b is None:
        return "unjoined"
    if 2 * (b["slot_ns"] - a["slot_ns"]) < refresh:
        return "source_burst"
    if _int(lost.get("last_pass_ns")) is None:
        return "indeterminate"
    return "phase_collision"


def analyze(receiver: Iterable[dict], display: Iterable[dict]) -> dict:
    display = list(display)
    slots, ambiguous = slots_by_timestamp(receiver)
    refreshes = [_int(e.get("refresh_ns")) for e in display
                 if e.get("event") in (*LOST_EVENTS, "video_pacing")]
    known = [r for r in refreshes if r is not None and r > 0]
    # The presenter's refresh for judging painted frames: the last one it reported.
    refresh = known[-1] if known else None

    lateness: list[int] = []
    late = 0
    unjoined_presented = 0
    spacing: list[int] = []
    previous: tuple[int, int] | None = None
    presented = 0
    for event in display:
        if event.get("event") != "video_presented":
            continue
        presented += 1
        stamp, done = _int(event.get("scheduled_ns")), _int(event.get("completed_ns"))
        slot = slots.get(stamp)
        if slot is None or done is None:
            unjoined_presented += 1
            previous = None
            continue
        value = done - slot["slot_ns"]
        lateness.append(value)
        if refresh is not None and value > LATE_REFRESHES * refresh:
            late += 1
        if previous is not None:
            spacing.append(abs((done - previous[0]) - (slot["slot_ns"] - previous[1])))
        previous = (done, slot["slot_ns"])

    causes = Counter({cause: 0 for cause in CAUSES})
    lost = [e for e in display if e.get("event") in LOST_EVENTS]
    for event in lost:
        causes[classify(event, slots)] += 1
    dropped = [e for e in display if e.get("event") == "telemetry_droppable_dropped"]
    summaries = [e for e in display if e.get("event") == "video_pacing"]
    return {
        "refresh_ns": refresh,
        "release_records": len(slots),
        "ambiguous_timestamps": ambiguous,
        "presented": presented,
        "presented_joined": len(lateness),
        "presented_unjoined": unjoined_presented,
        "late": late if refresh is not None and lateness else None,
        "lateness_ms": {"p50": _percentile(lateness, 0.50), "p99": _percentile(lateness, 0.99),
                        "max": max(lateness) / 1e6 if lateness else None},
        "spacing_error_ms": {"p50": _percentile(spacing, 0.50), "p99": _percentile(spacing, 0.99),
                             "max": max(spacing) / 1e6 if spacing else None},
        "lost": len(lost),
        "causes": dict(causes),
        "display_records_dropped": (sum(_int(e.get("dropped")) or 0 for e in dropped)
                                    or (_int(summaries[-1].get("records_dropped")) if summaries else 0) or 0),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--receiver", type=Path, required=True, help="receiver JSONL log")
    parser.add_argument("--display", type=Path, required=True, help="display JSONL log")
    args = parser.parse_args(argv)
    print(json.dumps(analyze(read_jsonl(args.receiver), read_jsonl(args.display)), sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
