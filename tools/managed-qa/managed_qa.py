#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Managed-mode live checks on a Jetson with a phone (#269, #455, #496).

  managed_qa.py list    [--transport usb|radio]
  managed_qa.py run     --build DIR --out NEW_DIR [--transport usb|radio] [--rows 4,5]
  managed_qa.py restore --out DIR     only after a run that was killed

Runbook: docs/qualification/managed-live-qa.md. Runs on the Jetson itself.
Exit: 0 every check passed, 1 something failed, 2 usage, 3 something was not
observed (BLOCKED), 4 the machine was not put back.
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import shlex
import signal
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench as benches  # noqa: E402
import rows as checks  # noqa: E402
from judging import BLOCKED, FAIL, PASS, Blocked, Failed, Row, worst  # noqa: E402

STATE = Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local/state")) / "android-auto-receiver"


def minutes(text):
    values = [int(part) for part in text.split(",")]
    if not values or min(values) < 1:
        raise argparse.ArgumentTypeError("whole minutes, for example 1,5,30")
    return values


def parse(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("list", "run", "restore"))
    parser.add_argument("--transport", choices=("usb", "radio"), default="usb")
    parser.add_argument("--build", help="native build directory with the aa-qa-* programs")
    parser.add_argument("--out", help="new private directory for the result and the raw logs")
    parser.add_argument("--rows", help="for example 4,5,455 (default: all rows of the transport)")
    parser.add_argument("--attended", action="store_true", help="a person is there and answers the prompts")
    parser.add_argument("--usb-port", help="the phone's USB port as in /sys/bus/usb/devices, for example 1-2.3")
    parser.add_argument("--unplug", help="shell command that cuts the phone's USB port (default: ask the person)")
    parser.add_argument("--plug", help="shell command that restores it")
    parser.add_argument("--phone-name", default=os.environ.get("AA_QA_PHONE_NAME", ""),
                        help="radio: the phone's Bluetooth name (or AA_QA_PHONE_NAME)")
    parser.add_argument("--video-path", default="software", help="the screen process's --video-path")
    parser.add_argument("--kills", type=int, default=10)
    parser.add_argument("--cycles", type=int, default=3)
    parser.add_argument("--revoke-minutes", type=minutes, default=[1, 5, 30])
    parser.add_argument("--suspend", type=int, metavar="SECONDS", help="row 9: really suspend the Jetson")
    parser.add_argument("--store", default=str(STATE), help="installed receiver's state, only read")
    parser.add_argument("--credential", default=os.environ.get("HU_KEY_PATH", str(STATE / "hu-credential.pem")))
    parser.add_argument("--busy-flag", default="~/MEASUREMENT_IN_PROGRESS",
                        help="file that exists while the Jetson is being measured")
    options = parser.parse_args(argv)
    if options.action != "list" and not options.out:
        parser.error("--out is required")
    if options.action == "run":
        if not options.build:
            parser.error("--build is required")
        if options.kills < 1 or options.cycles < 2 or (options.suspend is not None and options.suspend < 10):
            parser.error("--kills needs 1, --cycles 2 and --suspend 10 or more")
        known = checks.rows(options)
        options.selected = options.rows.split(",") if options.rows else list(known)
        unknown = [name for name in options.selected if name not in known]
        if unknown:
            parser.error(f"no row {', '.join(unknown)} over {options.transport}; see: managed_qa.py list")
    return options


def show_list(options):
    for name, (title, long, needs, wanted, _) in checks.rows(options).items():
        print(f"{name:>4}  {title}, about {long:.0f} min" + (f" (needs {needs})" if needs else ""))
        for text in wanted.values():
            print(f"        {text}")


def restore(options):
    journal = Path(options.out) / "restore.json"
    if not journal.exists():
        print("nothing to restore")
        return 0
    left = benches.running(benches.RECEIVERS[3:])
    if any(name != "aa-qa-helper" for name, _ in left):
        print("a bench program is still running; stop the runner first", file=sys.stderr)
        return 4
    undo = benches.Undo(journal)
    for step in json.loads(journal.read_text()):
        # Already gone is as good as removed.
        undo.steps.append((step, (0, 1) if "pkill" in step or "destroy" in step else (0,)))
    problems = undo.run()
    for problem in problems:
        print(f"NOT RESTORED: {problem}", file=sys.stderr)
    print("restored" if not problems else "run the commands above by hand")
    return 4 if problems else 0


