# SPDX-License-Identifier: GPL-3.0-or-later
"""The audio qualification gate, per transport (owner decision 2026-12-12, #186).

Wired keeps the lifetime max write lateness (``audio_latency_ms``) at or under
200 ms. Wireless gets its own gate:

* ``audio_latency_ms`` at or under 300 ms (the 120 ms Wi-Fi playout depth puts
  the lifetime peak near 170-205 ms within the first seconds of a session);
* zero lost audio: no sink-stall dropout or unrecovered stall, no catch-up, no
  playout overflow, no stop discard and no trimmed frame
  (``audio_loss_sources`` == 0, every component known);
* at most 2 playout underruns per 7200 s, pro rata over the requested stage and
  rounded up (1 for a 1800 s stage, 2 for 7200 s).

The A/V gates are unchanged. Stdlib only; shared by the reporter and the
qualification checker so both judge with the same numbers.
"""
from __future__ import annotations

import math
from typing import Final

AUDIO_LATENCY_MS_MAX: Final = {"wired": 200.0, "wireless": 300.0}
# Underrun allowance: 2 per 7200 s, pro rata, rounded up.
UNDERRUNS_PER_PERIOD: Final = 2
UNDERRUN_PERIOD_S: Final = 7200.0
AUDIO_LOSS_SOURCES_MAX: Final = 0
# Every way the receiver can drop phone audio, as capture event counters. The
# gate needs each one known and zero; trimmed frames (media_timing
# frames_trimmed) cover drift head trims on the legacy arrival model
# (--audio-playout-ms 0), which no other counter sees (#417 review).
LOSS_COMPONENTS: Final = (
    ("audio_stall_dropouts", "stall dropouts"),
    ("audio_stall_unrecovered", "unrecovered stalls"),
    ("audio_catch_up_events", "catch-ups"),
    ("audio_playout_overflows", "playout overflows"),
    ("audio_stop_discards", "stop discards"),
    ("audio_trimmed_frames", "trimmed frames"),
)
# Transports that gate the loss and underrun clauses (wired reports them only).
STRICT_PLAYOUT_MODES: Final = frozenset({"wireless"})


def latency_limit_ms(mode: str) -> float:
    return AUDIO_LATENCY_MS_MAX[mode]


def underrun_allowance(requested_seconds: float) -> int:
    """Underruns a stage of ``requested_seconds`` may have: 2 per 7200 s, rounded up."""
    if not math.isfinite(requested_seconds) or requested_seconds <= 0:
        return 0
    # The epsilon keeps an exact multiple (1800 s -> 0.5 -> 1, 7200 s -> 2)
    # from rounding up across float noise.
    return math.ceil(requested_seconds * UNDERRUNS_PER_PERIOD / UNDERRUN_PERIOD_S - 1e-9)


def counter(value: object) -> int | None:
    """A capture counter as a nonnegative int, or None when absent or malformed."""
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        return None
    return value


def loss_sources(components: dict[str, int | None]) -> int | None:
    """The zero-lost-audio rule: how many loss components show a loss.

    Every component must be known and zero to pass (0). A known nonzero
    component is a definite loss even when others are unknown (> 0, FAIL);
    an unknown component with none known nonzero leaves the answer unknown
    (None, BLOCKED).
    """
    values = [components.get(name) for name, _ in LOSS_COMPONENTS]
    lossy = sum(1 for value in values if value is not None and value > 0)
    if lossy:
        return lossy
    return None if any(value is None for value in values) else 0


def loss_breakdown(components: dict[str, int | None]) -> str:
    return ", ".join(
        f"{label} {'unknown' if components.get(name) is None else components.get(name)}"
        for name, label in LOSS_COMPONENTS)
