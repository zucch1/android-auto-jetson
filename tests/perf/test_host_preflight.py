#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/perf/test_host_preflight.py
"""The soak host preflight: PipeWire real-time, package maintenance, apt timers (#154).

Every command is injected canned output (shaped like this host's), so nothing
here reads the real ps, systemctl or busctl.
"""
from __future__ import annotations

import json
import math
import subprocess
import sys
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/perf"))
import aa_host_preflight as hp  # noqa: E402

UID = "1000"
NOW = datetime(2026, 11, 18, 0, 45, 0, tzinfo=timezone.utc).timestamp()  # 00:45 UTC
BOOT = NOW - 5 * 86400  # the host's CLOCK_MONOTONIC zero, as an epoch
PS_RR = "CLS RTPRIO COMMAND\n TS      - pipewire\n TS      - module-rt\n RR     20 pw-data-loop\n"
PS_RR_PULSE = PS_RR.replace(" pipewire\n", " pipewire-pulse\n", 1)
PS_TS = PS_RR.replace(" RR     20", " TS      -")
PS_FF = PS_RR.replace(" RR     20", " FF     50")
PS_NO_LOOP = "CLS RTPRIO COMMAND\n TS      - pipewire\n TS      - module-rt\n"
IDLE = "    1 systemd\n  842 sshd\n 2716563 pipewire\n"
HEADER = "S   ID  QUANT   RATE    WAIT    BUSY   W/Q   B/Q  ERR FORMAT           NAME "
PK_IDLE = {"owner": True, "transactions": 0, "locked": False}
PK_GONE = {"owner": False}


def pw_row(status: str, node: int, err: int, name: str, fmt: str = "") -> str:
    row = f"{status}   {node:<3} {256:>6} {48000:>6}    ---     ---   ---   --- {err:>4} "
    return row + f"{fmt:<16} " + name


# pw-top -b -n 2 prints the table twice; the second one holds the measured rows.
PW_TOP = "\n".join([
    HEADER, pw_row("C", 29, 0, "Dummy-Driver"), pw_row("S", 30, 0, "Freewheel-Driver"),
    HEADER, pw_row("R", 46, 0, "alsa_output.platform-sound.analog-stereo", "S16LE 2 48000"),
    pw_row("R", 71, 3, "aa-wired-receiver", "S16LE 2 48000"), pw_row("R", 72, 0, "Dummy-Driver")]) + "\n"


def at(epoch: float) -> str:
    return datetime.fromtimestamp(epoch, timezone.utc).strftime("%a %Y-%m-%d %H:%M:%S UTC")


def span(seconds: float) -> str:
    """A systemd timespan as systemctl prints it ("4d 15min 15.5s")."""
    days, rest = divmod(seconds, 86400)
    minutes, secs = divmod(rest, 60)
    return " ".join(part for part in (f"{days:.0f}d" if days else "", f"{minutes:.0f}min" if minutes else "",
                                      f"{secs:g}s" if secs else "") if part) or "0"


def seq(value):
    """A fixture value that may change call by call: a list is consumed, its last item kept."""
    return value if isinstance(value, list) else [value]


