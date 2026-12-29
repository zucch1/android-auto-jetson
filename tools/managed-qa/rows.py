# SPDX-License-Identifier: GPL-3.0-or-later
"""The managed live checks themselves, one function per row of #269, #455 and #496.

Acceptance comes from docs/resource-handoff.md §7. Each function drives the
bench and hands every observation to its Row; it never decides a row is good.
"""
import contextlib
import random
import re
import time

from bench import Blocked, Child, Failed, Screen, command, wait_for

QUIET = 8.0       # how long "nothing happens" is watched
SETTLE = 1.0      # frames and events already on their way when something is closed
MUSIC = 10.0      # the phone starts its music again a few seconds into a session
START = 60.0      # a phone session, or a new picture
WAIT = 30.0       # something the bench needs before it can go on
RELEASE_MS = 10000
MINUTE = 60       # shortened by the host tests
ATTEMPT = 25.0    # the receiver gives one wireless attempt 15 s, after the hotspot request
TAKES = 40        # releases of Bluetooth in row 535
RETRY = 5.0       # how often a phone with a hands-free link looks for Android Auto
PLUG = 8.0        # what a person gets to push the cable in during such an attempt
PROFILES = ("1280x720@30:h264", "800x480@30:h264")
FULL_HD = "1920x1080@60:h264"


# ---- shared steps -----------------------------------------------------------
def begin(bench, approved=True):
    """A fresh receiver with its consumer. The startup barrier is still up."""
    bench.start(bench.new_store(approved))
    return bench.grantor


def admit(bench):
    """Lowers the barrier and lends what this transport needs."""
    grantor = bench.grantor
    if bench.radio:
        wait_for(lambda: not {"wifi", "bluetooth"} & set(grantor.resources()["barrier.unproven"].split(",")), WAIT,
                 "the helper's proof that Wi-Fi and Bluetooth are free")
    grantor.must("resume")
    for resource in ("wifi", "bluetooth", "screen") if bench.radio else ("screen",):
        lend(bench, resource)


def lend(bench, resource):
    def granted():
        ok, reply, _ = bench.grantor.ask(f"grant {resource}")
        if not ok and "ipc_stale_state" not in reply:
            raise Blocked(f"grant {resource}: {reply}")
        return ok
    wait_for(granted, WAIT, f"the {resource} grant")


def the_phone(bench):
    """The id of the phone under test, waiting for it to be seen."""
    if bench.radio:
        if bench.phone is None:
            known = bench.grantor.must(f"lookup {bench.device['address']} {bench.adapter}")["phone_id"]
            bench.phone = known if known != "0" else bench.adopt()
        return bench.phone
    phones = wait_for(lambda: bench.grantor.attached("wired"), WAIT, "an approved phone on USB")
    if len(phones) != 1:
        raise Blocked(f"{len(phones)} approved phones on USB; leave only the test phone")
    return phones[0]


def start_session(bench, error=Blocked):
    """StartSession for the phone, up to an established phone session."""
    phone = the_phone(bench)
    if bench.radio:
        return start_wireless(bench, phone, error)
    before = bench.sessions_begun()
    bench.grantor.signals()
    bench.grantor.must(f"start wired {phone}", error)

    def up():
        bench.health()
        return bench.sessions_begun() > before and bench.workers()
    wait_for(up, START, "an established phone session", error)


def expired(bench, mark):
    """The phase in which the wireless attempt after `mark` ran out of time, or None."""
    events = bench.receiver.events("wireless_admission_expired", mark)
    return str(events[-1].get("phase")) if events else None


def hung_up(bench, mark):
    """The phone closed the connection before the session after `mark` was established."""
    return any("wireless link retired: transport_closed" in line for line in bench.receiver.lines[mark:])


def refusals(bench, mark=0):
    """Phones the helper turned away. It says so when a phone is welcome again, and when it stops."""
    return sum(int(found[1]) for line in bench.helper.lines[mark:]
               if (found := re.search(r"wireless_refused count=(\d+)", line)))


def start_wireless(bench, phone, error):
    """A managed StartSession is one 15 s attempt. Like infotainment, ask again when the phone was too slow or hung up.

    A hotspot that did not come up, or a Bluetooth link that was not there, is the answer to the
    check, not a slow phone.
    """
    for _ in range(3):
        bench.hands_free()
        before, mark = bench.sessions_begun(), len(bench.receiver.lines)
        bench.grantor.signals()
        bench.grantor.must(f"start wireless {phone}", error)

        def ended():
            bench.health()
            return (bench.sessions_begun() > before and "up" or expired(bench, mark) or
                    hung_up(bench, mark) and "phone_hung_up")
        phase = wait_for(ended, START, "an established phone session", error)
        if phase == "up":
            return
        if phase not in ("phone_handoff", "phone_hung_up"):
            raise error(f"the wireless attempt expired in {phase}")
        bench.notes.append(f"a wireless attempt ended in {phase}")
        wifi_back(bench, error)
    raise error(f"three wireless attempts ended without a session, the last in {phase}")


def wifi_back(bench, error=Blocked):
    """After a wireless session. An attempt that lost the hotspot also ends the grant."""
    def settled():
        state = bench.grantor.resources()["wifi.state"]
        return state in ("granted", "idle") and state
    if wait_for(settled, WAIT, "the ended session's Wi-Fi proof", error) == "idle":
        lend(bench, "wifi")


