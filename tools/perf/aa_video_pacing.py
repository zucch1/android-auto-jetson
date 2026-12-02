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
from array import array
import json
import re
import sys
import time
from collections import Counter
from collections.abc import Iterable, Sequence
from pathlib import Path

CAUSES = ("discarded", "stream_change", "presenter_stall", "unjoined", "late", "source_burst",
          "phase_collision", "indeterminate")
LATE_REFRESHES = 2
ANCHOR_REFRESHES = 4
RECEIVER_LOG_NAME = "receiver-pacing.jsonl"
DISPLAY_LOG_NAME = "display-pacing.jsonl"
MAX_FILE_BYTES = 128 * 1024 * 1024
MAX_RECORDS = 1_000_000
MAX_WALL_SECONDS = 15.0
_TIME_CHECK_MASK = 0xFFF
_RUN_ID_RE = re.compile(r"[^A-Za-z0-9._-]+")
_OUTCOME_KINDS = frozenset({"presented", "superseded", "discarded"})


class _LimitExceeded(RuntimeError):
    def __init__(self, reason: str) -> None:
        super().__init__(reason)
        self.reason = reason


def fresh_log_paths(directory: Path, run_id: str) -> tuple[Path, Path]:
    """Return per-run pacing log paths inside ``directory``."""
    safe = _RUN_ID_RE.sub("-", run_id).strip(".-") or "run"
    return (directory / f"receiver-pacing-{safe}.jsonl",
            directory / f"display-pacing-{safe}.jsonl")


def read_jsonl(path: Path) -> list[dict]:
    out = []
    with path.open("rb") as handle:
        for raw in handle:
            line = raw.decode("utf-8", errors="replace").strip()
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


def _percentile(values: Sequence[int], share: float) -> float | None:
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


def _classify_slots(outcome: dict, a: tuple[int, object] | None, b: tuple[int, object] | None) -> str:
    if outcome.get("kind") == "discarded":
        return "discarded"
    if a is not None and b is not None and a[1] != b[1]:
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
    if offered - a[0] > refresh:
        return "late"
    if 2 * (b[0] - a[0]) < refresh:
        return "source_burst"
    last_pass = _positive(outcome.get("last_pass_ns"))
    if last_pass is None or at - b[0] > refresh or offered - last_pass > ANCHOR_REFRESHES * refresh:
        return "indeterminate"
    # The presenter's next expected pass after the first frame arrived.
    expected = last_pass + ((offered - last_pass) // refresh + 1) * refresh
    if offered < expected <= at:
        return "phase_collision"
    return "indeterminate"


def classify(outcome: dict, releases: dict[tuple[int, int], dict]) -> str:
    rec_a = releases.get(_key(outcome.get("frame"), outcome.get("timestamp_ns")))
    rec_b = releases.get(_key(outcome.get("by_frame"), outcome.get("by_timestamp_ns")))
    a = (rec_a["slot_ns"], rec_a.get("stream_epoch")) if rec_a is not None else None
    b = (rec_b["slot_ns"], rec_b.get("stream_epoch")) if rec_b is not None else None
    return _classify_slots(outcome, a, b)


def _valid_footer(event: object) -> bool:
    if not isinstance(event, dict) or event.get("event") != "pacing_log_end":
        return False
    dropped = _int(event.get("dropped"))
    io_errors = _int(event.get("io_errors"))
    return dropped is not None and dropped >= 0 and io_errors is not None and io_errors >= 0


def analyze(receiver: Iterable[dict], display: Iterable[dict]) -> dict:
    receiver, display = list(receiver), list(display)
    releases, ambiguous = releases_by_key(receiver)
    outcomes = [e for e in display if isinstance(e, dict) and e.get("event") == "video_outcome"]
    receiver_end = receiver[-1] if receiver and _valid_footer(receiver[-1]) else None
    display_end = display[-1] if display and _valid_footer(display[-1]) else None
    rec_extra_footers = sum(1 for e in receiver[:-1] if isinstance(e, dict) and e.get("event") == "pacing_log_end")
    disp_extra_footers = sum(1 for e in display[:-1] if isinstance(e, dict) and e.get("event") == "pacing_log_end")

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
        "complete": (rec_extra_footers == 0 and disp_extra_footers == 0
                     and all(end is not None and _int(end.get("io_errors")) == 0
                             and _int(end.get("dropped")) == 0
                             for end in (receiver_end, display_end))),
    }


def _stream_jsonl(path: Path, *, max_bytes: int, max_records: int, deadline: float):
    """Stream-parse a JSONL pacing file under byte, record, and wall-time bounds."""
    if path.stat().st_size > max_bytes:
        raise _LimitExceeded("pacing_log_size_limit")
    bytes_read = 0
    records = 0
    with path.open("rb") as handle:
        for raw in handle:
            bytes_read += len(raw)
            if bytes_read > max_bytes:
                raise _LimitExceeded("pacing_log_size_limit")
            line = raw.decode("utf-8", errors="replace").strip()
            if not line:
                continue
            records += 1
            if records > max_records:
                raise _LimitExceeded("pacing_log_record_limit")
            if (records & _TIME_CHECK_MASK) == 0 and time.monotonic() > deadline:
                raise _LimitExceeded("pacing_analyzer_timeout")
            if not line.startswith("{"):
                yield False, None
                continue
            try:
                value = json.loads(line)
            except ValueError:
                yield False, None
                continue
            if not isinstance(value, dict):
                yield False, None
                continue
            yield True, value
    if time.monotonic() > deadline:
        raise _LimitExceeded("pacing_analyzer_timeout")


