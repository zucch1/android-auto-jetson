# SPDX-License-Identifier: GPL-3.0-or-later
"""How a managed live check is judged (#269).

A row lists every check up front. A check is PASS or FAIL only when the runner
observed it. Everything else, including what a stopped row never reached, is
BLOCKED. A row passes only when all of its checks do.
"""
import contextlib

PASS, FAIL, BLOCKED = "PASS", "FAIL", "BLOCKED"


class Blocked(Exception):
    """A prerequisite or an observation is missing: nothing is known."""


class Failed(Exception):
    """The product was observed doing the wrong thing."""


class Row:
    def __init__(self, name, title, checks):
        self.name, self.title, self.checks = name, title, dict(checks)
        self.results, self.notes, self.stopped = {}, [], ""

    def _set(self, check, status, detail):
        if check not in self.checks:
            raise KeyError(f"row {self.name} has no check {check}")
        # A failure is never replaced by a later, better answer.
        if self.results.get(check, ("",))[0] != FAIL:
            self.results[check] = (status, detail)

    def passed(self, check, detail=""):
        self._set(check, PASS, detail)

    def failed(self, check, detail):
        self._set(check, FAIL, detail)

    def blocked(self, check, detail):
        self._set(check, BLOCKED, detail)

    def expect(self, check, condition, detail):
        """Judges an observation that was made. Returns whether it was right."""
        (self.passed if condition else self.failed)(check, detail)
        return bool(condition)

    @contextlib.contextmanager
    def judging(self, check):
        """The body observes `check`; Failed and Blocked in it belong to that check."""
        try:
            yield
        except Failed as why:
            self.failed(check, str(why))
            raise
        except Blocked as why:
            self.blocked(check, str(why))
            raise

    def note(self, text):
        self.notes.append(text)

    def run(self, body, *arguments):
        """Runs the row. Whatever stops it, the checks not reached stay BLOCKED."""
        try:
            body(self, *arguments)
        except Blocked as why:
            self.stopped = str(why)
        except Failed as why:
            self.stopped = str(why)
            if FAIL not in (status for status, _ in self.results.values()):
                self.results["row"] = (FAIL, str(why))
        return self

    def judged(self):
        reason = f"not reached: {self.stopped}" if self.stopped else "not observed"
        rows = [(name, text, *self.results.get(name, (BLOCKED, reason))) for name, text in self.checks.items()]
        if "row" in self.results:
            rows.append(("row", "the row ran as expected", *self.results["row"]))
        return rows

    @property
    def status(self):
        return worst(status for _, _, status, _ in self.judged())

    def document(self):
        return {"row": self.name, "title": self.title, "status": self.status, "notes": self.notes,
                "checks": [dict(zip(("check", "expected", "status", "detail"), judged)) for judged in self.judged()]}


def worst(statuses):
    statuses = list(statuses)
    if FAIL in statuses:
        return FAIL
    return PASS if statuses and all(status == PASS for status in statuses) else BLOCKED