class Host:
    """A canned host: argv -> Output, on a shared fake clock, with a call log."""

    def __init__(self, *, ps_pipewire=PS_RR, ps_pulse=PS_RR_PULSE, processes=IDLE, services="inactive\ninactive\n",
                 timers=(NOW + 3 * 3600, NOW + 3.5 * 3600), monotonic=(None, None), timer_text=None,
                 packagekit=PK_IDLE, pk_raw=None, pw_top=PW_TOP, pw_top_delay=0.0) -> None:
        self.ps = {"100": seq(ps_pipewire), "200": seq(ps_pulse)}
        self.processes, self.services, self.packagekit = seq(processes), seq(services), seq(packagekit)
        self.timers, self.monotonic, self.timer_text = list(timers), list(monotonic), timer_text
        self.pw_top, self.pw_top_delay, self.pk_raw = pw_top, pw_top_delay, dict(pk_raw or {})
        self.calls: list[tuple[str, float | None]] = []
        self.pids = {"pipewire": "100\n", "pipewire-pulse": "200\n"}
        self.state = {"now": NOW, "mono": NOW - BOOT, "slept": []}

    @staticmethod
    def take(values: list):
        return values.pop(0) if len(values) > 1 else values[0]

    def __call__(self, argv, timeout=None) -> hp.Output:
        line = " ".join(argv)
        self.calls.append((line, timeout))
        if line == "id -u":
            return hp.Output(0, UID + "\n")
        if line.startswith("pgrep -u 1000 -x "):
            pids = self.pids[argv[-1]]
            return hp.Output(0 if pids else 1, pids)
        if line.startswith("ps -L -o cls,rtprio,comm -p "):
            return hp.Output(0, self.take(self.ps[argv[-1]]))
        if line == "ps -e -o pid=,comm=":
            return hp.Output(0, self.take(self.processes))
        if line.startswith("systemctl is-active"):
            return hp.Output(3, self.take(self.services))
        if line.startswith("busctl"):
            return self.busctl(argv)
        if "NextElapseUSecRealtime" in line:
            index = 0 if argv[-1] == "apt-daily.timer" else 1
            if self.timer_text is not None:
                return hp.Output(0, self.timer_text)
            real, mono = self.timers[index], self.monotonic[index]
            return hp.Output(0, f"NextElapseUSecRealtime={'' if real is None else at(real)}\n"
                                f"NextElapseUSecMonotonic={'0' if mono is None else span(mono)}\n")
        if argv[0] == "python3":  # the host clock
            return hp.Output(0, f"{self.state['mono']} {self.state['now']}\n")
        if "pw-top" in line:
            self.advance(self.pw_top_delay)
            return hp.Output(0, self.pw_top)
        raise AssertionError(f"unexpected command {line!r}")

    def busctl(self, argv) -> hp.Output:
        pk = self.take(self.packagekit)
        if pk is None:
            return hp.Output(1, "")
        assert argv[:3] == ["busctl", "--system", "--auto-start=no"], argv
        method = argv[-1] if argv[-2] != "s" else argv[-3]
        if method in self.pk_raw:
            return hp.Output(0, self.take(seq(self.pk_raw[method])))
        if method == "NameHasOwner":
            return hp.Output(0, f"b {'true' if pk['owner'] else 'false'}\n")
        if method == "GetNameOwner":
            return hp.Output(0, 's ":1.87376"\n') if pk["owner"] else hp.Output(1, "")
        assert argv[4] == ":1.87376", f"PackageKit addressed by its activatable name: {argv}"
        if method == "GetTransactionList":
            paths = " ".join(f'"/{n}_abc"' for n in range(pk["transactions"]))
            return hp.Output(0, f"ao {pk['transactions']} {paths}".rstrip() + "\n")
        if method == "Locked":
            assert argv[6:9] == ["org.freedesktop.DBus.Properties", "Get", "ss"], argv
            return hp.Output(0, f"v b {'true' if pk['locked'] else 'false'}\n")
        raise AssertionError(argv)

    def advance(self, seconds: float, wall: float | None = None) -> None:
        self.state["mono"] += seconds
        self.state["now"] += seconds if wall is None else wall

    def sleep(self, seconds: float) -> bool:
        self.state["slept"].append(seconds)
        self.advance(seconds)
        return True


def check(run, stage_s: int = 1800, sleep=None, host: Host | None = None, **kwargs) -> dict:
    """The preflight over ``run`` on ``host``'s fake clock (``run`` itself when it is a Host)."""
    host = host or run
    record = hp.preflight(run, stage_s, now=lambda: host.state["now"],
                          monotonic=lambda: host.state["mono"], sleep=sleep or host.sleep, **kwargs)
    json.dumps(record, allow_nan=False)  # every record is strict JSON
    return record


def wrap(host: Host, override):
    """A runner: ``override(argv)`` when it returns an Output, else the canned host."""
    def run(argv, timeout=None):
        out = override(argv)
        return out if out is not None else host(argv, timeout)
    return run


def raises(call, error=ValueError) -> bool:
    try:
        call()
    except error:
        return True
    return False


# ---- PipeWire scheduling ------------------------------------------------------
def test_realtime_pipewire_passes_and_is_recorded() -> None:
    for ps, cls in ((PS_RR, "RR"), (PS_FF, "FF")):  # RR and FF are both real-time
        record = check(Host(ps_pipewire=ps))
        assert record["verdict"] == "OK" and record["reasons"] == [], record["reasons"]
        scheduling = record["pipewire_scheduling"]
        assert [(p["process"], p["pid"]) for p in scheduling["processes"]] == \
            [("pipewire", 100), ("pipewire-pulse", 200)]
        assert scheduling["processes"][0]["data_loops"][0]["cls"] == cls
        assert record["schema"] == "aa-host-preflight/2" and record["uid"] == UID


def test_a_non_realtime_data_loop_blocks_the_stage() -> None:
    for host, who in ((Host(ps_pulse=PS_TS), "pipewire-pulse[200]"), (Host(ps_pipewire=PS_TS), "pipewire[100]")):
        record = check(host)
        assert record["verdict"] == "BLOCKED"
        assert any(r.startswith(f"host_audio:{who}:pw-data-loop_not_realtime (cls=TS") for r in record["reasons"]), \
            record["reasons"]
        assert record["pipewire_scheduling"]["ok"] is False


def test_a_missing_process_or_data_loop_thread_blocks_the_stage() -> None:
    assert any(":no_pw-data-loop_thread" in r for r in check(Host(ps_pulse=PS_NO_LOOP))["reasons"])
    host = Host()
    host.pids["pipewire-pulse"] = ""
    record = check(host)
    assert record["verdict"] == "BLOCKED" and "host_audio:pipewire-pulse:not_running" in record["reasons"]


