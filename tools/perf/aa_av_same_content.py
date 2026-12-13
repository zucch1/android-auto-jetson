#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Same-content A/V check for phone-paced video (#255, #256 review, #259).

An added check. It changes nothing in the approved signed A/V contract
(aa_av_contract.py), which pairs each stream on its own content clock: phone
time plus a link delay of that role's own (video: VideoContentClock's slewed
envelope; audio: the playout's content clock, scheduled - playout_offset). A
delay that only one role gets moves its stamps with it, so those pairs do not
change. ``av_role_offset_ms`` (``video_sent``, phone pacing only) is the
difference of the two clocks as they were really applied over the interval
since the ``video_sent`` before (#256): the mean of (content start -
phone time) of the media audio writes completed in it minus the mean of
(stamp - phone time) of the frames sent in it. It is ``null`` when ingress
suspects a video timestamp step, a queued frame has an obsolete mapping, or
either mapping restarted in the interval (a VideoContentClock restart: a missing,
repeated or backward phone time, a silence, a new session or generation; an
audio output gap, re-anchor, new stream or cleared history), moved by more
than 10 ms in it (the envelope or the playout offset slewing), or had too
little data. After a suspected step is confirmed, a numeric offset requires
fresh, stable mappings that agree with the prior relationship between roles.

With V and A the two mappings and a phone time t, the streams are stamped
t + V and t + A, so

    signed pair skew   = (video shown - (t + V)) - (audio heard - (t + A))
    same-content skew  = video shown - audio heard
                       = signed pair skew - (A - V)
                       = signed pair skew - av_role_offset_ms

(positive: video later than its audio). On the #255 capture the pairs' median is
+7.5 ms and the offset 33 ms; the same-content skew measured directly, video
against the audio write of the same phone timestamp, has the median -26 ms.

A window is judged on the mean of its offsets, as the pairs' mean is (each
record covers about a second of frames). It is not judged, and counts against
the coverage, when one of its offsets is null, the last one before it or the
next one after it is (frames of the record before can be painted in the window;
the record after covers its end), or when no record follows it.