def show(bench, error=Blocked):
    """Starts the screen process if needed and waits for a fresh picture."""
    since = frames(bench) if bench.screen else 0
    if not bench.screen:
        bench.start_screen()
    picture(bench, error, since)


def picture(bench, error=Failed, since=0):
    """Waits for an open gate and more than `since` frames, then hands over the input token.

    `since` is what this screen process had decoded before the gate opened, read once
    nothing older can arrive: it keeps counting across a new video connection. One
    new frame is enough: a phone picture that stands still sends no more.
    """
    wait_for(lambda: bench.grantor.resources()["screen.gate"] == "open", START, "an open screen gate", error)

    def fresh():
        bench.health()
        now = bench.screen.status()
        return (not now["awaiting_idr"] and now["render_ok"] and now["state"] == "projecting" and
                now["frames_presented"] > since and now["frames_painted"] > 0)
    wait_for(fresh, START, "fresh frames on the screen", error, 0.2)
    bench.grantor.must("send-input-token")
    time.sleep(0.2)


def frames(bench):
    return bench.screen.status()["frames_presented"]


def moving(bench, seconds=2.0):
    """Whether the phone is sending new frames right now."""
    first, end = frames(bench), time.monotonic() + seconds
    while time.monotonic() < end:
        if frames(bench) > first:
            return True
        time.sleep(0.05)
    return False


def touch(bench):
    bench.screen.write("touch down 200 200")
    bench.screen.write("touch up 200 200")
    bench.screen.status()


def confirm_retired(bench):
    """infotainmentd's answer once the old screen process holds nothing any more."""
    fields = bench.grantor.resources()
    if fields["screen.retiring_attachment"] != "0":
        bench.grantor.must(f"confirm-screen-retired {fields['screen.grant']} {fields['screen.retiring_attachment']}",
                           Failed)
        return True
    return False


def retire_screen(bench):
    """Ends the screen process and confirms it once the receiver has noticed."""
    bench.kill_screen()

    def noticed():
        fields = bench.grantor.resources()
        return fields["screen.retiring_attachment"] != "0" or fields["screen.attachment"] == "0"
    wait_for(noticed, 10, "the end of the screen process at the receiver", Failed)
    confirm_retired(bench)


def release_all(bench):
    """ReleaseAll, proven released before its deadline. Returns (barrier, seconds)."""
    began = time.monotonic()
    barrier = bench.grantor.must(f"release-all {RELEASE_MS} sleep", Failed)["barrier"]
    bench.kill_screen()

    def released():
        bench.health()
        confirm_retired(bench)
        fields = bench.grantor.resources()
        if fields["barrier"] != barrier:
            raise Failed("the barrier changed while releasing")
        return in_time(fields["barrier.outcome"], began, fields["barrier.unproven"])
    wait_for(released, RELEASE_MS / 1000 + 5, "proof that everything is released", Failed)
    return barrier, time.monotonic() - began


def in_time(state, began, what=""):
    """Whether the release is proven. A proof after the deadline is a failure, not a late success."""
    took = time.monotonic() - began
    if state == "unproven" or took > RELEASE_MS / 1000:
        raise Failed(f"not proven released within {RELEASE_MS / 1000:g} s: {state} {what}".rstrip())
    return state == "released"


def quiet(bench, mark, names, seconds=None):
    """Watches that none of `names` is logged after `mark` and no session worker runs."""
    end = time.monotonic() + (QUIET if seconds is None else seconds)
    while time.monotonic() < end:
        bench.health()
        for name in names:
            if bench.receiver.events(name, mark):
                raise Failed(f"the receiver logged {name}")
        if bench.workers():
            raise Failed("a phone session worker is running")
        time.sleep(0.1)


SESSION = ("connecting", "active", "wireless_admission")


# ---- row 2 --------------------------------------------------------------------
def row2(row, bench):
    shipped = ("aa-wireless-receiver", "aa-wired-receiver", "aa-dummy-display", "aa-system-helper")
    programs = [path for name in shipped for path in
                (bench.build / name, f"/usr/bin/{name}", f"/usr/libexec/{name}") if command("test", "-x", path).returncode == 0]
    if len({str(path).rsplit("/", 1)[1] for path in programs}) != len(shipped):
        row.blocked("refuse", "not all four shipped programs are here")
    else:
        flags = ("--test-managed-mode", "--test-managed-usb=0", "--test-managed-radio=0")
        wrong = [f"{path} {flag}" for path in programs for flag in flags
                 if command(path, flag, timeout=10).returncode != 2]
        row.expect("refuse", not wrong, "; ".join(wrong) or f"{len(programs)} programs, status 2 each time")
    row.blocked("switch", "needs a provisioned managed test installation with infotainment's retire-infotainment "
                          "(docs/installation-modes.md), a reboot and the owner's go-ahead")
    stopped = None
    try:
        standalone(row, bench)
    except (Blocked, Failed) as why:
        stopped = why
    proofs(row, bench)  # most telling right after a real session
    if stopped:
        raise stopped