def test_scheduling_is_read_after_the_maintenance_wait() -> None:
    # pipewire-pulse loses RT during the wait, then the host goes package-idle:
    # the launch decision sees the fresh TS row (the review of #157).
    busy = IDLE + "  4242 dpkg\n"
    host = Host(processes=[busy, IDLE], ps_pulse=PS_TS)
    record = check(host, maintenance_wait_s=600)
    assert host.state["slept"] == [10.0] and record["verdict"] == "BLOCKED", record["reasons"]
    assert any("pipewire-pulse[200]:pw-data-loop_not_realtime" in r for r in record["reasons"])
    order = [line.split()[0] + (" " + line.split()[1] if line.startswith("ps") else "") for line, _ in host.calls]
    polls = [i for i, c in enumerate(order) if c == "ps -e"]
    assert polls[0] < polls[1] < order.index("ps -L") < polls[-1], order  # the wait, RT, the final read


# ---- package maintenance --------------------------------------------------------
def test_apt_or_a_maintenance_service_or_packagekit_work_waits_then_blocks() -> None:
    for kwargs, needle in (
            ({"processes": IDLE + "  4242 dpkg\n"}, "host_maintenance:dpkg_running (pid 4242)"),
            ({"processes": IDLE + "  4243 apt-get\n"}, "host_maintenance:apt-get_running"),
            ({"processes": IDLE + "  4244 unattended-upgr\n"}, "host_maintenance:unattended-upgr_running"),
            ({"services": "active\ninactive\n"}, "host_maintenance:apt-daily.service_active"),
            ({"services": "inactive\nactivating\n"}, "host_maintenance:apt-daily-upgrade.service_activating"),
            ({"packagekit": {**PK_IDLE, "transactions": 1}}, "host_maintenance:packagekit_transactions (1)"),
            ({"packagekit": {**PK_IDLE, "locked": True}}, "host_maintenance:packagekit_locked")):
        host = Host(**kwargs)
        record = check(host, maintenance_wait_s=60)
        # It waited the whole bound (polling, never longer) and is still busy: BLOCKED.
        assert record["verdict"] == "BLOCKED" and any(needle in r for r in record["reasons"]), record["reasons"]
        assert sum(host.state["slept"]) == 60 and max(host.state["slept"]) <= hp.POLL_S, host.state["slept"]
        assert record["package_maintenance"]["waited_s"] == 60


def test_an_idle_resident_packagekitd_does_not_block() -> None:
    # The daemon exists (no idle shutdown) but has no transaction and no lock.
    host = Host(processes=IDLE + "  3036517 packagekitd\n", packagekit=PK_IDLE)
    record = check(host, maintenance_wait_s=600)
    assert record["verdict"] == "OK" and host.state["slept"] == [], record["reasons"]
    assert record["package_maintenance"]["packagekit"] == {
        "ok": True, "unverifiable": False, "reasons": [], "daemon": True, "transactions": 0, "locked": False}
    # No daemon on the bus: idle, and only NameHasOwner was asked (nothing activated).
    host = Host(packagekit=PK_GONE)
    assert check(host)["verdict"] == "OK"
    assert [c for c, _ in host.calls if c.startswith("busctl")] == 2 * [
        "busctl --system --auto-start=no call org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus NameHasOwner s "
        "org.freedesktop.PackageKit"]
    # It exits on idle between NameHasOwner and GetNameOwner: idle too.
    host = Host(packagekit=[PK_IDLE, PK_GONE])
    assert check(host)["verdict"] == "OK"


def test_unreadable_packagekit_state_blocks_without_waiting() -> None:
    host = Host(packagekit=None)
    record = check(host, maintenance_wait_s=600)
    assert record["verdict"] == "BLOCKED" and host.state["slept"] == []
    assert "host_maintenance:packagekit:unverifiable (busctl failed)" in record["reasons"]


def test_maintenance_that_finishes_inside_the_wait_lets_the_stage_run() -> None:
    host = Host(processes=[IDLE + "  4242 dpkg\n", IDLE + "  4242 dpkg\n", IDLE])  # busy twice, then idle
    record = check(host, maintenance_wait_s=600)
    assert record["verdict"] == "OK" and host.state["slept"] == [10.0, 10.0], (record["reasons"], host.state)
    assert record["package_maintenance"]["waited_s"] == 20.0