What it cannot separate: a constant difference between the timestamps the phone
itself gives its two streams looks like a link delay and is part of the
estimate. Physical light and sound are #58.
"""
from __future__ import annotations

import bisect
import math
import statistics
from collections.abc import Iterable, Sequence

from aa_av_contract import AV_MEAN_MAX_ABS_MS, AV_MEAN_WINDOW_S

# The limit and the window are the signed contract's sustained-offset clause.
SAME_CONTENT_MAX_ABS_MS = AV_MEAN_MAX_ABS_MS
WINDOW_S = AV_MEAN_WINDOW_S
# A window needs this many pairs: one second of 30 fps video. Fewer is a screen
# that hardly changes, and one late frame would decide the mean.
MIN_WINDOW_PAIRS = 30
# The first record is null (its interval starts both mappings) and the
# playout's offset settles in the first seconds, so the first windows may have
# none. A window that has one is judged even inside the grace.
STARTUP_GRACE_S = 10
# Share of the full windows after the grace that must have been judged. The
# signed contract lets audio be absent for 10 % of the drive; each silence or
# re-anchor also costs the windows its null records touch, so the same share
# again is allowed for that.
WINDOW_COVERAGE_MIN = 0.80

LIMITS = {"window_s": WINDOW_S, "max_abs_ms": SAME_CONTENT_MAX_ABS_MS,
          "min_window_pairs": MIN_WINDOW_PAIRS, "startup_grace_s": STARTUP_GRACE_S,
          "window_coverage_min": WINDOW_COVERAGE_MIN}

NOT_APPLICABLE = "phone_pacing_off"
FIELD = "av_role_offset_ms"
POLICY_EVENTS = ("wireless_media_policy", "wired_media_policy")


def pacing_policy(receiver: Sequence[dict]) -> str | None:
    """The logged pacing policy, with the offset field as legacy phone evidence."""
    policies = [event.get("video_pacing") for event in receiver if event.get("event") in POLICY_EVENTS]
    reported = any(event.get("event") == "video_sent" and FIELD in event for event in receiver)
    if policies:
        if all(policy == "phone" for policy in policies):
            return "phone"
        if all(policy == "arrival" for policy in policies) and not reported:
            return "arrival"
        return None
    return "phone" if reported else None


def phone_pacing(receiver: Iterable[dict]) -> bool:
    """Whether the receiver reported phone pacing: its media policy, else the field itself."""
    policies, reported = [], False
    for event in receiver:
        if event.get("event") in POLICY_EVENTS and "video_pacing" in event:
            policies.append(event["video_pacing"])
        reported = reported or (event.get("event") == "video_sent" and FIELD in event)
    return any(p != "arrival" for p in policies) if policies else reported


def offsets(receiver: Iterable[dict], *, start_ns: int | None = None, cutoff_ns: int | None = None,
            require_field: bool = False) -> tuple[list[tuple[int, float | None]], int, int]:
    """``([(monotonic ns, offset ms or None)], nulls, unusable)`` of one receiver log.

    A wireless receiver from before #266 did not stamp its records. The outlet logs
    ``video_sent`` right after the ``video_ipc_send`` of the frame that made it,
    in order, so that record's ``observed_ns`` is its time.
    Select the predecessor of start and the first record at or beyond cutoff
    before decoding offsets. Invalid records can bracket a window too.
    """
    sent_ns: int | None = None
    records: list[tuple[int, dict]] = []
    unusable = 0
    for event in receiver:
        if event.get("event") == "video_ipc_send" and type(event.get("observed_ns")) is int:
            sent_ns = event["observed_ns"]
        if event.get("event") != "video_sent" or (FIELD not in event and not require_field):
            continue
        stamp = event.get("emit_ns")
        when = stamp if type(stamp) is int and stamp > 0 else sent_ns
        sent_ns = None
        if when is None:
            unusable += 1  # Cannot prove this record lies outside the window.
        else:
            records.append((when, event))

    records.sort(key=lambda record: record[0])
    times = [t for t, _ in records]
    lo = max(0, bisect.bisect_left(times, start_ns) - 1) if start_ns is not None else 0
    hi = bisect.bisect_left(times, cutoff_ns) + 1 if cutoff_ns is not None else len(records)
    out: list[tuple[int, float | None]] = []
    nulls = 0
    for when, event in records[lo:hi]:
        value = event.get(FIELD)
        if FIELD not in event or (value is not None and not valid_offset(value)):
            unusable += 1
        elif value is None:
            nulls += 1
            out.append((when, None))
        else:
            out.append((when, float(value)))
    return out, nulls, unusable


def valid_offset(value: object) -> bool:
    try:
        return type(value) in (int, float) and math.isfinite(value)
    except OverflowError:
        return False


def evaluate(pairs: Sequence[tuple[int, float]], samples: Sequence[tuple[int, float | None]],
             start_ns: int | None, end_ns: int | None) -> dict:
    """Judge consecutive half-open windows of [start_ns, end_ns).

    ``samples`` are ``offsets()``'s, nulls included. ``passed`` is False when any
    judged window is over the limit, None (with a ``reason``) when too little
    could be judged, and True otherwise.
    """
    windows: list[dict] = []
    full = expected = judged_after_grace = withheld = 0
    if start_ns is not None and end_ns is not None and end_ns > start_ns:
        width = WINDOW_S * 10**9
        pairs, samples = sorted(pairs), sorted(samples, key=lambda sample: sample[0])
        pair_times, sample_times = [t for t, _ in pairs], [t for t, _ in samples]
        full = (end_ns - start_ns) // width
        for k in range(full):
            lo = start_ns + k * width
            after_grace = k * WINDOW_S >= STARTUP_GRACE_S
            expected += after_grace
            inside = [s for _, s in pairs[bisect.bisect_left(pair_times, lo):
                                          bisect.bisect_left(pair_times, lo + width)]]
            first, after = bisect.bisect_left(sample_times, lo), bisect.bisect_left(sample_times, lo + width)
            values = [v for _, v in samples[first:after]]
            if len(inside) < MIN_WINDOW_PAIRS or not values:
                continue
            # The next record's interval covers this window's end; frames of the
            # record before can still be painted inside it.
            if (None in values or after == len(samples) or samples[after][1] is None
                    or (first > 0 and samples[first - 1][1] is None)):
                withheld += 1
                continue
            judged_after_grace += after_grace
            mean, offset = sum(inside) / len(inside), statistics.fmean(values)
            windows.append({"offset_s": k * WINDOW_S, "pair_mean_ms": mean, "role_offset_ms": offset,
                            "estimate_ms": mean - offset})
    over = [w for w in windows if abs(w["estimate_ms"]) > SAME_CONTENT_MAX_ABS_MS]
    share = judged_after_grace / expected if expected else 0.0
    reason = None
    if over:
        passed: bool | None = False
    elif not judged_after_grace:
        known = any(value is not None for _, value in samples)
        passed, reason = None, "no_usable_window" if known else "no_role_offset"
    elif share < WINDOW_COVERAGE_MIN:
        passed, reason = None, "window_coverage"
    else:
        passed = True
    estimates = [w["estimate_ms"] for w in windows]
    role = [w["role_offset_ms"] for w in windows]
    return {"passed": passed, **({"reason": reason} if reason else {}),
            "windows": full, "judged_windows": len(windows), "withheld_windows": withheld,
            "window_coverage": share,
            "estimate_min_ms": min(estimates, default=None), "estimate_max_ms": max(estimates, default=None),
            "role_offset_min_ms": min(role, default=None), "role_offset_max_ms": max(role, default=None),
            "failing_windows": over[:20]}
