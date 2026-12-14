# SPDX-License-Identifier: GPL-3.0-or-later
"""The audio qualification gate, per transport (owner decision 2026-12-12, #186).

Wired keeps the lifetime max write lateness (``audio_latency_ms``) at or under
200 ms. Wireless gets its own gate:

* ``audio_latency_ms`` at or under 300 ms (the 150 ms Wi-Fi playout depth puts
  the lifetime peak near 200-235 ms within the first seconds of a session);
* zero lost audio: no sink-stall dropout or unrecovered stall, no catch-up, no
  playout overflow, no stop discard and no trimmed frame
  (``audio_loss_sources`` == 0, every component known; a proven loss fails
  whatever else is unknown);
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


# --- Monotonic gate evidence (#417 review round 3) --------------------------
#
# One mechanism for every wireless audio clause. The collector keeps, per
# counter, a proven value (a lower bound: what well-formed in-window records
# prove) and whether any doubtful record (no emission time, malformed value,
# lost media telemetry) left it uncertain. Every counter starts uncertain
# (unobserved) and is observed only by the receiver's media_timing reading at
# or after the window end (#417 review round 6). Its lifetime totals are
# authoritative for every counter it carries (trims, catch-ups, overflows,
# underruns, the lateness peak): the certified value is the larger of the
# in-window proof and the reading's total, so the final interval counts toward
# the stage. A counter it lacks stays uncertain. For the per-event loss
# records it has no total for (stall bypasses, stop discards), the reading
# proves the audio telemetry ran through the window, so no record in it means
# none happened.
# A doubt never lowers a proven value, so once records prove a FAIL clause no
# later record can turn it into BLOCKED or PASS. ``clause`` judges each one.
UNDERRUNS = "audio_playout_underruns"
LATENESS = "audio_latency_ms"
EVIDENCE_KEYS: Final = (*(name for name, _ in LOSS_COMPONENTS), UNDERRUNS, LATENESS)


class Evidence:
    """Proven lower bounds per gate counter, plus what is still uncertain.

    A counter is uncertain until it is observed (#417 review round 4: a
    clause passes only on positive evidence) and again for good once any
    doubtful record touches it. Neither ever lowers a proven value.
    """

    def __init__(self) -> None:
        self.proven: dict[str, int | float] = {key: 0 for key in EVIDENCE_KEYS}
        self.observed: set[str] = set()
        self.doubted: set[str] = set()

    @property
    def uncertain(self) -> set[str]:
        return (set(EVIDENCE_KEYS) - self.observed) | self.doubted

    def peak(self, key: str, value: int | float) -> None:
        self.proven[key] = max(self.proven[key], value)

    def add(self, key: str, amount: int = 1) -> None:
        self.proven[key] += amount

    def observe(self, *keys: str) -> None:
        self.observed.update(keys)

    def doubt(self, *keys: str) -> None:
        self.doubted.update(keys or EVIDENCE_KEYS)

    def copy(self) -> "Evidence":
        other = Evidence()
        other.proven, other.observed, other.doubted = dict(self.proven), set(self.observed), set(self.doubted)
        return other

    def to_json(self) -> dict:
        return {"proven": dict(self.proven), "uncertain": sorted(self.uncertain)}


def read_evidence(raw: object) -> tuple[dict[str, int | float], set[str]]:
    """A capture's ``audio_gate`` block, validated once: (proven, uncertain).

    Absent or malformed as a whole: nothing proven, everything uncertain. A
    malformed proven value (negative, non-finite, a non-integer count) is 0
    and uncertain; latency may be fractional.
    """
    proven: dict[str, int | float] = {key: 0 for key in EVIDENCE_KEYS}
    if not isinstance(raw, dict) or not isinstance(raw.get("proven"), dict) \
            or not isinstance(raw.get("uncertain"), list):
        return proven, set(EVIDENCE_KEYS)
    uncertain = {key for key in raw["uncertain"] if key in EVIDENCE_KEYS}
    if len(uncertain) != len(raw["uncertain"]):
        uncertain = set(EVIDENCE_KEYS)  # an unknown or malformed entry: trust no certainty
    for key in EVIDENCE_KEYS:
        value = raw["proven"].get(key)
        if key == LATENESS:
            valid = (isinstance(value, (int, float)) and not isinstance(value, bool)
                     and math.isfinite(value) and value >= 0)
        else:
            valid = counter(value) is not None
        if valid:
            proven[key] = value  # type: ignore[assignment]
        else:
            uncertain.add(key)
    return proven, uncertain


def clause(proven: int | float, uncertain: bool, limit: int | float) -> int | float | None:
    """One clause: the proven value when it breaches ``limit`` (FAIL, whatever
    else is unknown), otherwise None when uncertain (BLOCKED), otherwise the
    proven value (PASS)."""
    if proven > limit:
        return proven
    return None if uncertain else proven


def loss_clause(proven: dict[str, int | float], uncertain: set[str]) -> tuple[int | None, str]:
    """Zero lost audio over the evidence: (loss sources, breakdown text)."""
    lossy = sum(1 for name, _ in LOSS_COMPONENTS if proven[name] > 0)
    parts = []
    for name, label in LOSS_COMPONENTS:
        value = proven[name]
        if name in uncertain:
            parts.append(f"{label} {'unknown' if value == 0 else f'at least {value}'}")
        else:
            parts.append(f"{label} {value}")
    value = clause(lossy, any(name in uncertain for name, _ in LOSS_COMPONENTS), AUDIO_LOSS_SOURCES_MAX)
    return value, ", ".join(parts)  # type: ignore[return-value]