def test_the_wait_is_bounded_on_the_monotonic_clock() -> None:
    # The wall clock steps back 30 s on every poll: the bound still ends the wait.
    host = Host(processes=IDLE + "  4242 dpkg\n")

    def sleep(seconds: float) -> bool:
        host.state["slept"].append(seconds)
        host.advance(seconds, wall=-30.0)
        return len(host.state["slept"]) < 100  # a stop that should never be needed
    record = check(host, sleep=sleep, maintenance_wait_s=20)
    assert record["verdict"] == "BLOCKED" and sum(host.state["slept"]) == 20, host.state["slept"]
    assert "host_maintenance:wait_interrupted" not in record["reasons"]
    # A poll's commands get the time left as their whole budget (here 5 s, never
    # the default), and once the bound is spent no probe runs that could admit the
    # stage late.
    host = Host(processes=IDLE + "  4242 dpkg\n")
    check(host, maintenance_wait_s=15)
    probes = [t for c, t in host.calls if c == "ps -e -o pid=,comm="]
    assert probes == [15.0, 5.0, 0.0], probes  # one envelope: the final read gets what is left (none)


def test_a_poll_that_ends_after_the_deadline_is_rejected() -> None:
    # The review's replay: a 15 s limit, the poll starts at 10 s and each of its
    # commands takes 4 s; it sees idle, but only at 30+ s: BLOCKED, not admitted.
    host = Host(processes=[IDLE + "  4242 dpkg\n", IDLE])
    budgets = []

    def run(argv, timeout=None):
        if host.state["slept"] and (argv[0] in ("ps", "busctl") and "-L" not in argv
                                    or argv[:2] == ["systemctl", "is-active"]):
            budgets.append(timeout)
            host.advance(4.0)
        return host(argv, timeout)
    record = check(run, host=host, maintenance_wait_s=15)
    assert record["verdict"] == "BLOCKED" and "host_maintenance:wait_limit_exceeded" in record["reasons"], \
        record["reasons"]
    assert record["package_maintenance"]["processes"] == [] and record["package_maintenance"]["ok"] is False
    assert budgets[:3] == [5.0, 1.0, -3.0], budgets  # one shared deadline: each command gets what is left


def test_a_first_observation_past_the_deadline_is_rejected() -> None:
    # A 15 s limit and a first observation that takes 16 s (idle): not admitted.
    host = Host()

    def slow(argv, timeout=None):
        if argv[:2] == ["systemctl", "is-active"] and not host.state.get("observed"):
            host.state["observed"] = True
            host.advance(16.0)
        return host(argv, timeout)
    record = check(slow, host=host, maintenance_wait_s=15)
    assert record["verdict"] == "BLOCKED" and "host_maintenance:wait_limit_exceeded" in record["reasons"], \
        record["reasons"]
    # The zero-wait mode is one observation with its own bounds: the same 16 s is fine.
    host = Host()
    assert check(slow, host=host, maintenance_wait_s=0)["verdict"] == "OK"


def test_the_timers_are_judged_again_after_the_final_package_check() -> None:
    # The review's regression: 1800 s stage, margin 0, a timer due in 1801 s and a
    # final package check that takes 10 s: inside the window at launch, so BLOCKED.
    host = Host(timers=(NOW + 1801, NOW + 5 * 3600))
    counted = {"is-active": 0}

    def run(argv, timeout=None):
        if argv[:2] == ["systemctl", "is-active"]:
            counted["is-active"] += 1
            if counted["is-active"] == 2:  # the final package check
                host.advance(10.0)
        return host(argv, timeout)
    record = check(run, host=host, margin_s=0)
    assert record["apt_timers"]["ok"] and not record["apt_timers_final"]["ok"], record["reasons"]
    assert record["verdict"] == "BLOCKED" and any(
        r.startswith("host_maintenance:apt-daily.timer_inside_stage_window") for r in record["reasons"])
    calls = [c for c, _ in host.calls]


def test_maintenance_that_starts_during_the_other_checks_blocks() -> None:
    # Idle at the first look; apt-daily.service is active by the final read.
    host = Host(services=["inactive\ninactive\n", "active\ninactive\n"])
    record = check(host)
    assert record["verdict"] == "BLOCKED", record["reasons"]
    assert "host_maintenance:apt-daily.service_active (at the final check)" in record["reasons"]
    assert record["package_maintenance"]["ok"] and not record["package_maintenance_final"]["ok"]
    calls = [c for c, _ in host.calls]
    final = max(i for i, c in enumerate(calls) if c.startswith("systemctl is-active"))
    timer_reads = [i for i, c in enumerate(calls) if "NextElapseUSec" in c]
    assert timer_reads[0] < final < timer_reads[-1], "timers, the final package read, timers again"