def proofs(row, bench):
    """What the two proof programs see with every Android Auto program stopped. No switch is running."""
    bench.stop_programs()
    early = [role for role in ("helper", "receiver")
             if (done := bench.proof("0" * 64, "managed", role)).returncode != 1 or done.stdout or
             "no mode switch is in progress" not in done.stderr]
    row.expect("proof_refused", not early, "; ".join(early) or "both refuse, because no switch is in progress")
    for role in ("helper", "receiver"):
        done = bench.proof("--check", role, root=("sudo", "-n"))
        found = done.stdout.splitlines()
        if done.returncode == 0 and found:
            lost = [line for line in found if "; unknown: " in line]
            row.passed("proof_" + role, "; ".join([f"{len(found)} claims clear", *lost]))
        else:
            # What is left can also be somebody else's: nothing here says the product is wrong.
            row.blocked("proof_" + role, "; ".join(line for line in found if ": not clear: " in line) or
                        "retire.py gave no answer; does sudo need a password?")


def standalone(row, bench):
    if bench.radio:
        return row.blocked("standalone", "run this row over USB")
    if not bench.options.usb_port:
        return row.blocked("standalone", "needs --usb-port")
    # The shipped programs take the installation lock shared, so the bench gives it up.
    bench.stop_programs()
    if not bench.plugged():
        return row.blocked("standalone", f"no USB device on port {bench.options.usb_port}")
    store = bench.new_store()
    # Named as in an installation, so that retire-receiver would see one that is left open.
    home = bench.dir / "android-auto-receiver"
    home.mkdir(mode=0o700, exist_ok=True)
    sockets = ("--video-socket", home / "video.sock", "--input-socket", home / "input.sock")
    bench.drop_lease()
    children = []
    try:
        receiver = Child("aa-wired-receiver", [bench.build / "aa-wired-receiver", "--port", bench.options.usb_port,
                                               "--store", store / "approved-phones.json", *sockets],
                         bench.raw / "standalone-receiver.log", bench.env)
        children.append(receiver)
        time.sleep(1)
        screen = Screen("aa-dummy-display", [bench.build / "aa-dummy-display", "--test-only-autostart",
                                             "--test-only-control-stdin", "--video-path=software", *sockets],
                        bench.raw / "standalone-display.log", bench.env)
        children.insert(0, screen)
        with row.judging("standalone"):
            try:
                receiver.find(lambda line: '"event":"active"' in line, 0, START, "standalone phone session")
                wait_for(lambda: screen.status()["frames_painted"] > 5, START, "a standalone picture", Failed, 0.2)
            except Blocked as why:  # the phone was there: a program that ends or never projects is wrong
                raise Failed(str(why)) from None
        row.passed("standalone", "the shipped wired receiver and display project")
    finally:
        for child in children:
            child.stop()
        bench.take_lease()
    record = store / "last-run-wired"
    text = record.read_text() if record.exists() else ""
    row.expect("run_record", "\nstate closed\n" in text, " ".join(text.split()) or "the receiver wrote none")


# ---- row 4 --------------------------------------------------------------------
def row4(row, bench):
    grantor = begin(bench)
    admit(bench)
    if bench.radio:
        with bluetooth_off(bench):
            row4_radio(row, bench)
        return
    if bench.options.usb_port:
        try:
            bench.unplug()
        except Blocked as why:
            row.note(f"the cable stayed in: {why}")
    mark = len(bench.receiver.lines)
    if bench.options.usb_port and not bench.plugged():
        bench.plug()
        row.note("the phone was plugged in while the receiver watched")
    # The phone must be seen, or "nothing started" would mean nothing.
    wired = wait_for(lambda: grantor.attached("wired"), WAIT, "the approved phone in ListAttachedPhones")
    with row.judging("no_start"):
        quiet(bench, mark, SESSION)
        still_there(bench, wired)
    row.passed("no_start", f"attached for {QUIET:g} s, no session")
    named_start(row, bench, wired)


def still_there(bench, wired):
    if bench.grantor.attached("wired") != wired:
        raise Blocked("the phone left USB during the watch")


def named_start(row, bench, wired):
    mark = len(bench.receiver.lines)
    bench.grantor.must(f"start wired {wired[0]}", Failed)
    with row.judging("named_start"):
        wait_for(lambda: bench.receiver.events("active", mark), START, "the session StartSession asked for", Failed)
    row.passed("named_start", "StartSession for the same phone projects")


@contextlib.contextmanager
def bluetooth_off(bench):
    """The phone out of reach: no cable, no Bluetooth. Whatever happens, the person hears when to undo it."""
    the_phone(bench)  # adopted while it is still in reach
    if bench.plugged():
        bench.unplug()
    after = "Switch the phone's Bluetooth back on, and unplug its cable"
    bench.person("Switch the phone's Bluetooth off")
    try:
        yield
    except (Blocked, Failed):
        with contextlib.suppress(Blocked):
            bench.person(after)
        raise
    except BaseException:
        bench.tell(after)  # stopping: do not wait for an answer
        raise
    bench.person(after)