def provenance(options):
    head = benches.command("git", "-C", Path(__file__).parent, "rev-parse", "HEAD")
    dirty = benches.command("git", "-C", Path(__file__).parent, "status", "--porcelain", "--untracked-files=no")
    digests = {}
    for name in ("aa-qa-receiver", "aa-qa-worker", "aa-qa-helper", "aa-qa-display", "aa-test-grantor"):
        path = Path(options.build) / name
        if path.exists():
            digests[name] = hashlib.sha256(path.read_bytes()).hexdigest()
    return {"runner_commit": head.stdout.strip() or None, "runner_dirty": bool(dirty.stdout.strip()),
            "programs_sha256": digests}


def report(options, judged, problems, refused):
    statuses = [row.status for row in judged]
    overall = BLOCKED if refused else worst(statuses)
    if problems and overall == PASS:
        overall = BLOCKED
    document = {"schema": 1, "task": "managed-live-qa", "transport": options.transport,
                "finished": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                "status": overall, "refused": refused, "not_restored": problems,
                "options": {"attended": options.attended, "video_path": options.video_path, "kills": options.kills,
                            "cycles": options.cycles, "suspend_s": options.suspend,
                            "revoke_minutes": options.revoke_minutes},
                **provenance(options), "rows": [row.document() for row in judged]}
    path = Path(options.out) / "result.json"
    path.write_text(json.dumps(document, indent=1) + "\n")
    path.chmod(0o600)
    print()
    for why in refused:
        print(f"BLOCKED  {why}")
    for row in judged:
        print(f"{row.status:<8} row {row.name}: {row.title}")
        for _, expected, status, detail in row.judged():
            print(f"    {status:<8} {expected}: {detail}")
        for note in row.notes:
            print(f"    note     {note}")
    for problem in problems:
        print(f"NOT RESTORED: {problem}")
    print(f"\n{overall}: {path}")
    if problems:
        return 4
    return {PASS: 0, FAIL: 1, BLOCKED: 3}[overall]


class Interrupted(BaseException):
    """A signal ended the run."""


def interrupt(number, _):
    raise Interrupted(signal.Signals(number).name)


SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)


def run(options, make_bench=benches.Bench):
    known = checks.rows(options)
    judged = [Row(name, known[name][0], known[name][3]) for name in options.selected]
    out = Path(options.out)
    try:
        out.mkdir(mode=0o700)
        (out / "raw").mkdir(mode=0o700)
    except OSError as error:
        print(f"--out must be a new directory: {error}", file=sys.stderr)
        return 2
    refused = benches.preflight(options)
    if refused:
        for row in judged:
            row.stopped = "the run did not start"
        return report(options, judged, [], refused)
    undo = benches.Undo(out / "restore.json")
    before = {number: signal.signal(number, interrupt) for number in SIGNALS}
    problems = []
    try:
        bench = make_bench(options, undo)
        try:
            bench.prepare()
        except Blocked as why:
            refused = [str(why)]
        except Exception as error:
            refused = [f"the runner failed to prepare: {type(error).__name__}: {error}"]
        for row in judged:
            if refused:
                row.stopped = "the run did not start"
                continue
            if Path(options.busy_flag).expanduser().exists():
                row.stopped = "a measurement started on this machine"
                continue
            print(f"row {row.name}: {row.title} ...", flush=True)
            row.run(guarded(known[row.name][4]), bench)
            print(f"row {row.name}: {row.status}", flush=True)
    except Interrupted as why:
        for row in judged:
            row.stopped = row.stopped or f"stopped by {why}"
    finally:
        for number in SIGNALS:
            signal.signal(number, signal.SIG_IGN)
        # The commands may name the phone; restore.json keeps them as they are.
        names = (shlex.quote(options.phone_name), options.phone_name)
        problems = [benches.redact(problem, names) for problem in undo.run()]
        for number, handler in before.items():
            signal.signal(number, handler)
    return report(options, judged, problems, refused)


def guarded(body):
    """A receiver that died, or a bug in the runner, never leaves a row looking good."""
    def wrapped(row, bench):
        try:
            try:
                body(row, bench)
            except Blocked:
                bench.health()
                raise
            bench.health()
        except (Blocked, Failed):
            raise
        except Exception as error:
            raise Blocked(f"the runner failed: {type(error).__name__}: {error}") from error
        finally:
            while bench.notes:
                row.note(bench.notes.pop(0))
            try:
                bench.stop_programs()
            except Exception as error:
                row.note(f"stopping the programs: {error}")
    return wrapped


def main(argv=None):
    options = parse(argv)
    if options.action == "list":
        show_list(options)
        return 0
    return restore(options) if options.action == "restore" else run(options)


if __name__ == "__main__":
    raise SystemExit(main())