def test_malformed_packagekit_replies_fail_closed_and_never_name_the_activatable_service() -> None:
    for raw in ({"GetNameOwner": 's "org.freedesktop.PackageKit"\n'},
                {"GetNameOwner": 's ":1.87376" extra\n'},
                {"GetNameOwner": 's ":abc"\n'},
                {"NameHasOwner": "b unknown\n"},
                {"NameHasOwner": "b true false\n"},
                {"GetTransactionList": 'ao 2 "/1_abc"\n'},
                {"Locked": "b false\n"}):  # a Properties.Get reply is a variant: "v b false"
        host = Host(pk_raw=raw)
        record = check(host, maintenance_wait_s=600)
        assert record["verdict"] == "BLOCKED" and host.state["slept"] == [], (raw, record["reasons"])
        assert "host_maintenance:packagekit:unverifiable (busctl failed)" in record["reasons"], raw
        for line, _ in host.calls:
            if line.startswith("busctl") and "org.freedesktop.DBus " not in line + " ":
                assert line.split()[4] == ":1.87376", line


def test_zero_wait_blocks_at_once_and_a_stop_ends_the_wait() -> None:
    busy = IDLE + "  4242 dpkg\n"
    host = Host(processes=busy)
    assert check(host, maintenance_wait_s=0)["verdict"] == "BLOCKED" and host.state["slept"] == []
    record = check(Host(processes=busy), sleep=lambda s: False, maintenance_wait_s=600)
    assert "host_maintenance:wait_interrupted" in record["reasons"]


def test_non_finite_or_negative_durations_are_rejected() -> None:
    for value in (math.inf, math.nan, -1.0):
        assert raises(lambda: check(Host(), maintenance_wait_s=value)), value
        assert raises(lambda: check(Host(), margin_s=value)), value
    assert hp.finite_seconds(0, "x") == 0.0


def test_an_unreadable_maintenance_state_blocks_without_waiting() -> None:
    host = Host()
    run = wrap(host, lambda argv: hp.Output(None) if argv[:3] == ["ps", "-e", "-o"] else None)
    record = hp.preflight(run, 1800, now=lambda: NOW, monotonic=lambda: host.state["mono"],
                          sleep=host.sleep, maintenance_wait_s=600)
    assert record["verdict"] == "BLOCKED" and host.state["slept"] == []
    assert any("host_maintenance:unverifiable" in r for r in record["reasons"])


# ---- apt timers ------------------------------------------------------------------
def test_a_timer_inside_the_stage_window_refuses_the_stage() -> None:
    # 1800 s stage + 900 s margin from 00:45 ends 01:30; apt-daily elapses 01:00.
    for timers, unit in (((NOW + 900, NOW + 5 * 3600), "apt-daily.timer"),
                         ((NOW + 5 * 3600, NOW + 2400), "apt-daily-upgrade.timer"),
                         ((NOW - 60, NOW + 5 * 3600), "apt-daily.timer")):  # overdue counts as inside
        record = check(Host(timers=timers))
        assert record["verdict"] == "BLOCKED", timers
        assert any(f"host_maintenance:{unit}_inside_stage_window" in r and "start after" in r
                   for r in record["reasons"]), record["reasons"]
        assert [t["unit"] for t in record["apt_timers"]["timers"] if t.get("inside_window")] == [unit]


def test_a_timer_outside_the_window_passes() -> None:
    # The same stage, timers at 03:45 / 04:15 (outside), and one second past the window's end.
    record = check(Host(timers=(NOW + 3 * 3600, NOW + 3.5 * 3600)))
    assert record["verdict"] == "OK", record["reasons"]
    assert [t["next_elapse_epoch"] for t in record["apt_timers"]["timers"]] == [NOW + 10800, NOW + 12600]
    edge = 1800 + 900
    assert check(Host(timers=(NOW + edge + 1, NOW + edge + 1)))["verdict"] == "OK"
    assert check(Host(timers=(NOW + edge, NOW + edge + 1)))["verdict"] == "BLOCKED"  # the boundary is inside
    # A 7200 s stage reaches further (to 03:00 with the margin): a timer at 02:30 is inside it.
    assert check(Host(timers=(NOW + 6300, NOW + 3 * 3600)), 7200)["verdict"] == "BLOCKED"
    assert check(Host(timers=(NOW + 3 * 3600, NOW + 3.5 * 3600)), 7200)["verdict"] == "OK"


def test_the_timer_window_starts_after_the_other_reads() -> None:
    # A timer one second past the window measured at the preflight's start: a 3 s
    # counter read moves the launch, so it is inside the window that counts.
    edge = NOW + 1800 + 900 + 1
    assert check(Host(timers=(edge, edge)))["verdict"] == "OK"
    record = check(Host(timers=(edge, edge), pw_top_delay=3.0))
    assert record["verdict"] == "BLOCKED" and record["apt_timers"]["checked_epoch"] == NOW + 3, record["reasons"]