def row4_radio(row, bench):
    """Plugs the phone in while a wireless attempt, which lasts 15 s, waits for it."""
    grantor, phone = bench.grantor, the_phone(bench)
    for _ in range(3):
        if not bench.options.plug:
            bench.person(f"Hold the cable at the phone. Press Enter, wait for NOW, then plug it in within {PLUG:g} s")
        mark = len(bench.receiver.lines)
        grantor.must(f"start wireless {phone}")
        bench.receiver.find(lambda line: '"event":"wireless_admission"' in line, mark, WAIT, "wireless attempt")
        plugged_at = len(bench.receiver.lines)
        if bench.options.plug:
            bench.plug()
        else:
            bench.tell("NOW: plug the cable in")
        with contextlib.suppress(Blocked):
            wait_for(bench.plugged, PLUG, "the phone on USB")
        # In this order: still waiting after the phone was seen means it came during the wait.
        if bench.plugged() and not expired(bench, mark) and waits(bench):
            break
        if bench.sessions_begun():
            raise Blocked("the phone connected over Wi-Fi, so nothing was waiting; is its Bluetooth off?")
        if bench.plugged():
            bench.unplug()
        wait_for(lambda: expired(bench, mark), ATTEMPT, "the end of the wireless attempt")
        wifi_back(bench)
    else:
        raise Blocked("the cable never went in during a wireless attempt")
    names = ("connecting", "active")
    with row.judging("no_start"):
        wired = wait_for(lambda: grantor.attached("wired"), WAIT, "the approved phone in ListAttachedPhones")
        quiet(bench, plugged_at, names)
    with row.judging("wait_kept"):
        why = wait_for(lambda: expired(bench, mark) or not waits(bench) and "ended", ATTEMPT,
                       "the end of the wireless attempt", Failed)
        # The state may be read just before the event is.
        why = why if why != "ended" else wait_for(lambda: expired(bench, mark), SETTLE,
                                                  "the attempt's own time limit", Failed)
    row.passed("wait_kept", f"the wireless attempt went on to its own time limit ({why})")
    with row.judging("no_start"):
        quiet(bench, plugged_at, names)
        still_there(bench, wired)
    row.passed("no_start", f"plugged in during a wireless attempt; no session, also {QUIET:g} s after it")
    named_start(row, bench, wired)


def waits(bench):
    return bench.grantor.resources()["wifi.state"] in ("acquiring", "active")


# ---- row 5 --------------------------------------------------------------------
def row5(row, bench):
    begin(bench)
    admit(bench)
    start_session(bench)
    show(bench)
    touches = bench.forwarded()
    touch(bench)
    with row.judging("input"):
        wait_for(lambda: bench.forwarded() > touches, 5, "a forwarded touch while visible", Failed)
    with contextlib.suppress(Blocked):  # the phone may restart its music some seconds after the session
        wait_for(bench.audio, MUSIC, "phone sound")
    session, faults, live = bench.session(), bench.audio_faults(), moving(bench)

    # Hide and show.
    bench.grantor.must("visible no", Failed)
    with row.judging("hidden"):
        wait_for(lambda: bench.grantor.resources()["screen.gate"] == "closed", 5, "a closed gate", Failed)
    time.sleep(SETTLE)
    shown, touches, sound = frames(bench), bench.forwarded(), bench.audio()
    touch(bench)
    time.sleep(QUIET)
    decoded = frames(bench) - shown
    if decoded or live:
        row.expect("hidden", decoded == 0, f"{decoded} frames decoded in {QUIET:g} s hidden")
    else:
        row.blocked("hidden", "the phone's picture stood still before hiding; show a moving map or video")
    sent = bench.forwarded() - touches
    row.expect("input", sent == 0, f"{sent} touches forwarded while hidden, visible ones were")
    if not sound:
        row.blocked("sound", "no phone sound was playing; start music on the phone first")
    else:
        row.expect("sound", bench.audio() > sound, "phone sound went on while hidden")
    bench.grantor.must("visible yes", Failed)
    with row.judging("return"):
        picture(bench, since=shown + decoded)
    row.passed("return", "fresh frames after showing the screen again")
    row.expect("same_session", bench.session() == session, "hide and show kept the phone session")

    # A screen process that lets go of the video but stays alive.
    bench.screen.write("stop")
    with row.judging("live_ui"):
        waiting(bench)
        shown = frames(bench)
        bench.screen.write("start")
        held_back(bench)
        confirm_retired(bench)
        picture(bench, since=shown)
        if not bench.screen.alive:
            raise Blocked("the screen process ended")
    row.passed("live_ui", "the new attachment waited for ConfirmScreenRetired")

    # Crashes, with frames in flight.
    kills = bench.options.kills
    direct = 0
    for number in range(1, kills + 1):
        with row.judging("kills"):
            direct += (bool(bench.screen.events("gpu_zero_copy_runtime")) and
                       not bench.screen.events("video_path_fallback") and moving(bench))
            bench.kill_screen()
            waiting(bench)
            bench.start_screen()
            held_back(bench)
            confirm_retired(bench)
            picture(bench)
            if bench.session() != session:
                raise Failed(f"crash {number} of the screen process changed the phone session")
    row.passed("kills", f"{kills} crashes, each new attachment waited, then fresh frames")
    row.expect("same_session", bench.session() == session, f"one phone session through {kills} crashes")
    row.expect("no_reset", bench.audio_faults() == faults, "no sound path reopened or failed")
    if direct == kills:
        row.passed("gpu", f"all {kills} crashes hit the zero-copy GPU path while it was showing frames")
    else:
        row.blocked("gpu", f"{direct} of {kills} crashes hit the zero-copy GPU path; use --video-path gpu_zero_copy")


def waiting(bench):
    wait_for(lambda: bench.grantor.resources()["screen.retiring_attachment"] != "0", 10,
             "the old attachment waiting for ConfirmScreenRetired", Failed)


