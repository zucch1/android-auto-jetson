# SPDX-License-Identifier: GPL-3.0-or-later
"""Judges one run of the audio bench from its files. No evidence is never a pass.

    timeline.csv  what took effect in the source's timeline, when, and until when
    states.csv    whether the source knew the schedule and the observed position
    packets.csv   every delivery; slices.csv every 10 ms of them, as found in the capture
    run           the plan, the source's ledgers, when each fault came, CPU
    located       silences in each segment's sound, and what no delivery explains

All files are read as streams, so a long run needs little memory.
"""
from collections import Counter, deque
import math

MS = 1_000_000
RATE = {1: 48000, 2: 16000, 3: 16000}
PERIOD = {1: 2048 / 48000, 2: 768 / 16000, 3: 768 / 16000}
FRAMES = {1: 2048, 2: 768, 3: 768}
# docs/resource-handoff.md section 4.3, and docs/capability-gate.md for the CPU.
P99_MS, WORST_MS, UNKNOWN_MS, LATENCY_MS, CAP_MS, CPU_PERCENT = 5, 10, 100, 200, 700, 50
ROUTE_MS = 150  # the bench's mixer opens a new output for this long
# Steady state begins again this long after a fault's silence: the prototype's stall term. Until the
# deliveries from before a long stall have been played, its timeline drops every schedule.
SETTLE_MS = 500
SLICE_NS = 18_100_000  # locate's longest slice, the last one of a 16 kHz delivery
# A new generation withdraws the schedule and gives it again in the messages right after. The source
# reads them every 2 ms, so for two readings the old one still counts, if it had not run out.
HANDOVER_NS = 4 * MS
EDGE_NS = 2 * MS  # a cycle's nominal start may lie just before the fault that kept it empty
# Section 4.3 names these conditions. A plan without one of them is not a pass.
CONDITIONS = ("steady", "guidance", "source_stall", "consumer_stall", "route", "beyond_cap", "disconnect", "after")
NOT_JUDGED = [
    "what the HDMI output, the screen or an amplifier adds after the sink (needs the external line capture)",
    "video paint, lighting and the A/V clauses",
    "drift against a real output clock: a null sink runs on the system clock",
    "phone clock drift: the recorded rate and slow wander are removed",
    "a real phone's credits and Wi-Fi, and the real receiver's CPU: only the bench source is measured",
]


def rows(path):
    with open(path, encoding="ascii") as file:
        for line in file:
            yield line.rstrip("\n").split(",")


class Errors:
    """Absolute errors in whole microseconds. Time without evidence counts as an infinite one."""

    def __init__(self, sounds):
        self.counts, self.missing, self.where, self.sounds = Counter(), 0, [], sounds

    def add(self, error, segment, at):
        if error is None:
            self.missing += 1
            if len(self.where) < 5:
                self.where.append([segment, round((at - self.sounds[segment]["from"]) / MS, 1)])
        else:
            self.counts[math.ceil(abs(error) / 1000)] += 1

    def values(self):
        total, seen = self.counts.total() + self.missing, 0
        p99 = None
        for size in sorted(self.counts):
            seen += self.counts[size]
            if seen >= 0.99 * total:
                p99 = size / 1000
                break
        worst = None if self.missing or not self.counts else max(self.counts) / 1000
        return {"p99_ms": p99, "worst_ms": worst, "checked": total, "without_evidence": self.missing, "first_at_ms": self.where}

    def passed(self):
        v = self.values()
        return v["p99_ms"] is not None and v["worst_ms"] is not None and v["p99_ms"] <= P99_MS and v["worst_ms"] <= WORST_MS