def test_a_monotonic_timer_trigger_counts() -> None:
    # OnUnitActiveSec= / OnBootSec=: no calendar elapse, a monotonic one 20 min from now.
    host_mono = NOW - BOOT
    record = check(Host(timers=(None, None), monotonic=(host_mono + 1200, None)))
    assert record["verdict"] == "BLOCKED", record["reasons"]
    item = record["apt_timers"]["timers"][0]
    assert item["next_elapse_epoch"] == NOW + 1200 and item["monotonic"]["state"] == "time"
    # The earlier of the two triggers wins.
    record = check(Host(timers=(NOW + 5 * 3600, None), monotonic=(host_mono + 600, None)))
    assert record["apt_timers"]["timers"][0]["next_elapse_epoch"] == NOW + 600
    # A monotonic elapse past the window passes.
    assert check(Host(timers=(None, None), monotonic=(host_mono + 4 * 3600, None)))["verdict"] == "OK"
    assert hp.parse_monotonic("4d 15min 15.660736s") == ("time", 4 * 86400 + 15 * 60 + 15.660736)
    assert hp.parse_monotonic("0") == ("none", None) and hp.parse_monotonic("2 fortnights")[0] == "unparsable"


def test_an_oversized_monotonic_value_blocks_and_the_record_stays_strict_json() -> None:
    for value in ("1" + "0" * 400 + "s", "99999999999y", "1" * 13 + "s"):
        assert hp.parse_monotonic(value)[0] == "unparsable", value
        text = f"NextElapseUSecRealtime=\nNextElapseUSecMonotonic={value}\n"
        record = check(Host(timer_text=text))  # check() also asserts json.dumps(allow_nan=False)
        assert record["verdict"] == "BLOCKED" and \
            "host_maintenance:apt-daily.timer:next_elapse_monotonic_unparsable" in record["reasons"]
    assert hp.parse_monotonic("36500d")[0] == "time"  # a century is still a value


def test_timer_elapse_parsing_and_failure_modes() -> None:
    assert hp.parse_realtime("Wed 2026-11-18 09:00:00 UTC") == \
        ("time", datetime(2026, 11, 18, 9, tzinfo=timezone.utc).timestamp())
    assert hp.parse_realtime("") == ("none", None) and hp.parse_realtime("n/a")[0] == "none"
    assert hp.parse_realtime("Wed 2026-11-18 04:00:00 EST")[0] == "unparsable"
    assert hp.parse_realtime("Mon 2026-02-30 04:00:00 UTC")[0] == "unparsable"  # no such date
    assert check(Host(timers=(None, None)))["verdict"] == "OK"  # no next elapse: it cannot fire
    for text, needle in (
            ("NextElapseUSecRealtime=soon\nNextElapseUSecMonotonic=0\n", "next_elapse_realtime_unparsable"),
            ("NextElapseUSecRealtime=Mon 2026-02-30 04:00:00 UTC\nNextElapseUSecMonotonic=0\n",
             "next_elapse_realtime_unparsable"),
            ("", "next_elapse_realtime_missing"),  # exit 0, empty stdout
            ("unexpected=\n", "next_elapse_realtime_missing"),
            ("NextElapseUSecRealtime=\n", "next_elapse_monotonic_missing")):
        record = check(Host(timer_text=text))
        assert record["verdict"] == "BLOCKED" and f"host_maintenance:apt-daily.timer:{needle}" in \
            record["reasons"], (text, record["reasons"])


def test_an_unreadable_host_clock_or_timer_query_blocks() -> None:
    host = Host()
    record = check(wrap(host, lambda argv: hp.Output(1, "") if argv[0] == "python3" else None), host=host)
    assert record["verdict"] == "BLOCKED" and "host_maintenance:host_clock_unreadable" in record["reasons"]
    record = check(wrap(host, lambda argv: hp.Output(None) if "NextElapseUSecRealtime" in argv else None), host=host)
    assert "host_maintenance:apt-daily.timer:next_elapse_realtime_unverifiable" in record["reasons"]


# ---- transport ------------------------------------------------------------------------
def test_the_ssh_runner_uses_the_launchers_transport_and_bounds() -> None:
    seen = []

    def local(argv, timeout=None):
        seen.append((argv, timeout))
        return hp.Output(0, "1000\n")
    run = hp.ssh_runner("localhost", local)
    assert hp.soak_uid(run) == (UID, None)
    argv, timeout = seen[0]
    launcher = (ROOT / "tools/perf/aa-projection-perf.sh").read_text()
    assert "SSH_OPTS=(" + " ".join(hp.SSH_OPTS) + ")" in launcher, "keep the launcher's ssh options"
    assert argv == ["ssh", *hp.SSH_OPTS, "localhost", "id -u"] and timeout == hp.COMMAND_TIMEOUT_S + 10
    run(["pw-top"], timeout=hp.PW_TOP_TIMEOUT_S)
    assert seen[-1][1] == hp.PW_TOP_TIMEOUT_S  # a given budget is the whole one, connection included


