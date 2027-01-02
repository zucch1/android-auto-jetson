# SPDX-License-Identifier: GPL-3.0-or-later
"""Judges one run of the audio bench from its files. No evidence is never a pass.

    timeline.csv  what took effect in the source's timeline, when, and until when
    states.csv    whether the source knew the schedule and the observed position
    packets.csv   every delivery; slices.csv its continuous pieces on the monitor
    run           the plan, the source's ledgers, when each fault came, CPU
    located       silences in each segment's sound, and what no delivery explains

All files are read as streams, so a long run needs little memory.
"""
from collections import Counter, deque, namedtuple
import heapq
import math

MS = 1_000_000
RATE = {1: 48000, 2: 16000, 3: 16000}
PERIOD = {1: 2048 / 48000, 2: 768 / 16000, 3: 768 / 16000}
FRAMES = {1: 2048, 2: 768, 3: 768}
# docs/resource-handoff.md section 4.3, and docs/capability-gate.md for the CPU.
P99_MS, WORST_MS, UNKNOWN_MS, CAP_MS, CPU_PERCENT = 5, 10, 100, 700, 50
PROFILES = {"wifi": (210, 300), "usb": (60, 200)}  # depth, latency limit in ms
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

    def add(self, error, segment, at, weight=1):
        if error is None:
            self.missing += weight
            if len(self.where) < 5:
                self.where.append([segment, round((at - self.sounds[segment]["from"]) / MS, 1)])
        else:
            self.counts[math.ceil(abs(error) / 1000)] += weight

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
    """Replay accepted changes in order. A refresh replaces its slot, a fence clears both routes."""

    def __init__(self, path, states):
        self.states = []
        changes = ((at, 4, scheduled, observed) for at, scheduled, observed in states)
        reports = (tuple(map(int, r)) for r in rows(path))
        self.events = heapq.merge(reports, changes, key=lambda r: r[0])
        self.next = next(self.events, None)
        self.selected = self.holds = 0
        self.ranges, self.position = {}, None

    def advance(self, until, observe):
        while self.next and self.next[0] <= until:
            event = self.next
            self.next = next(self.events, None)
            if event[1] == 4:
                # A forward schedule may be revised before the first sound.
                last = next(reversed(self.ranges.values()), None)
                future = last[2:] if last and event[0] < last[0] else (0, 0)
                self.states.append((event[0], *event[2:], self.selected, future))
                continue
            at, kind, route, valid, first, end, start, stop = event
            if kind in (0, 3):
                self.ranges.clear()
                self.position = None
                if kind == 3:
                    self.selected = route
                    self.holds += not route
            elif route == self.selected:
                if kind == 1:
                    self.ranges[first, end] = valid, start, stop, at
                    if len(self.ranges) > 64:
                        del self.ranges[next(iter(self.ranges))]
                else:
                    self.position = event
                    observe(*event)

    def schedule(self, sink, content, at):
        if sink == self.selected:
            for first, end in reversed(self.ranges):
                if first <= content < end:
                    valid, start, stop, _ = self.ranges[first, end]
                    if at < valid:
                        return first, end, start, stop
                    break
        return None


def silence_of(fault, sound):
    """Only the interruption at the injection, ending with the first resumed sample."""
    kind, at = fault["kind"], fault["at"]
    if kind == "kill":
        return [sound["to"], None] if at <= sound["to"] <= at + UNKNOWN_MS * MS else None
    for begin, end, before, after, *_ in sound["silences"]:
        if kind == "stall" and at <= begin <= at + fault["ms"] * MS <= end:
            return [begin, end]
        if at <= begin <= at + UNKNOWN_MS * MS:
            if (kind == "route" and before != after) or (kind == "stop" and end >= at + fault["ms"] * MS):
                return [begin, end]
    return None