class Timeline:
    """The source's own view, replayed: only what it had accepted, for as long as that was valid."""

    def __init__(self, path):
        self.rows, self.next = rows(path), None
        self.ranges, self.observed, self.barriers = {}, None, []
        self.before = (-math.inf, {}, None)  # when a generation took over, and what it replaced
        self.step()

    def step(self):
        row = next(self.rows, None)
        self.next = row and tuple(map(int, row))

    def advance(self, until, seen):
        while self.next and self.next[0] <= until:
            at, kind, route, valid, first, end, start, stop = self.next
            if kind == 1:
                self.ranges[first, end] = (valid, start, stop)
                for key in [k for k, v in self.ranges.items() if v[0] <= at]:
                    del self.ranges[key]
            elif kind == 2:
                self.observed = (at, valid)
                seen(at, first, end, start, stop)
            else:
                if kind == 3 and route and self.barriers and self.barriers[-1][1] == route:
                    self.before = (at, self.ranges, self.observed)
                else:
                    self.before = (-math.inf, {}, None)
                self.ranges, self.observed = {}, None
                if kind == 3:
                    self.barriers.append((at, route))
            self.step()

    def error(self, content, heard):
        """Signed error of the schedule in force at `heard`, or None without one."""
        for ranges in self.ranges, self.before[1] if heard - self.before[0] <= HANDOVER_NS else {}:
            for (first, end), (valid, start, stop) in ranges.items():
                # 48 kHz positions round to within half a frame of the content time.
                if first <= content + 11_000 < end and heard < valid:
                    return heard - (start + (content - first) * (stop - start) / (end - first))
        return None

    def position_known(self, heard):
        old = self.before[2] if heard - self.before[0] <= HANDOVER_NS else None
        return any(o and heard < o[1] for o in (self.observed, old))


def silence_of(fault, sound):
    """The silence this fault caused, or None: [from, to]. A killed consumer never comes back."""
    kind, value, at = fault["kind"], fault["ms"] * MS, fault["at"] - EDGE_NS
    if kind == "kill":
        return [sound["to"], None] if at <= sound["to"] <= at + 100 * MS else None
    for begin, end, before, after, _ in sound["silences"]:
        if kind == "stall" and at <= begin <= at + value <= end:
            return [begin, end]
        if at <= begin <= at + 100 * MS:
            if kind == "stop" and end - begin >= value - 50 * MS:
                return [begin, end]
            if kind == "route" and before != after:
                return [begin, end]
    return None


def explained_ms(fault, silence):
    """How much of its silence a fault explains. The rest counts as latency."""
    begin, end = silence
    longest = {"stall": fault["at"] + fault["ms"] * MS - begin, "stop": fault["ms"] * MS, "route": ROUTE_MS * MS}
    return min(end - begin, longest[fault["kind"]] + 100 * MS)


def unknown_after(states, bit, fault, onset, resumed):
    """Milliseconds until the source reported unknown, or why that is not shown."""
    known = None
    began = None
    for at, *flags in states:
        if at <= fault["at"]:
            known = flags[bit]
        elif known != 1:
            return "not known before the fault"
        elif began is None:
            if at > onset + UNKNOWN_MS * MS:
                break
            if not flags[bit]:
                began = at
        elif flags[bit]:
            # A loss that ended before the output fell silent belongs to something else.
            if at <= onset:
                began = None
                continue
            return max(0, began - onset) / MS if at <= resumed else "not known again"
    return "not known again" if began else "never unknown" if known == 1 else "not known before the fault"