def test_an_ssh_failure_is_reported_as_one() -> None:
    for out, reason in (
            (hp.Output(255, "", "Host key verification failed.\n"),
             "host_transport:ssh_failed (Host key verification failed.)"),
            (hp.Output(255, "", "zucchi@127.0.0.1: Permission denied (publickey).\n"),
             "host_transport:ssh_failed (zucchi@127.0.0.1: Permission denied (publickey).)"),
            (hp.Output(None), "host_transport:unreachable (no answer within the bound)"),
            (hp.Output(1, "", "id: oops\n"), "host_audio:unverifiable (id -u failed)")):
        record = check(lambda argv, timeout=None, out=out: out, host=Host())
        assert record["verdict"] == "BLOCKED" and record["reasons"] == [reason], (out, record["reasons"])


def test_a_cancelled_command_is_killed_at_once() -> None:
    cancel = threading.Event()
    threading.Timer(0.3, cancel.set).start()
    began = time.monotonic()
    out = hp.cancellable_runner(cancel)(["sleep", "30"], timeout=60)
    assert out.rc is None and time.monotonic() - began < 2.0, out
    left = subprocess.run(["pgrep", "-f", "^sleep 30$", "-P", str(__import__("os").getpid())],
                          capture_output=True, text=True)
    assert left.stdout == "", left.stdout
    assert hp.local_runner(["true"], timeout=0).rc is None  # no budget left: nothing runs
    assert hp.local_runner(["sh", "-c", "echo hi; echo err >&2"]) == hp.Output(0, "hi\n", "err\n")


# ---- informational PipeWire ERR counters -------------------------------------------
def test_pw_top_err_counters_are_recorded_and_never_gate() -> None:
    record = check(Host(), receiver="/opt/aa/aa-wired-receiver")
    start = record["pipewire_err_counters"]["start"]
    assert record["verdict"] == "OK" and start["phase"] == "before_launch"
    assert [(r["name"], r["err"]) for r in start["receiver_streams"]] == [("aa-wired-receiver", 3)]
    assert [(r["name"], r["err"]) for r in start["sinks"]] == \
        [("alsa_output.platform-sound.analog-stereo", 0)]
    assert len(start["nodes"]) == 3, start["nodes"]  # the last table only
    # An unreadable pw-top is recorded and still does not block.
    host = Host()
    record = check(wrap(host, lambda argv: hp.Output(1, "") if "pw-top" in argv else None), host=host)
    assert record["verdict"] == "OK" and record["pipewire_err_counters"]["start"]["error"] == "pw-top failed"
    # Even a huge ERR count gates nothing.
    big = PW_TOP.replace("   3 S16LE", "9999 S16LE")
    assert check(Host(pw_top=big))["verdict"] == "OK"


def test_a_pipewire_restarted_during_the_counters_blocks() -> None:
    # Real-time was judged on pids 100/200; pw-top's connection restarted it as 300.
    host = Host()

    def run(argv, timeout=None):
        out = host(argv, timeout)
        if "pw-top" in argv:
            host.pids["pipewire"] = "300\n"
        return out
    record = check(run, host=host)
    assert record["verdict"] == "BLOCKED", record["reasons"]
    assert "host_audio:pipewire_changed_during_preflight" in record["reasons"]
    # And with no PipeWire before the preflight it stays BLOCKED, whatever follows.
    host = Host()
    host.pids["pipewire"] = ""
    record = check(host)
    assert record["verdict"] == "BLOCKED" and "host_audio:pipewire:not_running" in record["reasons"]


def test_a_later_ssh_failure_keeps_its_transport_label() -> None:
    host = Host()
    broken = hp.Output(255, "", "ssh: connect to host 127.0.0.1 port 22: Connection refused\n")
    record = check(wrap(host, lambda argv: broken if argv[:2] == ["systemctl", "is-active"] else None),
                   host=host)
    assert record["verdict"] == "BLOCKED"
    assert record["reasons"][0] == "host_transport:ssh_failed (ssh: connect to host 127.0.0.1 port 22: " \
        "Connection refused)", record["reasons"]
    # pw-top is informational: its ssh failure is labelled the same way but gates nothing.
    record = check(wrap(host, lambda argv: broken if "pw-top" in argv else None), host=host)
    assert record["verdict"] == "OK" and record["pipewire_err_counters"]["start"]["error"].startswith(
        "host_transport:ssh_failed"), record


def _alive(pid: int) -> bool:
    """A live (not zombie) process."""
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except (FileNotFoundError, ProcessLookupError, IndexError):
        # The process can exit between open() and read(); /proc then reports ESRCH.
        return False
    return state != "Z"


def _gone(pid: int, within: float = 2.0) -> bool:
    end = time.monotonic() + within
    while time.monotonic() < end:
        if not _alive(pid):
            return True
        time.sleep(0.05)
    return False