def held_back(bench):
    """The new attachment is there and still gets nothing."""
    wait_for(lambda: bench.screen.status()["state"] == "projecting", 15, "the new video connection", Failed)
    shown = frames(bench)
    end = time.monotonic() + SETTLE
    while time.monotonic() < end:
        if bench.grantor.resources()["screen.gate"] != "closed":
            raise Failed("the gate opened before ConfirmScreenRetired")
        time.sleep(0.1)
    if frames(bench) != shown:
        raise Failed("frames arrived before ConfirmScreenRetired")


# ---- row 6 --------------------------------------------------------------------
def row6(row, bench):
    grantor = begin(bench)
    admit(bench)
    for minutes in bench.options.revoke_minutes:
        proof, back, again = (f"{name}_{minutes}" for name in ("proof", "uplink", "again"))
        start_session(bench)
        show(bench)
        if not bench.hotspot():
            raise Blocked("iw shows no hotspot during the session, so its end could not be seen")
        end = time.monotonic() + minutes * MINUTE
        while time.monotonic() < end:
            bench.health()
            if grantor.resources()["wifi.state"] != "active":
                raise Blocked(f"the session ended before {minutes} min")
            time.sleep(1)
        number = grantor.resources()["wifi.grant"]
        began = time.monotonic()
        grantor.must(f"revoke wifi {number} {RELEASE_MS} user", Failed)
        with row.judging(proof):
            wait_for(lambda: in_time(grantor.must(f"get-grant wifi {number}")["state"], began), RELEASE_MS / 1000 + 5,
                     "proof that Wi-Fi is released", Failed)
            took = time.monotonic() - began
            if bench.hotspot():
                raise Failed("Wi-Fi was reported released while the hotspot is still up")
        row.passed(proof, f"released and hotspot gone after {took:.1f} s")
        retire_screen(bench)
        if not bench.uplink_uuid:
            row.blocked(back, "the Jetson had no Wi-Fi connection before the run")
        else:
            began = time.monotonic()
            bench.uplink_up()
            seen = {}

            def returned():
                now = bench.uplink()
                for part in ("association", "address", "route", "dns"):
                    if now[part]:
                        seen.setdefault(part, f"{part} {time.monotonic() - began:.0f} s")
                return len(seen) == 4
            try:
                wait_for(returned, 300, "the full uplink", step=1)
                row.passed(back, ", ".join(seen.values()))
            except Blocked:
                row.failed(back, "after 300 s only: " + (", ".join(seen.values()) or "nothing"))
        bench.uplink_down()
        lend(bench, "wifi")
        with row.judging(again):
            start_session(bench, Failed)
            show(bench, Failed)
        row.passed(again, "a new grant bootstrapped a new session")
        # The next round measures its own session from its start.
        grantor.must("start wireless 0")
        retire_screen(bench)
        wifi_back(bench)


# ---- row 7 --------------------------------------------------------------------
def row7(row, bench):
    grantor = begin(bench, approved=False)
    before = {device["address"]: device for device in bench.bluez() if device["Bonded"]}
    admit(bench)
    names = f"{bench.device['address']} {bench.adapter}"
    if grantor.must(f"lookup {names}")["phone_id"] != "0":
        raise Blocked("the empty phone list already knows the phone")
    with row.judging("adopted"):
        phone = the_phone(bench)
        if phone == "0" or grantor.must(f"lookup {names}", Failed)["phone_id"] != phone:
            raise Failed("the adopted phone has no stable id")
        start_session(bench, Failed)
        show(bench, Failed)
    row.passed("adopted", "the phone infotainment paired was adopted and projects")
    before_revoke = bench.hands_free_state()
    number = grantor.resources()["bluetooth.grant"]
    began = time.monotonic()
    grantor.must(f"revoke bluetooth {number} {RELEASE_MS} user", Failed)
    with row.judging("refuse"):
        wait_for(lambda: in_time(grantor.must(f"get-grant bluetooth {number}")["state"], began), RELEASE_MS / 1000 + 5,
                 "proof that Bluetooth is retired and refusing", Failed)
        mark = len(bench.receiver.lines)
        quiet(bench, mark, SESSION, SETTLE)
    row.passed("refuse", "released with refusing proof during a session; phone stayed refused")
    links = before_revoke, bench.hands_free_state()
    if before_revoke != "up" or links[1] == "unknown":
        row.blocked("hands_free", "hands-free was {} before the revoke and {} after".format(*links))
    else:
        row.expect("hands_free", links[1] == "up", f"hands-free was up before the revoke and {links[1]} after")
    after = {device["address"]: device for device in bench.bluez() if device["Bonded"]}
    if len(before) < 2:
        row.blocked("others", "only one bonded device; pair a second one first")
    else:
        row.expect("others", set(after) == set(before) and all(
            after[key]["Alias"] == before[key]["Alias"] for key in before), f"{len(before)} bonds before and after")