def _analyze_files_streaming(
    receiver_path: Path,
    display_path: Path,
    *,
    max_bytes: int = MAX_FILE_BYTES,
    max_records: int = MAX_RECORDS,
    max_wall_seconds: float = MAX_WALL_SECONDS,
) -> tuple[dict, int]:
    """Stream-analyze both files; returns (summary, malformed_record_count)."""
    deadline = time.monotonic() + max_wall_seconds

    releases: dict[tuple[int, int], tuple[int, object]] = {}
    ambiguous: set[tuple[int, int]] = set()
    rec_footer: dict | None = None
    rec_footer_valid = False
    rec_after_footer = 0
    malformed = 0

    for ok, event in _stream_jsonl(receiver_path, max_bytes=max_bytes, max_records=max_records,
                                   deadline=deadline):
        if rec_footer is not None:
            rec_after_footer += 1
        if not ok or event is None:
            malformed += 1
            continue
        kind = event.get("event")
        if kind == "pacing_log_end":
            if rec_footer is None:
                rec_footer = event
                rec_footer_valid = _valid_footer(event)
                if not rec_footer_valid:
                    malformed += 1
            else:
                malformed += 1
            continue
        if kind != "video_release":
            malformed += 1
            continue
        frame, stamp, slot = _int(event.get("frame")), _int(event.get("timestamp_ns")), _int(event.get("slot_ns"))
        if frame is None or stamp is None or slot is None:
            malformed += 1
            continue
        key = (frame, stamp)
        if key in releases or key in ambiguous:
            ambiguous.add(key)
            releases.pop(key, None)
            continue
        releases[key] = (slot, event.get("stream_epoch"))

    lateness = array("q")
    spacing = array("q")
    late = unjudged = unjoined = outcomes = presented = 0
    previous: tuple[int, int] | None = None
    causes = Counter({cause: 0 for cause in CAUSES})
    disp_footer: dict | None = None
    disp_footer_valid = False
    disp_after_footer = 0

    for ok, event in _stream_jsonl(display_path, max_bytes=max_bytes, max_records=max_records,
                                   deadline=deadline):
        if disp_footer is not None:
            disp_after_footer += 1
        if not ok or event is None:
            malformed += 1
            continue
        kind = event.get("event")
        if kind == "pacing_log_end":
            if disp_footer is None:
                disp_footer = event
                disp_footer_valid = _valid_footer(event)
                if not disp_footer_valid:
                    malformed += 1
            else:
                malformed += 1
            continue
        if kind != "video_outcome":
            malformed += 1
            continue
        outcomes += 1
        outcome_kind = event.get("kind")
        if outcome_kind not in _OUTCOME_KINDS:
            malformed += 1
        if outcome_kind != "presented":
            a = releases.get(_key(event.get("frame"), event.get("timestamp_ns")))
            b = releases.get(_key(event.get("by_frame"), event.get("by_timestamp_ns")))
            causes[_classify_slots(event, a, b)] += 1
            continue
        presented += 1
        release = releases.get(_key(event.get("frame"), event.get("timestamp_ns")))
        at = _int(event.get("at_ns"))
        if release is None or at is None:
            unjoined += 1
            previous = None
            continue
        slot_ns = release[0]
        value = at - slot_ns
        lateness.append(value)
        refresh = _positive(event.get("refresh_ns"))
        if refresh is None:
            unjudged += 1
        elif value > LATE_REFRESHES * refresh:
            late += 1
        if previous is not None:
            spacing.append(abs((at - previous[0]) - (slot_ns - previous[1])))
        previous = (at, slot_ns)

    if time.monotonic() > deadline:
        raise _LimitExceeded("pacing_analyzer_timeout")

    rec_complete = (rec_footer_valid and rec_after_footer == 0
                    and rec_footer is not None and _int(rec_footer.get("io_errors")) == 0
                    and _int(rec_footer.get("dropped")) == 0)
    disp_complete = (disp_footer_valid and disp_after_footer == 0
                     and disp_footer is not None and _int(disp_footer.get("io_errors")) == 0
                     and _int(disp_footer.get("dropped")) == 0)
    complete = malformed == 0 and rec_complete and disp_complete
    summary = {
        "release_records": len(releases),
        "ambiguous_keys": len(ambiguous),
        "outcomes": outcomes,
        "presented": presented,
        "presented_joined": len(lateness),
        "presented_unjoined": unjoined,
        "late": late if lateness else None,
        "late_unjudged": unjudged,
        "lateness_ms": {"p50": _percentile(lateness, 0.50), "p99": _percentile(lateness, 0.99),
                        "max": max(lateness) / 1e6 if lateness else None},
        "spacing_error_ms": {"p50": _percentile(spacing, 0.50), "p99": _percentile(spacing, 0.99),
                             "max": max(spacing) / 1e6 if spacing else None},
        "lost": outcomes - presented,
        "causes": dict(causes),
        "receiver_dropped": _int(rec_footer.get("dropped")) if rec_footer_valid and rec_footer else None,
        "display_dropped": _int(disp_footer.get("dropped")) if disp_footer_valid and disp_footer else None,
        "receiver_io_errors": _int(rec_footer.get("io_errors")) if rec_footer_valid and rec_footer else None,
        "display_io_errors": _int(disp_footer.get("io_errors")) if disp_footer_valid and disp_footer else None,
        "complete": complete,
    }
    return summary, malformed + rec_after_footer + disp_after_footer