def test_cancelling_kills_helpers_and_never_waits_on_inherited_pipes() -> None:
    import os
    import signal
    import tempfile
    with tempfile.TemporaryDirectory(prefix="hp-cancel-") as directory:
        pids = Path(directory) / "pids"
        started: list[int] = []
        try:
            for detached in (False, True):
                # The shell records its own pid and its helper's; the helper is in
                # the command's group, or detached (setsid) still holding the pipes.
                helper = "setsid sleep 37.1" if detached else "sleep 37.1"
                script = f'{helper} & echo "$$ $!" > {pids}; sleep 37.1'
                cancel = threading.Event()
                threading.Timer(0.3, cancel.set).start()
                began = time.monotonic()
                out = hp.cancellable_runner(cancel)(["sh", "-c", script], timeout=60)
                elapsed = time.monotonic() - began
                shell, child = (int(pid) for pid in pids.read_text().split())
                started += [shell, child]
                assert out.rc is None and elapsed < 1.8, (detached, elapsed)
                assert _gone(shell), f"the command itself survived ({shell})"
                if not detached:
                    assert _gone(child), f"its in-group helper survived ({child})"
        finally:  # only what this test started
            for pid in started:
                if _alive(pid):
                    os.kill(pid, signal.SIGKILL)
    began = time.monotonic()
    assert hp.local_runner(["sh", "-c", "sleep 37.1 & echo"], timeout=0.5).rc is None
    assert time.monotonic() - began < 1.8


def test_the_whole_preflight_is_one_deadline() -> None:
    # A 15 s bound; a 16 s delay in any one phase, a probe at a time, BLOCKs at the end.
    phases = (("uid", lambda a: a == ["id", "-u"]),
              ("first package read", lambda a: a[:2] == ["ps", "-e"]),
              ("scheduling", lambda a: a[:2] == ["ps", "-L"]),
              ("counters", lambda a: "pw-top" in a),
              ("timers", lambda a: "NextElapseUSecRealtime" in a),
              ("final package read", lambda a: a[:2] == ["systemctl", "is-active"]),
              ("final timer clock", lambda a: a[0] == "python3"))
    for phase, matches in phases:
        host = Host()
        seen = {"n": 0}
        last = phase.startswith("final")

        def slow(argv, timeout=None, matches=matches, last=last):
            if matches(argv):
                seen["n"] += 1
                if seen["n"] == (2 if last else 1):
                    host.advance(16.0)
            return host(argv, timeout)
        record = check(slow, host=host, maintenance_wait_s=15)
        assert record["verdict"] == "BLOCKED", (phase, record["reasons"])
        assert any(r.startswith("host_preflight:preflight_deadline_exceeded (16.0 s > 15.0 s)")
                   for r in record["reasons"]), (phase, record["reasons"])
    assert check(Host(), maintenance_wait_s=15)["verdict"] == "OK"  # on time: admitted
    # A uid lookup that times out past the bound names the deadline too, with its transport detail.
    host = Host()

    def uid_timeout(argv, timeout=None):
        if argv == ["id", "-u"]:
            host.advance(16.0)
            return hp.Output(None)
        return host(argv, timeout)
    record = check(uid_timeout, host=host, maintenance_wait_s=15)
    assert record["verdict"] == "BLOCKED" and record["reasons"] == [
        "host_transport:unreachable (no answer within the bound)",
        "host_preflight:preflight_deadline_exceeded (16.0 s > 15.0 s)"], record["reasons"]


def test_the_counter_pid_guard_keeps_the_transport_label() -> None:
    host = Host()
    broken = hp.Output(255, "", "ssh: connect to host 127.0.0.1 port 22: Connection refused\n")
    calls = {"n": 0}

    def run(argv, timeout=None):
        if argv[:4] == ["pgrep", "-u", UID, "-x"] and argv[-1] == "pipewire":
            calls["n"] += 1
            if calls["n"] == 2:  # the counters' guard (after the scheduling pgrep)
                return broken
        return host(argv, timeout)
    record = check(run, host=host)
    assert record["pipewire_err_counters"]["start"]["skipped"] == \
        "host_transport:ssh_failed (ssh: connect to host 127.0.0.1 port 22: Connection refused)", record


def test_counters_never_start_pipewire() -> None:
    # No running pipewire: pw-top (which would socket-activate it) is never run.
    host = Host()
    host.pids["pipewire"] = ""
    record = check(host)
    assert record["pipewire_err_counters"]["start"]["skipped"] == "pipewire_not_running"
    assert not any("pw-top" in line for line, _ in host.calls), host.calls
    assert "host_audio:pipewire:not_running" in record["reasons"]
    calls = [line for line, _ in host.calls]
    guard = calls.index("pgrep -u 1000 -x pipewire")
    assert guard < min([i for i, c in enumerate(calls) if "pw-top" in c] or [len(calls)])


if __name__ == "__main__":
    tests = [value for name, value in list(globals().items()) if name.startswith("test_")]
    for test in tests:
        test()
    print(f"PASS {len(tests)} host preflight tests")