def unknown_after(states, bit, fault, onset, resume, sink, observed_at, deadline):
    """Every state transition counts. A forward schedule can precede the first resumed sample."""
    known = began = None
    for at, scheduled, observed, route, future in states:
        flag = observed if bit else scheduled
        if at <= fault["at"]:
            known = flag
        elif known != 1:
            return "not known before the fault"
        elif at > deadline:
            break
        elif not flag:
            if began is None:
                began = at
        elif began is not None:
            stop, accepted = future
            fresh = (observed_at and at >= observed_at) if bit else accepted >= began and stop > resume
            if at <= onset or route != sink or not fresh:
                return "stale known"
            return max(0, began - onset) / MS
    return "never unknown" if began is None else "not known again"


def difference(at, content, first, end, start, stop):
    return at - (start + (content - first) * (stop - start) / (end - first))


def span(n):
    return n * 10**9 // 48000


Row = namedtuple("Row", "at name role epoch first frames left right content phone arrival sink quiet_until", defaults=[0] * 11)


def stretches(root):
    """Merge overlapping roles. Split at most every millisecond, retaining both channels.

    first and count are in monitor frames, including all three repeats of each mono sample.
    The original packet arrival is constant. An unheard tail still occupies source positions.
    """
    pending = []
    for row in rows(root / "slices.csv"):
        role, epoch, first, frames, left, right, content, phone, arrival, sink, at = map(int, row[1:])
        while pending and pending[0][0] <= at:
            yield heapq.heappop(pending)
        for i in range(0, frames, 48):
            n = min(48, frames - i)
            offset = span(i)
            yield_at = at + offset if at else 0
            heapq.heappush(pending, Row(yield_at, row[0], role, epoch, first + i, n, min(n, max(0, left - i)),
                                     min(n, max(0, right - i)), content + offset, phone + offset, arrival, sink))
    while pending:
        yield heapq.heappop(pending)


def table(root, sounds, timeline, observe):
    """Join the captured rows and interruptions to AA's state at output time.

    Role zero represents silence across the mix. Keep identical consecutive
    silent milliseconds as a single interval. Time zero means never heard.
    """
    quiet = (Row(begin, s["name"], sink=sink, quiet_until=end)
             for s in sounds.values() for begin, end, sink, *_ in s["silences"])
    origins = {}
    for row in heapq.merge(stretches(root), quiet):
        if row.at:
            timeline.advance(row.at, observe)
        # Consumer::record rounds the stream origin once, then counts frames.
        # Re-rounding every packet's whole-us timestamp can shift media by one frame.
        if row.role and not row.first:
            origins[row.epoch] = (row.content * 48000 + 500_000_000) // 10**9
        content = span(origins.get(row.epoch, 0) + row.first)
        schedule = timeline.schedule(row.sink, content, row.at) if row.role and row.at else None
        pos = timeline.position
        yield row, content, schedule, pos if pos and pos[2] == row.sink and row.at < pos[3] else None
    timeline.advance(math.inf, observe)