def score(root, run, located):
    plan = {s["name"]: s for s in run["plan"]}
    sounds = {s["name"]: s for s in located["segments"]}
    states = [tuple(map(int, row)) for row in rows(root / "states.csv")]
    inject = run.get("inject")
    limits = {}

    def limit(name, passed, **values):
        limits[name] = {"verdict": "pass" if passed else "fail", **values}

    silences = {}
    for name, segment in plan.items():
        if segment["fault"]:
            sound = sounds.get(name)
            silences[name] = silence_of(segment["fault"], sound) if sound and segment["fault"].get("at") else None

    # One pass over the sound in time order, with the source's timeline beside it.
    timeline = Timeline(root / "timeline.csv")
    schedule, observed = Errors(sounds), Errors(sounds)
    latency, hold, late = {}, {}, 0
    recent, epochs, drift = deque(), {}, {}
    passed = {}  # per segment: silences so far, how much of them was a wait, and when the last one ended
    last_heard = disorder = 0
    short = [0]

    def judged(name, at):
        """In steady state: not from a fault until the sound is back and has settled."""
        segment = plan.get(name)
        if not segment:
            return False
        if not segment["fault"]:
            return True
        begin, silence = segment["fault"].get("at"), silences[name]
        return begin is not None and (at < begin or bool(silence and silence[1]) and at >= silence[1] + SETTLE_MS * MS)

    def seen(at, first, end, start, stop):
        """An observed position, against what was captured of that content."""
        near = [s for s in recent if first <= s[1] + 11_000 < end and at - s[0] < 500 * MS]
        if near:
            for heard, content, name in near:
                if judged(name, heard):
                    observed.add(heard - (start + (content - first) * (stop - start) / (end - first)), name, heard)
        elif recent and judged(recent[-1][2], at) and at - recent[-1][0] < 100 * MS:
            if end - first >= SLICE_NS:
                observed.add(None, recent[-1][2], at)
            else:
                short[0] += 1  # next to a silence: no slice begins in so little sound

    for row in rows(root / "slices.csv"):
        name = row[0]
        role, epoch, first, frames, left, right, content, phone, arrival, at = map(int, row[1:])
        entry = epochs.setdefault(epoch, {"segment": name, "role": role, "delivered": 0, "heard": [0, 0], "missing": [None, None]})
        entry["delivered"] = max(entry["delivered"], first + frames)
        for channel, heard in enumerate((left, right)):
            entry["heard"][channel] += heard
            if heard < frames:
                old = entry["missing"][channel]
                entry["missing"][channel] = first + heard if old is None else min(old, first + heard)
        if not left and not right:
            continue
        disorder += at < last_heard
        last_heard = max(last_heard, at)
        timeline.advance(at, seen)
        recent.append((at, content, name))
        while at - recent[0][0] > 500 * MS:
            recent.popleft()
        sound = sounds[name]
        quiet = passed.setdefault(name, [0, 0, sound["from"]])
        while quiet[0] < len(sound["silences"]) and sound["silences"][quiet[0]][1] <= at + 50_000:
            ended = sound["silences"][quiet[0]]
            quiet[:] = quiet[0] + 1, quiet[1] + (ended[1] - ended[0]) * waited(ended, run), ended[1]
        silence, fault = silences.get(name), plan.get(name, {}).get("fault")
        hold[name] = max(hold.get(name, 0), at - phone)
        extra = explained_ms(fault, silence) if silence and silence[1] and at >= silence[1] else 0
        latency[name] = max(latency.get(name, 0), at - arrival - extra)
        if judged(name, at):
            schedule.add(timeline.error(content, at), name, at)
            # The first position of a sound can only be reported once it has left the output.
            if at - quiet[2] > 100 * MS and not timeline.position_known(at):
                observed.add(None, name, at)
        if name.startswith("steady"):
            late = max(late, arrival - phone)
            d = drift.setdefault(name, {"role": role, "low": math.inf, "high": -math.inf, "n": 0, "sums": [0.0] * 4})
            if role == d["role"]:
                # A slice with a silence inside it belongs to neither side.
                if quiet[0] == len(sound["silences"]) or sound["silences"][quiet[0]][0] >= at + frames * 10**9 // RATE[role]:
                    delay = (at - phone - quiet[1]) / MS
                    d["low"], d["high"], d["n"] = min(d["low"], delay), max(d["high"], delay), d["n"] + 1
                    d.setdefault("from", at)
                    d["to"] = at
                    t = (at - d["from"]) / MS
                    for i, x in enumerate((t, delay, t * t, t * delay)):
                        d["sums"][i] += x
    timeline.advance(math.inf, seen)

    steady = [n for n in plan if n.startswith("steady")]
    sounding = set(latency)
    silent = [n for n in plan if n not in sounding]
    limit("schedule_error", schedule.passed() and not silent and not disorder,
          max_p99_ms=P99_MS, max_worst_ms=WORST_MS, **schedule.values())
    limit("observed_position", observed.passed() and not silent,
          max_p99_ms=P99_MS, max_worst_ms=WORST_MS, **observed.values(), too_short_to_check=short[0])

    # Against the phone's content clock. Only a wait for a late delivery may add delay.
    changes, slopes, reanchors, unexplained = {}, {}, 0, 0
    for name in steady:
        d = drift.get(name)
        changes[name] = round(d["high"] - d["low"], 3) if d and d["n"] > 1 else None
        if d and d["n"] > 1:
            t, y, tt, ty = d["sums"]
            slopes[name] = round(1e6 * (d["n"] * ty - t * y) / (d["n"] * tt - t * t), 3)
        unexplained += sum(not waited(s, run) for s in sounds.get(name, {}).get("silences", []))
        end = sounds.get(name, {}).get("to", 0)
        reanchors += sum(route != 0 and d is not None and d.get("from", math.inf) < at < end for at, route in timeline.barriers)
    limit("drift", bool(steady) and all(c is not None and c <= P99_MS for c in changes.values()),
          max_change_ms=P99_MS, change_ms=changes, ppm=slopes, reanchors=reanchors, unexplained_silences=unexplained)

    limit("latency", bool(plan) and not silent and all(0 < x <= LATENCY_MS * MS for x in latency.values()), max_ms=LATENCY_MS,
          worst_ms=round(max(latency.values(), default=0) / MS, 1),
          segments={n: round(x / MS, 1) for n, x in latency.items()}, without_sound=silent)

    if inject:
        limits["unknown_after_fault"] = {"verdict": "not_judged"}
    else:
        waits, fine = {}, True
        for name, segment in plan.items():
            fault = segment["fault"]
            if not fault:
                continue
            silence = silences[name]
            if not silence:
                waits[name] = "the fault's silence is not in the capture"
                fine = False
                continue
            # AA's own stall starts, for the listener, when the output runs dry.
            onset = silence[0] if fault["kind"] == "stall" else fault["at"]
            following = list(plan)[list(plan).index(name) + 1:]
            resumed = sounds[name]["to"] if silence[1] else sounds.get(following[0], {}).get("to", 0) if following else 0
            found = [unknown_after(states, bit, fault, onset, resumed) for bit in (0, 1)]
            waits[name] = [round(x, 1) if isinstance(x, float | int) else x for x in found]
            fine &= all(isinstance(x, float | int) and x <= UNKNOWN_MS for x in found)
        kinds = {segment["fault"]["kind"] for segment in plan.values() if segment["fault"]}
        limit("unknown_after_fault", fine and {"stall", "stop", "route", "kill"} <= kinds, max_ms=UNKNOWN_MS, schedule_and_observed_ms=waits)

    exact, details = accounting(run, plan, epochs, located)
    limit("accounting", exact, **details)

    beyond = {name: round(ns / MS, 1) for name, ns in hold.items() if ns > CAP_MS * MS}
    planned = [n for n in plan if n.startswith("beyond_cap")]
    usual = {n: x for n, x in hold.items() if n not in planned}
    limit("hold_cap", bool(usual) and not silent and all(x <= CAP_MS * MS for x in usual.values()), max_ms=CAP_MS,
          worst_ms=round(max(usual.values(), default=0) / MS, 1))
    if inject:
        limits["recovery_beyond_cap"] = {"verdict": "not_judged"}
    else:
        limit("recovery_beyond_cap", bool(planned) and all(n in beyond and silences[n] for n in planned),
              hold_ms={n: round(hold.get(n, 0) / MS, 1) for n in planned})
    cpu = run["cpu"]
    limit("source_cpu", bool(plan) and all(0 < cpu.get(n, {}).get("source", 0) <= CPU_PERCENT for n in plan),
          max_percent=CPU_PERCENT, worst_percent_of_one_core={k: round(max(part.get(k, 0) for part in cpu.values()), 2)
                                                             for k in ("source", "consumer", "pipewire")} if cpu else {})
    left_out = [c for c in CONDITIONS if not any(n.split("-")[0] == c for n in plan)]
    limits["conditions"] = {"verdict": "not_judged" if left_out else "pass", "left_out": left_out}

    verdicts = {x["verdict"] for x in limits.values()}
    return {
        "verdict": "fail" if "fail" in verdicts else "incomplete" if "not_judged" in verdicts else "pass",
        "limits": limits,
        # Section 4.3: past the 700 ms cap is a measured failure until the owner approves otherwise (#247).
        "beyond_cap": {"verdict": "counted_failure" if beyond else "not_reached", "hold_ms": beyond},
        # The recording alone gives up to about 0.2 s. More means that this machine stalled the source.
        "worst_steady_arrival_ms": round(late / MS, 1),
        "holds": sum(route == 0 for _, route in timeline.barriers),
        # The daemon's own cycles stopped. That is the machine or PipeWire, not the transport.
        "graph_standstills_ms": [e["ms"] for e in run["events"] if e["event"] == "standstill"],
        "worst_capture_lag_ms": located["worst_callback_lag_ms"],
        "not_judged": NOT_JUDGED,
    }