# ---- row 535 ------------------------------------------------------------------
def row535(row, bench):
    """Bluetooth taken back while the phone keeps connecting. Closing the listener then hangs bluetoothd in the
    kernel until a reboot, so this row ends at the first sign of it."""
    grantor = begin(bench)
    admit(bench)
    the_phone(bench)
    # The helper registers Android Auto with BlueZ at the first StartSession. From then on the
    # phone looks for it as long as the hands-free link is up.
    start_session(bench)
    mark = len(bench.helper.lines)
    for number in range(1, TAKES + 1):
        # Over all rounds, the phone's own retry (about every 5 s) meets the revoke at every moment.
        time.sleep(random.uniform(0, RETRY))
        grant, began = grantor.resources()["bluetooth.grant"], time.monotonic()
        grantor.must(f"revoke bluetooth {grant} {RELEASE_MS} user", Failed)
        with row.judging("release"):
            wait_for(lambda: in_time(grantor.must(f"get-grant bluetooth {grant}")["state"], began),
                     RELEASE_MS / 1000 + 5, f"proof of release {number}", Failed)
        with row.judging("alive"):
            if not bench.bluez_answers():
                raise Failed(f"bluetoothd stopped answering after release {number}")
        with row.judging("release"):
            lend(bench, "bluetooth")
    row.passed("alive", f"bluetoothd answered after each of {TAKES} releases")
    row.passed("release", f"{TAKES} releases proven, each followed by a new grant")
    with row.judging("again"):
        wifi_back(bench, Failed)
        start_session(bench, Failed)
        show(bench, Failed)
    row.passed("again", "the phone projects after the last grant")
    met, needed = refusals(bench, mark), max(1, TAKES // 4)
    if met < needed:
        row.blocked("met", f"the phone tried {met} times during {TAKES} releases, {needed} needed")
    else:
        row.passed("met", f"the phone tried and was refused {met} times during {TAKES} releases")


# ---- row 9 --------------------------------------------------------------------
def row9(row, bench):
    grantor = begin(bench)
    admit(bench)
    times = []
    for number in range(bench.options.cycles):
        start_session(bench)
        show(bench)
        with row.judging("cycles"):
            mark = len(bench.receiver.lines)
            barrier, took = release_all(bench)
            times.append(took)
            if bench.workers():
                raise Failed("released was reported with the session worker still running")
            if grantor.ask("grant screen")[0]:
                raise Failed("a grant was accepted under the barrier")
            quiet(bench, mark, SESSION, SETTLE)
            if number:
                # A resume from the cycle before arrives late.
                ok, reply, _ = grantor.ask(f"resume {previous}")
                now = grantor.resources()["barrier"]
                row.expect("old_resume", not ok and "ipc_stale_state" in reply and now == barrier,
                           f"{reply}; barrier still up: {now == barrier}")
        previous = barrier
        again(bench, barrier)
    row.passed("cycles", f"{len(times)} cycles, all released, slowest {max(times):.1f} s")

    # The receiver restarts while the barrier is up.
    start_session(bench)
    show(bench)
    release_all(bench)
    with row.judging("restart"):
        bench.expected_exit = True
        bench.receiver.stop(reap=bench.stop_workers)
        mark = 0
        bench.start_receiver()
        ok, reply, _ = grantor.ask("register")
        if not ok:
            raise Blocked(f"the consumer could not register again: {reply}")
        ok, reply, _ = grantor.ask("resume 1")
        if ok or "ipc_stale_incarnation" not in reply:
            raise Failed(f"the new receiver took a resume for the old one: {reply}")
        if grantor.resources()["barrier"] == "0" or grantor.ask("grant screen")[0]:
            raise Failed("the restarted receiver came up without its barrier")
        quiet(bench, mark, SESSION)
    row.passed("restart", "barrier up again, old resume refused, nothing started")
    grantor.stop()
    bench.start_grantor()
    grantor = bench.grantor
    admit(bench)

    # Real sleep, with a live session right before it.
    if not bench.options.suspend:
        return row.blocked("suspend", "needs --suspend SECONDS, which puts the Jetson to sleep")
    if command("systemctl", "is-active", "--quiet", "display-manager").returncode == 0:
        return row.blocked("suspend", "the desktop is running, and the Jetson hangs when it sleeps with it")
    start_session(bench)
    show(bench)
    barrier, _ = release_all(bench)
    mark, asleep = len(bench.receiver.lines), slept()
    bench.root("rtcwake", "-d", "/dev/rtc0", "-m", "mem", "-s", str(bench.options.suspend),
               timeout=bench.options.suspend + 120)
    asleep = slept() - asleep
    if asleep < bench.options.suspend / 2:
        raise Blocked(f"the Jetson slept {asleep:.0f} s of {bench.options.suspend}")
    with row.judging("suspend"):
        quiet(bench, mark, SESSION)
        if grantor.resources()["barrier"] != barrier:
            raise Failed("the barrier did not survive the sleep")
        again(bench, barrier)
        start_session(bench, Failed)
        show(bench, Failed)
    row.passed("suspend", f"slept {asleep:.0f} s, nothing started by itself, then a new session")


def again(bench, barrier):
    bench.grantor.must(f"resume {barrier}", Failed)
    for resource in ("wifi", "bluetooth", "screen") if bench.radio else ("screen",):
        lend(bench, resource)


def slept():
    return time.clock_gettime(time.CLOCK_BOOTTIME) - time.monotonic()


# ---- #455 ---------------------------------------------------------------------
def row455(row, bench):
    # An empty private list: the phone's real approval is never touched.
    grantor = begin(bench, approved=False)
    if not bench.plugged():
        raise Blocked(f"no USB device on port {bench.options.usb_port}")
    with row.judging("barrier"):
        quiet(bench, 0, ("enrol_probe", *SESSION))
    others = bench.other_usb()
    if others:
        row.note(f"{others} other USB devices with a serial number were probed too")
    if bench.options.attended:
        bench.person("The phone is probed when you press Enter. Then watch its screen")
    grantor.must("resume")
    grantor.must("grant screen")
    request = prompt(bench, 0, others)
    with row.judging("prompt"):
        if bench.workers() or any(bench.receiver.events(name) for name in SESSION):
            raise Failed("a session ran before the prompt")
        if grantor.attached():
            raise Failed("the unapproved phone is listed as attached")
    row.passed("prompt", "PairingRequest came first, no session and no picture")
    if bench.options.attended:
        shown = bench.person("What did the phone show when it was probed? 1 nothing, 2 a question about a USB "
                             "accessory or app, 3 Android Auto opened, 4 something else", answer=True)
        meaning = {"1": "nothing", "2": "a USB accessory or app question", "3": "Android Auto opened",
                   "4": "something else"}
        if shown in meaning:
            row.passed("phone_shows", f"the phone showed: {meaning[shown]}")
    else:
        row.blocked("phone_shows", "needs a person (--attended) looking at the phone")

    # No holds until the phone is unplugged.
    grantor.must(f"candidate {request}", Failed)
    grantor.must(f"no {request}", Failed)
    mark = len(bench.receiver.lines)
    grantor.signals()
    with row.judging("no"):
        quiet(bench, mark, ("enrol_probe", *SESSION))
        if any(one.get("member") == "PairingRequest" for one in grantor.signals()):
            raise Failed("asked again although the phone was not unplugged")
        bench.unplug()
        # Plugged back in under a barrier: still no probe.
        barrier = grantor.must(f"release-all {RELEASE_MS} sleep", Failed)["barrier"]
        mark = len(bench.receiver.lines)
        bench.plug()
    with row.judging("barrier"):
        quiet(bench, mark, ("enrol_probe", *SESSION))
    row.passed("barrier", "no probe at startup or after ReleaseAll with the phone on USB, both probed after the resume")
    grantor.must(f"resume {barrier}", Failed)
    lend(bench, "screen")
    with row.judging("no"):
        request = prompt(bench, mark)
    row.passed("no", "no second prompt until the phone was unplugged, then one")

    # Yes gives an id StartSession accepts.
    with row.judging("yes"):
        grantor.must(f"candidate {request}", Failed)
        ok, reply, _ = grantor.ask(f"yes {request}")
        if not ok and "trust_approval_pending" not in reply:
            raise Failed(f"yes: {reply}")

        # A slow disk answers "pending" first (#90); only the outcome counts.
        def ended():
            value = grantor.must(f"outcome {request}", Failed)["value"]
            return value if value != "pending" else None
        outcome = wait_for(ended, 60, "the approval being saved", Failed)
        if outcome != "approved":
            raise Failed(f"the approval ended as {outcome}")
        mark = len(bench.receiver.lines)
        wait_for(lambda: grantor.attached("wired"), WAIT, "the approved phone in ListAttachedPhones", Failed)
        quiet(bench, mark, SESSION, SETTLE)
        start_session(bench, Failed)
        show(bench, Failed)
    row.passed("yes", "the new id started a session with a picture")


def prompt(bench, mark, others=0):
    """The PairingRequest after a refused probe. The probe itself is the evidence that it ran.

    The receiver probes every USB device with a serial number, one after the other, and those that
    are no phone answer "none". It returns once all of them had their turn.
    """
    found = []

    def results():
        return [event.get("result") for event in bench.receiver.events("enrol_probe_result", mark)]

    def asked():
        bench.health()
        found.extend(one["request"] for one in bench.grantor.signals(200) if one.get("member") == "PairingRequest")
        if not found and results().count("none") > others:
            raise Blocked("the probe could not switch the phone to accessory mode")
        return found and len(results()) > others
    try:
        wait_for(asked, 45 + 20 * others, "a prompt for the unapproved phone", Failed)
    except Failed:
        if found or "refused" in results():
            raise
        raise Blocked("no USB device was recognised as an unapproved phone") from None
    if len(found) > 1:
        raise Blocked(f"{len(found)} prompts: leave only the test phone on USB")
    return found[0]


# ---- #496 ---------------------------------------------------------------------
def row496(row, bench):
    grantor = begin(bench)
    admit(bench)
    grantor.must("video-path automatic")
    grantor.must("video-profile automatic")
    start_session(bench)
    show(bench)

    # Apply now with another profile.
    now = grantor.must("video")["effective.profile"]
    other = PROFILES[1] if now == PROFILES[0] else PROFILES[0]
    with row.judging("apply"):
        old = before_restart(bench)
        grantor.must(f"video-profile {other}", Failed)
        outcome = grantor.must("apply", Failed)["outcome"]
        if outcome != "applying":
            raise Failed(f"ApplySettingsNow answered {outcome}")
        after = settled(bench, old, other)
    row.passed("apply", f"{now} to {after}, new phone session, same projection, no StartSession")

    # The display reports its 1080p60 decoder failed.
    grantor.must("start wired 0" if not bench.radio else "start wireless 0")
    retire_screen(bench)
    grantor.must("video-profile automatic")
    grantor.must("video-support gpu_zero_copy -")
    wait_for(lambda: not bench.workers(), 15, "the end of the first session")
    if bench.radio:
        wifi_back(bench)
    start_session(bench)
    show(bench)
    chosen = grantor.must("video")["effective.profile"]
    if chosen != FULL_HD:
        raise Blocked(f"the phone selected {chosen or 'nothing'} instead of {FULL_HD}")
    with row.judging("fallback"):
        old = before_restart(bench)
        grantor.must(f"report-path {old['projection']} - decode_failed", Failed)
        after = settled(bench, old, *PROFILES)
    row.passed("fallback", f"{chosen} to {after} after a reported decoder failure")
    row.note("the decoder failure is reported by the runner, not caused in a decoder")


def before_restart(bench):
    """What must differ, and what must not, across one controlled restart."""
    bench.grantor.signals()
    return {"projection": bench.grantor.must("video")["projection"], "session": bench.session(),
            "receiver": len(bench.receiver.lines), "screen": len(bench.screen.lines)}


def settled(bench, old, *profiles):
    """Waits for the replacement session and returns its profile. Never calls StartSession."""
    grantor = bench.grantor
    wait_for(lambda: bench.receiver.events("settings_restart", old["receiver"]), 10, "settings_restart", Failed)
    # The receiver closes video.sock; the screen process sees it and attaches again.
    bench.screen_closed(old["screen"])
    shown = frames(bench)  # only now: the old session's frames kept arriving until the close

    def replaced():
        bench.health()
        if bench.radio and expired(bench, old["receiver"]):
            raise Failed(f"the replacement's wireless attempt expired ({expired(bench, old['receiver'])})")
        confirm_retired(bench)
        fields = grantor.must("video")
        return (bench.session() not in (old["session"], ()) and fields["effective.profile"] in profiles and
                fields["effective.profile"])
    profile = wait_for(replaced, 3 * START if bench.radio else START, "the replacement session", Failed, 0.2)
    picture(bench, since=shown)
    fields = grantor.must("video")
    if fields["projection"] != old["projection"]:
        raise Failed("the projection token changed")
    if any(one.get("member") == "StateChanged" for one in grantor.signals()):
        raise Failed("a StateChanged was sent for a controlled restart")
    return profile


# ---- the list -----------------------------------------------------------------
def rows(options):
    """name -> (title, minutes, needs, checks, body) for this transport."""
    radio = options.transport == "radio"
    known = {
        "2": ("installation modes", 1, "", {
            "refuse": "the shipped programs refuse every managed start",
            "standalone": "the shipped receiver still projects in standalone",
            "run_record": "it closed the record of its run",
            "proof_refused": "the two proof programs prove nothing without a switch",
            "proof_helper": "with everything stopped, all of retire-helper's claims are clear",
            "proof_receiver": "with everything stopped, all of retire-receiver's claims are clear",
            "switch": "install, switch both ways, power loss, rollback"}, row2),
        "4": ("a known USB phone does not start by itself", 1,
              "a person: Bluetooth off and on, cable out and in" if radio else "", {
                  "no_start": "a known phone plugged in starts nothing",
                  **({"wait_kept": "the wireless wait goes on"} if radio else {}),
                  "named_start": "StartSession then starts it"}, row4),
        "5": ("hide, show and crash the screen", 2, "music and a moving picture on the phone", {
            "hidden": "nothing is decoded while hidden",
            "input": "touches reach the phone only while visible",
            "sound": "phone sound goes on while hidden",
            "return": "fresh frames on return",
            "live_ui": "a disconnected but live screen process must be confirmed retired",
            "kills": "every new screen process waits for the confirmation, then shows fresh frames",
            "gpu": "the crashes happen with GPU work in flight",
            "same_session": "one phone session throughout",
            "no_reset": "the sound path is not reset"}, row5),
        "455": ("first approval of a USB phone", 2, "a person at the phone; the cable out and in", {
            "barrier": "no probe before ResumeGrants",
            "prompt": "the prompt comes before any session or picture",
            "phone_shows": "what the phone shows when it is probed",
            "no": "No holds until the phone is unplugged",
            "yes": "Yes gives an id StartSession accepts"}, row455),
        "496": ("managed restart", 2, "", {
            "apply": "Apply now replaces the session without StartSession",
            "fallback": "a failed 1080p60 decoder falls back without StartSession"}, row496),
        "9": ("sleep", 2, "--suspend for the real sleep", {
            "cycles": "sleep and abort cycles release everything with proof",
            "old_resume": "a late ResumeGrants of an older barrier changes nothing",
            "restart": "a receiver restarted under the barrier starts nothing",
            "suspend": "suspend and resume with a live session"}, row9),
        "6": ("Wi-Fi revoked during a session", 5 + 1.2 * sum(options.revoke_minutes), "", {
            name + f"_{minutes}": text + f" after {minutes} min" for minutes in options.revoke_minutes
            for name, text in (("proof", "Wi-Fi is released with proof"), ("uplink", "the Wi-Fi uplink returns"),
                               ("again", "a new grant starts a new session"))}, row6),
        "535": ("Bluetooth taken back while the phone connects", 4, "", {
            "alive": "the Jetson's Bluetooth keeps answering",
            "release": "every release is proven and Bluetooth can be lent again",
            "again": "the phone still projects afterwards",
            "met": "the phone kept connecting during the releases"}, row535),
        "7": ("infotainment's Bluetooth phone", 2, "the phone and a second device paired with the Jetson", {
            "adopted": "an infotainment-paired phone is adopted and projects",
            "refuse": "revoking bluetooth keeps the profile registered and refuses the phone",
            "hands_free": "the phone's own Bluetooth link is left alone",
            "others": "bonds of other devices are left alone"}, row7),
    }
    order = ("4", "7", "535", "5", "496", "9", "6") if radio else ("2", "4", "5", "496", "455", "9")
    return {name: known[name] for name in order}