def score(root, run, located):
    plan = {s["name"]: s for s in run["plan"]}
    sounds = {s["name"]: s for s in located["segments"]}
    states = (tuple(map(int, row)) for row in rows(root / "states.csv"))
    inject = run.get("inject")
    limits = {}

    def limit(name, passed, **values):
        limits[name] = {"verdict": "pass" if passed else "fail", **values}

    silences, gaps = {}, Counter()
    for name, segment in plan.items():
        fault, sound = segment["fault"], sounds.get(name)
        if fault:
            silences[name] = silence_of(fault, sound) if sound and fault.get("at") else None

    timeline = Timeline(root / "timeline.csv", states)
    schedule, observed = Errors(sounds), Errors(sounds)
    # Older --keep directories predate the profiles and used 200 ms.
    profile = run.get("settings", {}).get("profile")
    budget = PROFILES[profile][1] if profile else 200
    latency, recovery, hold, late = {}, {}, {}, 0
    ordinary_hold = 0
    recent, epochs, drift = deque(), {}, {}
    comparable, started, fresh, routes = set(), {}, {}, {}
    counts, interrupted = Counter(), Counter()
    last_heard = disorder = impossible = 0

    def seen(at, kind, route, valid, first, end, start, stop):
        # An observation is retrospective. Compare only to captured rows it actually describes.
        matched = False
        for heard, content, sink, key, count in reversed(recent):
            if at - heard > UNKNOWN_MS * MS:
                break
            if route != sink or not first <= content < end:
                continue
            name, role, phase = key
            observed.add(difference(heard, content, first, end, start, stop), name, heard, count)
            comparable.add(key)
            fresh.setdefault((name, phase), at)
            matched = True
        if not matched and recent and recent[-1][0] >= at - UNKNOWN_MS * MS:
            name = recent[-1][3][0]
            fault = plan.get(name, {}).get("fault")
            if not fault or at < fault["at"] or recent[-1][3][2]:
                observed.add(None, name, at)

    for row, content, report, position in table(root, sounds, timeline, seen):
        at, name, role, epoch, first, frames, left, right, _, phone, arrival, sink, quiet_until = row
        if not role:
            bucket = interrupted if [at, quiet_until] == silences.get(name) else gaps
            bucket[name] += math.ceil((quiet_until - at) / MS)
            continue
        entry = epochs.setdefault(epoch, {"segment": name, "role": role, "delivered": 0, "heard": [0, 0]})
        entry["delivered"] = max(entry["delivered"], first + frames)
        for channel, heard in enumerate((left, right)):
            if heard and first != entry["heard"][channel]:
                entry["disordered"] = True
            entry["heard"][channel] += heard
        if not left and not right:
            continue
        disorder += at < last_heard
        last_heard = max(last_heard, at)
        silence, fault = silences.get(name), plan.get(name, {}).get("fault")
        resumed = bool(silence and silence[1] and at >= silence[1])
        key = name, role, resumed
        count = left + right
        # The last repeat is the worst latency. Phone time advances with the samples.
        impossible += arrival > at
        hold[name] = max(hold.get(name, 0), at - phone)
        after = silence and silence[1] and at >= fault["at"]
        if not (resumed and name.startswith("beyond_cap")):
            ordinary_hold = max(ordinary_hold, at - phone)
        bucket = recovery if after else latency
        bucket[name] = max(bucket.get(name, 0), at + span(max(left, right) - 1) - arrival)
        if after:
            counts[name] += 1
        if name.startswith("steady"):
            late = max(late, arrival - phone)
            d = drift.setdefault((name, role), [math.inf, -math.inf, 0])
            d[0], d[1], d[2] = min(d[0], at - phone), max(d[1], at - phone), d[2] + 1
        # Only output timing is suspended during a declared interruption.
        if fault and silence and at >= fault["at"] and not resumed:
            interrupted[name] += 1
            continue
        started.setdefault(key, at)
        recent.append((at, content, sink, key, count))
        while at - recent[0][0] > UNKNOWN_MS * MS:
            recent.popleft()
        routes.setdefault((name, resumed), sink)
        schedule.add(difference(at, content, *report) if report else None, name, at, count)
        if not position and (key in comparable or at - started[key] >= UNKNOWN_MS * MS):
            observed.add(None, name, at, count)
    for key in started.keys() - comparable:
        observed.add(None, key[0], started[key])

    steady = [n for n in plan if n.startswith("steady")]
    silent = [n for n in plan if n not in latency]
    limit("schedule_error", schedule.passed() and not silent and not disorder,
          max_p99_ms=P99_MS, max_worst_ms=WORST_MS, **schedule.values())
    limit("observed_position", observed.passed() and not silent,
          max_p99_ms=P99_MS, max_worst_ms=WORST_MS, **observed.values())

    changes = {}
    for name in steady:
        for role in RATE:
            if plan[name]["roles"] >> (role - 1) & 1:
                d = drift.get((name, role))
                changes[f"{name}/{role}"] = (d[1] - d[0]) / MS if d and d[2] > 1 else None
    limit("drift", bool(changes) and all(c is not None and c <= P99_MS for c in changes.values()) and not gaps,
          max_change_ms=P99_MS, change_ms=changes, unexpected_silence_rows=gaps)

    limit("latency", bool(plan) and not silent and not impossible and all(0 < x <= budget * MS for x in latency.values()), max_ms=budget,
          worst_ms=round(max(latency.values(), default=0) / MS, 1),
          segments={n: round(x / MS, 1) for n, x in latency.items()}, without_sound=silent, before_arrival=impossible)

    if inject:
        limits["unknown_after_fault"] = {"verdict": "not_judged"}
        limits["recovery_latency"] = {"verdict": "not_judged"}
    else:
        allowances = {n: gap[1] - gap[0] for n, gap in silences.items() if gap and gap[1]}
        expected = {n for n in silences if plan[n]["fault"]["kind"] != "kill"}
        complete = bool(expected) and allowances.keys() == expected
        limit("recovery_latency", complete and all(0 < recovery.get(n, 0) <= budget * MS + gap for n, gap in allowances.items()),
              missing=sorted(expected - recovery.keys()),
              segments={n: {"rows": counts[n], "interruption_ms": round(gap / MS, 3),
                            "max_ms": round(budget + gap / MS, 3), "worst_ms": round(recovery.get(n, 0) / MS, 3)}
                        for n, gap in allowances.items()})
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
            target = name if silence[1] else following[0] if following else None
            key = target, bool(silence[1])
            resume = silence[1] or sounds.get(target, {}).get("from", math.inf)
            found = [unknown_after(timeline.states, bit, fault, onset, resume, routes.get(key), fresh.get(key), sounds.get(target, {}).get("to", 0))
                     for bit in (0, 1)]
            waits[name] = [round(x, 1) if isinstance(x, float | int) else x for x in found]
            fine &= all(isinstance(x, float | int) and x <= UNKNOWN_MS for x in found)
        kinds = {segment["fault"]["kind"] for segment in plan.values() if segment["fault"]}
        limit("unknown_after_fault", fine and {"stall", "stop", "route", "kill"} <= kinds, max_ms=UNKNOWN_MS, schedule_and_observed_ms=waits)

    exact, details = accounting(run, plan, epochs, located)
    limit("accounting", exact, **details)

    beyond = {name: round(ns / MS, 1) for name, ns in hold.items() if ns > CAP_MS * MS}
    planned = [n for n in plan if n.startswith("beyond_cap")]
    limit("hold_cap", not silent and 0 < ordinary_hold <= CAP_MS * MS, max_ms=CAP_MS,
          worst_ms=round(ordinary_hold / MS, 1))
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
        "holds": timeline.holds, "interrupted_rows": interrupted,
        # The daemon's own cycles stopped. That is the machine or PipeWire, not the transport.
        "graph_standstills_ms": [e["ms"] for e in run["events"] if e["event"] == "standstill"],
        "worst_capture_lag_ms": located["worst_callback_lag_ms"],
        "not_judged": NOT_JUDGED,
    }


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
            if entry.get("disordered"):
                faults.append(f"{where}: out of order or duplicate samples")
            if min(ledger.values()) < 0 or submitted != presented + discarded + unknown or submitted * (48000 // RATE[role]) != entry["delivered"]:
                faults.append(f"{where}: the ledger does not match the deliveries")
            if not killed and (discarded or unknown or submitted != planned):
                faults.append(f"{where}: not everything planned was presented")
            for side, heard in zip(("left", "right"), entry["heard"]):
                if heard < presented * (48000 // RATE[role]):
                    faults.append(f"{where}, {side}: heard only {heard} output frames")
                if heard > (submitted - discarded) * (48000 // RATE[role]):
                    faults.append(f"{where}, {side}: discarded frames were heard")
    if streams.keys() != epochs.keys() or not ledgers:
        faults.append("ledgers and deliveries name different streams")
    if located["unexplained_samples"]:
        faults.append("the capture holds sound that no delivery explains")
    if any(s["fault"] and s["fault"]["kind"] == "route" for s in plan.values()) and not all(located["captured_frames"]):
        faults.append("only one output played")
    return not faults and bool(plan), {"faults": faults[:20], "ledgers": ledgers, "captured_frames": located["captured_frames"],
                                       "unexplained_samples": located["unexplained_samples"]}