def waited(silence, run):
    """Whether the mixer had to wait here: the delivery it went on with came after the sound had
    run out, or within two graph cycles of that, and it went on as soon as it could."""
    begin, end, _, _, awaited = silence
    allow = 20 * MS + 2 * (run.get("quantum") or 1024) * 10**9 // 48000
    return awaited >= begin - allow and awaited < end <= awaited + allow


def accounting(run, plan, epochs, located):
    """Every stream instance by position and channel, against the source's ledger."""
    faults, ledgers, streams = [], [], {}
    for event in run["events"]:
        if event["event"] == "late_start":
            faults.append("a role started late")
        if event["event"] != "ledger":
            continue
        ledgers.append({k: event.get(k) for k in ("reason", "submitted", "presented", "discarded", "unknown")})
        if any(event.get(k) is None for k in ("submitted", "presented", "discarded", "unknown")):
            faults.append("a ledger has no totals")
        elif int(event["submitted"]) != sum(int(event[k]) for k in ("presented", "discarded", "unknown")):
            faults.append("a ledger does not add up")
        for key, value in event.items():
            if key.startswith("epoch."):
                _, number, field = key.split(".")
                streams.setdefault(int(number), {})[field] = value
    for name, segment in plan.items():
        mine = {e["role"]: (n, e) for n, e in epochs.items() if e["segment"] == name}
        killed = bool(segment["fault"]) and segment["fault"]["kind"] == "kill"
        if sum(e["segment"] == name for e in epochs.values()) != len(mine):
            faults.append(f"{name}: a role has more than one stream")
        for role in (r for r in RATE if segment["roles"] >> (r - 1) & 1):
            where = f"{name}, role {role}"
            if role not in mine or str(role) != streams.get(mine[role][0], {}).get("role"):
                faults.append(f"{where}: no deliveries or no ledger")
                continue
            number, entry = mine[role]
            ledger = {k: int(streams[number].get(k, -1)) for k in ("submitted", "presented", "discarded", "unknown")}
            submitted, presented, discarded, unknown = ledger.values()
            planned = math.ceil(segment["ms"] / 1000 / PERIOD[role] - 1e-9) * FRAMES[role]
            if min(ledger.values()) < 0 or submitted != presented + discarded + unknown or submitted != entry["delivered"]:
                faults.append(f"{where}: the ledger does not match the deliveries")
            if not killed and (discarded or unknown or submitted != planned):
                faults.append(f"{where}: not everything planned was presented")
            for side, heard, missing in zip(("left", "right"), entry["heard"], entry["missing"]):
                missing = entry["delivered"] if missing is None else missing
                # What was heard must be one piece from the start, and hold all that was presented.
                if heard != missing or heard < presented:
                    faults.append(f"{where}, {side}: lost at frame {missing} of {presented} presented")
                if heard > submitted - discarded:
                    faults.append(f"{where}, {side}: discarded frames were heard")
    if set(streams) - set(epochs) or set(epochs) - set(streams) or not ledgers:
        faults.append("ledgers and deliveries name different streams")
    if located["unexplained_samples"]:
        faults.append("the capture holds sound that no delivery explains")
    if any(s["fault"] and s["fault"]["kind"] == "route" for s in plan.values()) and not all(located["captured_frames"]):
        faults.append("only one output played")
    return not faults and bool(plan), {"faults": faults[:20], "ledgers": ledgers, "captured_frames": located["captured_frames"],
                                       "unexplained_samples": located["unexplained_samples"]}
