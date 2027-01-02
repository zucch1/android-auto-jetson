#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Each case is a bad run that judge.py must not pass. The synthetic control passes, including the intentional hold challenge.

    test_judge.py                            the cases, without PipeWire or a build
    test_judge.py PROGRAM                    also those that need aa-audio-bench
    test_judge.py PROGRAM --memory SECONDS   peak memory of the analysis of a long run
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).parent))
import bench
import judge

MS = judge.MS
PROGRAM = None
ORIGIN = 10**12
LATENCY, EARLY, AT = 130, 20, 1536  # ms: phone to sound, phone to arrival, content of the first silent sound
EDGE = {"stall": 140, "stop": 10, "route": 5, "kill": 10}  # ms from the fault to the silence


def silence_ms(fault):
    kind, value = fault
    return {"stall": value - 110, "stop": value + 20, "route": 35, "kill": None}[kind]


def synthesize(root, seconds=0):
    """A lossless control, including the required over-cap hold. Returns its plan and what `locate` would print."""
    segments = [("steady", 7, 20000, None), *bench.FAULTS]
    if seconds:
        size = max(600, -(-seconds // 10))
        steady = [(f"steady-{n}", 7, 1000 * min(size, seconds - at), None) for n, at in enumerate(range(0, seconds, size))]
        segments = [*((n + "-1", *rest) for n, *rest in bench.FAULTS), *steady, *((n + "-2", *rest) for n, *rest in bench.FAULTS)]
    run = {"settings": {"profile": "usb"}, "plan": [], "events": [], "quantum": 0, "inject": None,
           "cpu": {s[0]: {"source": 1.0, "consumer": 1.0, "pipewire": 1.0} for s in segments}}
    located = {"segments": [], "captured_frames": [1, 1], "unexplained_samples": 0, "worst_callback_lag_ms": 1.0}
    files = {n: open(root / f"{n}.csv", "w", encoding="ascii") for n in ("packets", "slices", "timeline", "states", "played")}
    start, epoch, positions, ledger, sink = ORIGIN, 0, {1: 0, 2: 0, 3: 0}, {}, 1

    def write(name, *values):
        files[name].write(",".join(map(str, values)) + "\n")

    def close(reason):
        totals = {k: sum(int(e[k]) for e in ledger.values()) for k in ("submitted", "presented", "discarded", "unknown")}
        event = {"event": "ledger", "reason": reason, **{k: str(v) for k, v in totals.items()}}
        for number, fields in ledger.items():
            event.update({f"epoch.{number}.{k}": str(v) for k, v in fields.items()})
        run["events"].append(event)
        ledger.clear()

    write("states", ORIGIN - 10**9, 0, 0)
    for name, mask, length, fault in segments:
        start += 1000 * MS
        kind = fault and fault[0]
        quiet = silence_ms(fault) if fault else 0
        begin = start + LATENCY * MS
        dry = begin + AT * MS
        came = dry - EDGE[kind] * MS if fault else None
        back = dry + quiet * MS if quiet else None
        run["plan"].append({"name": name, "roles": mask, "ms": length, "fault": fault and {"kind": kind, "ms": fault[1], "at": came}})
        packets, slices, end = [], [], 0
        for role in (r for r in judge.RATE if mask >> (r - 1) & 1):
            epoch += 1
            frames, rate, count, heard = judge.FRAMES[role], judge.RATE[role], 0, 0
            while count * frames * 1000 < length * rate:
                offset = count * frames * 10**9 // rate
                after = bool(fault) and offset >= AT * MS
                arrival = start + offset + EARLY * MS
                if kind == "stall" and arrival > came:
                    arrival = max(arrival, came + fault[1] * MS + MS)
                if kind == "kill" and after and offset >= AT * MS + 2 * frames * 10**9 // rate:
                    break
                at = 0 if after and kind == "kill" else begin + offset + (quiet * MS if after else 0)
                first = count * frames
                packets.append((arrival, role, frames, positions[role], epoch, first, 1 + start - ORIGIN + offset, start + offset))
                if at:
                    write_sink = 2 if kind == "route" and after else sink
                    for n, size in cut(frames, rate // 100):
                        time = n * 10**9 // rate
                        samples = size * (48000 // rate)
                        slices.append((at + time, role, epoch, (first + n) * (48000 // rate), samples, samples, samples,
                                       1 + start - ORIGIN + offset + time, start + offset + time, arrival, write_sink))
                    packets[-1] += (at, write_sink)
                    heard += frames
                    end = max(end, at + frames * 10**9 // rate)
                else:
                    slices.extend((0, role, epoch, (first + n) * (48000 // rate), size * (48000 // rate), 0, 0, 1, 1, 1, 0) for n, size in cut(frames, rate // 100))
                positions[role] += frames
                count += 1
            ledger[epoch] = {"role": role, "submitted": count * frames, "presented": heard, "discarded": 0, "unknown": count * frames - heard}
        for arrival, role, frames, position, number, first, content, phone, *_ in sorted(packets):
            write("packets", name, role, frames, position, number, first, content, phone, arrival)
        for at, role, frames, position, where in sorted((p[8], p[1], p[2], p[3], p[9]) for p in packets if len(p) > 8):
            write("played", role, frames, position, at, where)
        for at, role, *rest in sorted(slices):
            write("slices", name, role, *rest, at)
        sound = {"name": name, "from": begin, "to": end, "silences": []}
        if back:
            sound["silences"].append([dry, back, sink, 2 if kind == "route" else sink])
        located["segments"].append(sound)
        schedule(write, begin, end, dry if fault else None, back, start - ORIGIN, sink, kind == "route")
        if kind == "route":
            sink = 2
        if kind == "kill":
            close("disconnected")
            sink = 1
        start = end
    close("session_end")
    for file in files.values():
        file.close()
    return run, located


def cut(frames, step):
    at = 0
    while at < frames:
        size = frames - at if frames - at < 2 * step else step
        yield at, size
        at += size


def schedule(write, begin, end, dry, back, content, sink, switch):
    """Barriers, 384 ms of schedule at a time every 30 ms, and the position each 32 ms."""
    out = []
    for first, last, shift in ([(begin, end, 0)] if not dry else [(begin, dry, 0)] + ([(back, end, back - dry)] if back else [])):
        route = 2 if switch and shift else sink
        out.append((first - 25 * MS, "timeline", 3, route, 0, 0, 0, 0, 0))
        out.append((first - 20 * MS, "states", 1, 0))
        for at in range(first - 20 * MS, last, 30 * MS):
            for start in {first + (max(at, first) - first) // (384 * MS) * 384 * MS, first + (at + 90 * MS - first) // (384 * MS) * 384 * MS}:
                here = content + start - shift - begin
                out.append((at, "timeline", 1, route, at + 80 * MS, here, here + 384 * MS, start, start + 384 * MS))
        for at in range(first + 32 * MS, last, 32 * MS):
            here = content + at - 24 * MS - shift - begin
            out.append((at, "timeline", 2, route, at + 80 * MS, here, here + 21 * MS, at - 24 * MS, at - 3 * MS))
        out.append((first + 33 * MS, "states", 1, 1))
        out.append((last + 5 * MS, "timeline", 3, 0, 0, 0, 0, 0, 0))
        out.append((last + 6 * MS, "states", 0, 0))
    for at, name, *rest in sorted(out):
        write(name, at, *rest)


class Case(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.good = Path(tempfile.mkdtemp(prefix="aaj-"))
        cls.evidence = json.dumps(synthesize(cls.good))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.good)

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="aaj-"))
        self.addCleanup(shutil.rmtree, self.root)
        for file in self.good.glob("*.csv"):
            shutil.copy(file, self.root)
        self.run_, self.located = json.loads(self.evidence)

    def edit(self, name, change):
        """`change` gets each row as a list, integers where possible, and returns it or None."""
        path = self.root / f"{name}.csv"
        old = [[int(x) if x.lstrip("-").isdigit() else x for x in row] for row in judge.rows(path)]
        new = [row for row in map(change, old) if row]
        path.write_text("".join(",".join(map(str, row)) + "\n" for row in new), encoding="ascii")

    def segment(self, name):
        return next(s for s in self.run_["plan"] if s["name"] == name)

    def sound(self, name):
        return next(s for s in self.located["segments"] if s["name"] == name)

    def judge(self):
        return judge.score(self.root, self.run_, self.located)

    def rejects(self, *limits):
        result = self.judge()
        bad = {n for n, x in result["limits"].items() if x["verdict"] != "pass"}
        self.assertEqual(bad, set(limits), json.dumps(result["limits"], indent=1))
        self.assertNotEqual(result["verdict"], "pass")
        return result


class Judge(Case):
    def test_a_good_run(self):
        result = self.judge()
        self.assertEqual(result["verdict"], "pass", result)
        self.assertEqual(result["beyond_cap"]["verdict"], "counted_failure")
        stop = result["limits"]["recovery_latency"]["segments"]["consumer_stall"]
        self.assertGreater(stop["rows"], 0)
        self.assertAlmostEqual(stop["worst_ms"], 478, delta=0.03)
        self.assertEqual(stop["max_ms"], 520)

    # 1. The schedule
    def test_schedules_that_were_never_valid(self):
        self.edit("timeline", lambda r: None if r[1] == 1 else r)
        self.rejects("schedule_error", "unknown_after_fault")

    def test_a_schedule_that_ran_out_before_the_sound(self):
        self.edit("timeline", lambda r: [*r[:3], r[0] + 1, *r[4:]] if r[1] == 1 else r)
        self.rejects("schedule_error")

    def test_a_few_late_slices_without_a_schedule(self):
        # 4 % of the steady sound comes 20 ms late, and the schedule for it had just run out.
        begin = self.sound("steady")["from"]
        inside = lambda at: begin + 5000 * MS <= at < begin + 5800 * MS
        self.edit("timeline", lambda r: None if r[1] == 1 and inside(r[0]) else r)
        self.edit("slices", lambda r: [*r[:-1], r[-1] + 20 * MS] if r[0] == "steady" and inside(r[-1]) else r)
        result = self.judge()
        self.assertEqual(result["limits"]["schedule_error"]["verdict"], "fail")
        self.assertGreater(result["limits"]["schedule_error"]["without_evidence"], 0)

    def test_one_schedule_12_ms_off(self):
        self.edit("timeline", lambda r: [*r[:6], r[6] + 12 * MS, r[7] + 12 * MS] if r[1] == 1 else r)
        self.rejects("schedule_error")

    def handover(self, ms):
        """A new generation replaces the schedule and gives it again only `ms` later."""
        at = self.sound("steady")["from"] + 5001 * MS
        rows = [list(map(int, row)) for row in judge.rows(self.root / "timeline.csv")]
        again = [[at + ms * MS, *r[1:]] for r in rows if r[1] in (1, 2) and at - 40 * MS < r[0] <= at]
        rows = [r for r in rows if not at < r[0] <= at + ms * MS] + [[at, 3, 1, 0, 0, 0, 0, 0]] + again
        rows.sort(key=lambda r: r[0])
        (self.root / "timeline.csv").write_text("".join(",".join(map(str, r)) + "\n" for r in rows))

    def test_cleared_schedule_cannot_bridge_four_ms(self):
        self.handover(4)
        self.rejects("schedule_error", "observed_position")

    def test_a_schedule_that_is_replaced_late(self):
        self.handover(25)
        self.rejects("schedule_error", "observed_position")

    def test_inactive_route(self):
        self.edit("timeline", lambda r: [*r[:2], 3 - r[2], *r[3:]] if r[1] in (1, 2) else r)
        self.rejects("schedule_error", "observed_position", "unknown_after_fault")

    def test_last_sample_is_238_ms_after_delivery(self):
        self.edit("slices", lambda r: [*r[:9], r[9] - 80 * MS, *r[10:]] if r[0] == "guidance" and r[3] < 2304 else r)
        result = self.rejects("latency")
        self.assertEqual(result["limits"]["latency"]["worst_ms"], 238)

    def test_permanent_latency_after_route_change(self):
        back = self.sound("route")["silences"][0][1]
        self.edit("slices", lambda r: [*r[:9], r[9] - 47 * MS, *r[10:]] if r[0] == "route" and r[-1] >= back else r)
        segment = self.rejects("recovery_latency")["limits"]["recovery_latency"]["segments"]["route"]
        self.assertEqual(segment["max_ms"], 235)
        self.assertAlmostEqual(segment["worst_ms"], 240, delta=0.03)

    def test_media_uses_the_rounded_stream_origin_on_resume(self):
        # The first observed Wi-Fi resume had a 10,666 ns difference between
        # the packet stamp and the scheduled frame, just over half a frame.
        back = self.sound("consumer_stall")["silences"][0][1]
        self.edit("slices", lambda r: [*r[:7], r[7] - 10667, *r[8:]]
                  if r[0] == "consumer_stall" and r[1] == 1 and r[-1] == back else r)
        self.assertEqual(self.judge()["verdict"], "pass")

    def test_unknown_for_only_four_ms(self):
        dry = self.sound("consumer_stall")["silences"][0][0]
        path = self.root / "states.csv"
        lines = path.read_text().splitlines()
        path.write_text("\n".join(sorted(lines + [f"{dry + 10 * MS},1,1"])) + "\n")
        self.rejects("unknown_after_fault")

    def test_missing_first_460_ms_of_resumed_schedule(self):
        back = self.sound("route")["silences"][0][1]
        self.edit("timeline", lambda r: None if r[1] == 1 and back - 25 * MS <= r[0] < back + 460 * MS else r)
        self.rejects("schedule_error", "unknown_after_fault")

    def test_guidance_with_only_unrelated_positions(self):
        sound = self.sound("guidance")
        self.edit("timeline", lambda r: [*r[:4], 0, MS, *r[6:]] if r[1] == 2 and sound["from"] < r[0] < sound["to"] else r)
        self.rejects("observed_position")

    def test_only_role_three_drifts(self):
        begin = self.sound("steady")["from"]
        self.edit("slices", lambda r: [*r[:-1], r[-1] + (r[-1] - begin) // 2500] if r[:2] == ["steady", 3] else r)
        changes = self.judge()["limits"]["drift"]
        self.assertEqual(changes["verdict"], "fail")
        self.assertAlmostEqual(changes["change_ms"]["steady/3"], 8, delta=0.1)
        self.assertEqual(changes["change_ms"]["steady/1"], 0)

    def test_twenty_ms_reanchor_during_sound(self):
        self.handover(20)
        self.rejects("schedule_error", "observed_position")

    # 2. Accounting
    def lose(self, segment, channel, count=3):
        """10 ms slices of media that nobody heard, well before the end."""
        left = [count]

        def change(r):
            if r[0] == segment and r[1] == 1 and r[3] >= 20480 and r[-1] and left[0]:
                left[0] -= 1
                r[channel] = 0
                if not r[5] and not r[6]:
                    r[-1] = 0
            return r
        self.edit("slices", change)

    def test_a_loss_hidden_in_the_unknown_tail_of_a_disconnect(self):
        self.edit("slices", lambda r: [*r[:5], 0, 0, *r[7:-1], 0] if r[0] == "disconnect" and r[1] == 1 and r[3] == 20480 else r)
        self.rejects("accounting")

    def test_a_loss_in_one_channel(self):
        self.lose("steady", 6)
        self.rejects("accounting")

    def test_a_silent_right_channel(self):
        self.edit("slices", lambda r: [*r[:6], 0, *r[7:]])
        self.rejects("accounting")

    def test_a_stream_without_a_ledger(self):
        self.run_["events"][-1] = {k: v for k, v in self.run_["events"][-1].items() if not k.startswith("epoch.")}
        self.rejects("accounting")

    def test_a_delivery_that_was_never_made(self):
        role_end = max(r[3] for r in ([int(x) if x.isdigit() else x for x in row] for row in judge.rows(self.root / "slices.csv"))
                       if r[0] == "after" and r[1] == 1)
        self.edit("slices", lambda r: None if r[0] == "after" and r[1] == 1 and r[3] > role_end - 2048 else r)
        self.rejects("accounting")

    # 3. Faults
    def test_a_state_that_was_already_unknown(self):
        came = self.segment("consumer_stall")["fault"]["at"]
        begin = self.sound("consumer_stall")["from"]
        self.edit("states", lambda r: [r[0], 0, 0] if begin - 100 * MS < r[0] < came else r)
        self.rejects("unknown_after_fault")

    def test_no_states(self):
        self.edit("states", lambda r: None)
        self.rejects("unknown_after_fault")

    def test_a_state_that_stays_known(self):
        sound = self.sound("route")
        self.edit("states", lambda r: None if sound["from"] + 100 * MS < r[0] < sound["to"] else r)
        self.rejects("unknown_after_fault")

    def test_a_state_that_never_comes_back(self):
        silence = self.sound("consumer_stall")["silences"][0]
        end = self.sound("consumer_stall")["to"]
        self.edit("states", lambda r: None if silence[1] - 50 * MS < r[0] <= end else r)
        self.rejects("unknown_after_fault")

    def test_only_the_position_stays_known(self):
        sound = self.sound("consumer_stall")
        self.edit("states", lambda r: [*r[:2], 1] if sound["from"] + 50 * MS < r[0] < sound["to"] else r)
        self.rejects("unknown_after_fault")

    def test_an_unknown_that_came_late(self):
        silence = self.sound("source_stall")["silences"][0]
        self.edit("states", lambda r: [r[0] + 110 * MS, *r[1:]] if silence[0] <= r[0] < silence[0] + 50 * MS else r)
        self.rejects("unknown_after_fault")

    def test_a_longer_silence_elsewhere_is_not_the_fault(self):
        # The stall came 600 ms later than the only silence there is.
        self.segment("source_stall")["fault"]["at"] += 600 * MS
        self.assertIn("unknown_after_fault", {n for n, x in self.judge()["limits"].items() if x["verdict"] == "fail"})

    def test_a_cap_that_was_never_passed(self):
        self.edit("slices", lambda r: [*r[:8], r[-1] - 130 * MS, r[9], r[10], r[-1]] if r[0] == "beyond_cap" and r[-1] else r)
        self.rejects("recovery_beyond_cap")

    def test_a_condition_that_was_left_out(self):
        self.run_["plan"] = [s for s in self.run_["plan"] if s["name"] != "guidance"]
        result = self.judge()
        self.assertNotEqual(result["verdict"], "pass")
        self.assertEqual(result["limits"]["conditions"], {"verdict": "not_judged", "left_out": ["guidance"]})

    # The observed position
    def test_no_observed_position(self):
        self.edit("timeline", lambda r: None if r[1] == 2 else r)
        self.rejects("observed_position", "unknown_after_fault")

    def test_a_wrong_observed_position(self):
        self.edit("timeline", lambda r: [*r[:6], r[6] - 12 * MS, r[7] - 12 * MS] if r[1] == 2 else r)
        self.rejects("observed_position")

    # 4. Drift and latency
    def slow(self, delay):
        """Steady sound comes later and later by delay(ns since it began), and every report follows it."""
        begin, end = self.sound("steady")["from"], self.sound("steady")["to"]
        extra = lambda at: delay(at - begin) if begin <= at < end else 0
        self.edit("slices", lambda r: [*r[:-1], r[-1] + extra(r[-1])])
        self.edit("timeline", lambda r: [r[0] + extra(r[0]), r[1], r[2], r[3] and r[3] + extra(r[0]) + 60 * MS, *r[4:6],
                                         r[6] + extra(r[6]), r[7] + extra(r[7] - 1)] if r[1] in (1, 2) else [r[0] + extra(end - 1), *r[1:]] if r[0] == end + 5 * MS else r)
        self.sound("steady")["to"] += extra(end - 1)

    def test_delay_that_a_moving_schedule_hides(self):
        self.slow(lambda t: t // 400)  # 2500 ppm: 50 ms in 20 s
        result = self.rejects("drift", "latency")
        self.assertAlmostEqual(result["limits"]["drift"]["change_ms"]["steady/1"], 50, delta=1)

    def test_a_silence_that_no_late_delivery_explains(self):
        sound = self.sound("steady")
        middle = sound["from"] + 384 * 20 * MS
        self.slow(lambda t: 21 * MS if t >= 384 * 20 * MS else 0)
        sound["silences"].append([middle, middle + 21 * MS, 1, 1])
        self.rejects("drift")

    def test_latency_outside_steady_playback(self):
        self.edit("slices", lambda r: [*r[:9], r[9] - 95 * MS, r[10], r[-1]] if r[0] == "guidance" and r[-1] else r)
        self.rejects("latency")

    def test_latency_that_a_fault_does_not_explain(self):
        back = self.sound("consumer_stall")["silences"][0][1]
        self.edit("slices", lambda r: [*r[:9], r[9] - 95 * MS, r[10], r[-1]] if r[0] == "consumer_stall" and r[-1] >= back else r)
        self.rejects("recovery_latency")

    def test_plain_limit_before_fault_and_in_following_segment(self):
        fault = self.segment("route")["fault"]["at"]
        self.edit("slices", lambda r: [*r[:9], r[9] - 80 * MS, *r[10:]]
                  if (r[0] == "route" and r[-1] < fault - 100 * MS) or r[0] == "after" else r)
        measured = self.rejects("latency")["limits"]["latency"]["segments"]
        self.assertEqual(measured["after"], 238)
        self.assertGreater(measured["route"], 200)
        self.run_["settings"]["profile"] = "wifi"
        self.assertEqual(self.judge()["verdict"], "pass")

    def test_only_planned_over_cap_hold_is_allowed(self):
        self.edit("slices", lambda r: [*r[:8], r[8] - 600 * MS, *r[9:]] if r[0] == "after" else r)
        self.rejects("hold_cap")

    def test_no_cpu_figure(self):
        del self.run_["cpu"]["guidance"]
        self.rejects("source_cpu")

    def test_no_evidence_at_all(self):
        for name in ("slices", "timeline", "states"):
            self.edit(name, lambda r: None)
        empty = {**self.located, "segments": []}
        result = judge.score(self.root, {"plan": [], "events": [], "cpu": {}, "quantum": 0, "inject": None}, empty)
        self.assertEqual({x["verdict"] for x in result["limits"].values()}, {"fail", "not_judged"}, json.dumps(result, indent=1))
        self.run_["cpu"], self.run_["events"] = {}, []
        result = judge.score(self.root, self.run_, empty)
        self.assertEqual({n for n, x in result["limits"].items() if x["verdict"] == "pass"}, {"conditions"})


class Capture(Case):
    """From a capture on disk, through `aa-audio-bench locate`."""

    def setUp(self):
        if not PROGRAM:
            self.skipTest("needs aa-audio-bench")
        super().setUp()

    def locate(self, *options):
        subprocess.run([PROGRAM, "render", self.root, *options], check=True)
        done = subprocess.run([PROGRAM, "locate", self.root], check=True, capture_output=True, text=True)
        self.located = json.loads(done.stdout)

    def test_fourteen_ms_interruption_inside_last_slice(self):
        # Split the final guidance delivery five ms from its end. No later marker can expose this gap.
        end = self.sound("guidance")["to"]
        path = self.root / "played.csv"
        played = [list(map(int, row)) for row in judge.rows(path)]
        i = next(i for i, r in enumerate(played) if r[0] == 2 and r[3] == end - 48 * MS)
        role, frames, position, at, sink = played[i]
        played[i:i + 1] = [[role, frames - 80, position, at, sink], [role, 80, position + frames - 80, end + 9 * MS, sink]]
        path.write_text("".join(",".join(map(str, row)) + "\n" for row in played))
        self.locate()
        result = self.judge()["limits"]
        self.assertEqual(result["schedule_error"]["verdict"], "fail")
        self.assertEqual(result["drift"]["unexpected_silence_rows"]["guidance"], 14)
        self.assertEqual(result["accounting"]["verdict"], "pass")

    def test_offline_rebuild_leaves_saved_files_alone(self):
        self.locate()
        (self.root / "run.json").write_text(json.dumps({"run": self.run_}))
        path = self.root / "slices.csv"
        expected = self.judge()["limits"]
        path.write_text("obsolete")
        result = subprocess.run([sys.executable, "-B", bench.__file__, PROGRAM, "--judge", self.root],
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(json.loads(result.stdout)["limits"], expected)
        self.assertEqual(path.read_text(), "obsolete")

    def test_a_good_capture(self):
        self.locate()
        self.assertEqual(self.judge()["verdict"], "pass")

    def test_a_silent_right_channel(self):
        self.locate("mute")
        self.rejects("accounting")

    def test_a_kill_that_leaves_a_few_samples_of_each_role(self):
        end, played = self.sound("disconnect")["to"], (self.root / "played.csv").read_text()
        delivered = [[row[0], *map(int, row[1:])] for row in judge.rows(self.root / "packets.csv")]
        for more in (1, 2, 3, 5, 8, 13):
            # The sound of all three roles stops `more` 16 kHz frames into what was still undelivered.
            tail = []
            for role in judge.RATE:
                first = next(r for r in self.unheard(role) if r % judge.FRAMES[role] == 0)
                position = next(r[3] + first - r[5] for r in delivered if r[0] == "disconnect" and r[1] == role and r[5] == first)
                tail.append(f"{role},{more * judge.RATE[role] // 16000},{position},{end},1\n")
            before = [line for line in played.splitlines(True) if int(line.split(",")[3]) < end]
            after = [line for line in played.splitlines(True) if int(line.split(",")[3]) >= end]
            (self.root / "played.csv").write_text("".join(before + tail + after))
            self.locate()
            with self.subTest(frames=more):
                self.assertEqual(self.located["unexplained_samples"], 0)
                self.assertEqual(self.judge()["verdict"], "pass")

    def unheard(self, role):
        for row in judge.rows(self.good / "slices.csv"):
            if row[0] == "disconnect" and int(row[1]) == role and row[-1] == "0":
                yield int(row[3]) // (48000 // judge.RATE[role])

    def test_a_lost_delivery_before_a_disconnect(self):
        sound = self.sound("disconnect")
        gone = []
        self.edit("played", lambda r: gone.append(r) if not gone and r[0] == 1 and r[3] > sound["from"] + 500 * MS else r)
        self.locate()
        self.rejects("accounting")


class Isolation(unittest.TestCase):
    def setUp(self):
        if not PROGRAM:
            self.skipTest("needs PipeWire")
        self.root = Path(tempfile.mkdtemp(prefix="aaj-"))
        self.addCleanup(shutil.rmtree, self.root)
        before = dict(os.environ)
        self.addCleanup(lambda: (os.environ.clear(), os.environ.update(before)))
        self.decoy = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--nopidfile", f"--address=unix:path={self.root}/decoy"])
        self.addCleanup(self.decoy.wait)
        self.addCleanup(self.decoy.kill)

    def session(self):
        root = self.root / "own"
        root.mkdir(mode=0o700)
        with open(self.root / "log", "w", encoding="utf-8") as log:
            session = bench.Session(root, log, 0)
        self.addCleanup(session.close)
        return session

    def test_inherited_variables_change_nothing(self):
        os.environ.update(AAB_USER_BUS="none", DBUS_SESSION_BUS_ADDRESS=f"unix:path={self.root}/decoy", PIPEWIRE_REMOTE="other")
        session = self.session()
        session.check_private()
        self.assertEqual(session.owner(os.environ["DBUS_SESSION_BUS_ADDRESS"].split("=", 1)[1]), session.bus.pid)
        self.assertFalse({"AAB_USER_BUS", "PIPEWIRE_REMOTE"} & set(os.environ))

    def test_another_bus_is_refused(self):
        session = self.session()
        os.environ["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={self.root}/decoy"
        with self.assertRaises(bench.Blocked):
            session.check_private()

    def test_another_bus_at_our_path_is_refused(self):
        session = self.session()
        (self.root / "own/bus").unlink()
        (self.root / "own/bus").symlink_to(self.root / "decoy")
        with self.assertRaises(bench.Blocked):
            session.check_private()


def memory(seconds):
    root = Path(tempfile.mkdtemp(prefix="aaj-"))
    try:
        run, _ = synthesize(root, seconds)
        subprocess.run([PROGRAM, "render", root], check=True)
        located = json.loads(subprocess.run([PROGRAM, "locate", root], check=True, capture_output=True, text=True).stdout)
        (root / "run.json").write_text(json.dumps([run, located]))
        # A new process, so that making the input does not count.
        code = ("import json,pathlib,resource,sys; sys.path.insert(0, sys.argv[2]); import judge; r=pathlib.Path(sys.argv[1]);"
                "v=judge.score(r, *json.loads((r/'run.json').read_text()));"
                "print(json.dumps({'verdict': v['verdict'], 'channel_samples': v['limits']['schedule_error']['checked'],"
                "'judge_peak_mb': resource.getrusage(resource.RUSAGE_SELF).ru_maxrss//1024}))")
        judged = json.loads(subprocess.run([sys.executable, "-B", "-c", code, root, Path(__file__).parent], check=True,
                                           capture_output=True, text=True).stdout)
        sizes = {f.name: f.stat().st_size // 2**20 for f in root.iterdir()}
        print(json.dumps({"seconds": seconds, **judged, "locate_peak_mb": located["peak_mb"], "files_mb": sizes}))
    finally:
        shutil.rmtree(root)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-") and Path(sys.argv[1]).is_file():
        PROGRAM = str(Path(sys.argv.pop(1)).resolve())
    if sys.argv[1:2] == ["--memory"]:
        memory(int(sys.argv[2]))
    else:
        unittest.main()