def summarize_files(
    receiver_path: Path | None,
    display_path: Path | None,
    *,
    not_before_ns: int | None = None,
    max_bytes: int = MAX_FILE_BYTES,
    max_records: int = MAX_RECORDS,
    max_wall_seconds: float = MAX_WALL_SECONDS,
) -> dict:
    """Analyze the two pacing files without raising; report-only, never gates."""
    try:
        rec_ok = receiver_path is not None and receiver_path.is_file()
        disp_ok = display_path is not None and display_path.is_file()
        if not rec_ok and not disp_ok:
            return {"available": False, "reason": "pacing_logs_missing"}
        if not rec_ok:
            return {"available": False, "reason": "receiver_pacing_log_missing"}
        if not disp_ok:
            return {"available": False, "reason": "display_pacing_log_missing"}
        if type(not_before_ns) is int:
            if receiver_path.stat().st_mtime_ns < not_before_ns:
                return {"available": False, "reason": "receiver_pacing_log_stale"}
            if display_path.stat().st_mtime_ns < not_before_ns:
                return {"available": False, "reason": "display_pacing_log_stale"}
        summary, bad_records = _analyze_files_streaming(
            receiver_path, display_path,
            max_bytes=max_bytes, max_records=max_records, max_wall_seconds=max_wall_seconds,
        )
    except _LimitExceeded as exc:
        return {"available": False, "reason": exc.reason}
    except Exception as exc:
        return {"available": False, "reason": f"analyzer_error:{type(exc).__name__}"}
    if not summary.get("complete"):
        rec_err = summary.get("receiver_io_errors")
        disp_err = summary.get("display_io_errors")
        if (type(rec_err) is int and rec_err != 0) or (type(disp_err) is int and disp_err != 0):
            reason = "pacing_log_io_errors"
        elif bad_records > 0:
            reason = "pacing_log_corrupt"
        else:
            reason = "pacing_log_incomplete"
        return {"available": False, "reason": reason, **summary}
    return {"available": True, **summary}


def _safe_ascii(value: object, limit: int = 120) -> str:
    return str(value).encode("ascii", "backslashreplace").decode("ascii")[:limit]


def format_summary(pacing: dict | None) -> str:
    """One-line human summary for CLI text reports (always ASCII-safe)."""
    if not isinstance(pacing, dict):
        return "video_pacing: unavailable (missing)"
    if not pacing.get("available"):
        reason = _safe_ascii(pacing.get("reason", "unknown"))
        if "complete" in pacing:
            return (f"video_pacing: unavailable ({reason}; complete={_safe_ascii(pacing.get('complete'))} "
                    f"io_errors=r:{_safe_ascii(pacing.get('receiver_io_errors'))},"
                    f"d:{_safe_ascii(pacing.get('display_io_errors'))})")
        return f"video_pacing: unavailable ({reason})"
    lat = pacing.get("lateness_ms") if isinstance(pacing.get("lateness_ms"), dict) else {}

    def fmt(v: object) -> str:
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            return f"{v:.1f}"
        return "null"

    causes = pacing.get("causes") if isinstance(pacing.get("causes"), dict) else {}
    discarded = causes.get("discarded", 0)
    lost = pacing.get("lost", 0)
    superseded = max(0, lost - discarded) if type(lost) is int and type(discarded) is int else None
    return (
        f"video_pacing: joined={_safe_ascii(pacing.get('presented_joined'))}/{_safe_ascii(pacing.get('presented'))} "
        f"unjoined={_safe_ascii(pacing.get('presented_unjoined'))} late={_safe_ascii(pacing.get('late'))} "
        f"lateness_ms=p50:{fmt(lat.get('p50'))}/p99:{fmt(lat.get('p99'))}/max:{fmt(lat.get('max'))} "
        f"superseded={_safe_ascii(superseded)} discarded={_safe_ascii(discarded)} "
        f"complete={_safe_ascii(pacing.get('complete'))} "
        f"io_errors=r:{_safe_ascii(pacing.get('receiver_io_errors'))},"
        f"d:{_safe_ascii(pacing.get('display_io_errors'))}"
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--receiver", type=Path, required=True, help="receiver pacing file")
    parser.add_argument("--display", type=Path, required=True, help="display pacing file")
    args = parser.parse_args(argv)
    summary, _ = _analyze_files_streaming(args.receiver, args.display)
    print(json.dumps(summary, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
