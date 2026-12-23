#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tools/readiness/check.py docs/READINESS.md
"""Check v1.0 readiness report, links, sign-offs, and qualification evidence.

Exits 0 only when v1.0 is ready: all required sections exist, local links
resolve, privacy checks pass, wired and wireless qualification manifests pass
their checkers, every reduced-scope todo has an owner sign-off (or full-pass),
all target/security/rollback items are qualified or resolved, and F1-F4 are
approved. Exits 1 with a plain list of missing items otherwise, and 2 on CLI
usage errors.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
from typing import Final

QUALIFICATION_DIR: Final = Path(__file__).resolve().parents[1] / "qualification"
if str(QUALIFICATION_DIR) not in sys.path:
    sys.path.insert(0, str(QUALIFICATION_DIR))

import check_privacy  # noqa: E402
import check_wired  # noqa: E402
import check_wireless  # noqa: E402
from common import EvidenceError  # noqa: E402

REQUIRED_SECTIONS: Final = (
    "Capability gate",
    "Wired evidence",
    "Wireless evidence",
    "Target qualification",
    "Security review",
    "Package rollback",
    "Integration handoff",
    "Reduced-scope todos and owner sign-offs",
    "Out-of-scope items (not claimed)",
    "Known limitations",
    "Follow-ups",
    "Final verification wave (F1-F4)",
    "Evidence index",
)

REQUIRED_REDUCED_SCOPE_TODOS: Final = ("30", "31", "32", "34", "35", "36", "37", "38", "49")
REQUIRED_VERIFICATION_GATES: Final = ("F1", "F2", "F3", "F4")

REQUIRED_OUT_OF_SCOPE_TOPICS: Final[tuple[tuple[str, tuple[str, ...]], ...]] = (
    ("infotainment-plan non-mutation / no production UI", ("infotainment", "production ui")),
    ("no Google certification / official SDK / road approval", ("google certification", "official")),
    ("no microphone / voice / HFP call / physical touch qualification", ("microphone", "hfp")),
    ("no phone-hosted hotspot or Wi-Fi Direct / P2P", ("hotspot", "wi-fi direct")),
    ("no fabricated sensors or high-rate A/V over D-Bus", ("sensor", "d-bus")),
    ("no BSP / kernel / device-tree update inside package", ("bsp", "kernel")),
    ("no physical HDMI audibility or physical A/V sync claim", ("hdmi", "physical")),
)

PASSING_STATUSES: Final = {"QUALIFIED", "PASSED", "COMPLETE", "OWNER-SIGNED-REDUCED-SCOPE"}
PLACEHOLDER_VALUES: Final = {"", "-", "n/a", "none", "pending", "tbd", "unknown"}

META_RE: Final = re.compile(r"^-\s+\*\*([^*:]+):\*\*\s+`([^`\r\n]+)`\s*$")
LINK_RE: Final = re.compile(r"(?<!!)\[([^\]]+)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
SIGNOFF_RE: Final = re.compile(r"^SIGNED\s*\([^,]+,\s*\d{4}-\d{2}-\d{2},\s*[^)]+\)$")


def strip_fenced_code(text: str) -> str:
    """Drop fenced code blocks so example snippets are not parsed as structure."""
    out: list[str] = []
    in_fence = False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            in_fence = not in_fence
            continue
        if not in_fence:
            out.append(line)
    return "\n".join(out)


def parse_sections(text: str) -> tuple[str, dict[str, str]]:
    """Split markdown into preamble and {h2_heading: body}."""
    preamble: list[str] = []
    sections: dict[str, list[str]] = {}
    current: str | None = None
    for line in text.splitlines():
        if line.startswith("## "):
            current = line[3:].strip()
            sections.setdefault(current, [])
            continue
        if current is None:
            preamble.append(line)
        else:
            sections[current].append(line)
    return "\n".join(preamble), {k: "\n".join(v).strip() for k, v in sections.items()}


def parse_metadata(preamble: str) -> dict[str, str]:
    meta: dict[str, str] = {}
    for line in preamble.splitlines():
        match = META_RE.match(line.strip())
        if match:
            meta[match.group(1).strip()] = match.group(2).strip()
    return meta


def parse_tables(body: str) -> list[list[dict[str, str]]]:
    """Parse GitHub-flavored markdown tables in a section body."""
    tables: list[list[dict[str, str]]] = []
    lines = body.splitlines()
    idx = 0
    while idx < len(lines):
        line = lines[idx].strip()
        if line.startswith("|") and line.endswith("|") and idx + 1 < len(lines):
            sep = lines[idx + 1].strip()
            if sep.startswith("|") and set(sep.replace("|", "").replace("-", "").replace(":", "").strip()) == set():
                headers = [cell.strip() for cell in line.strip("|").split("|")]
                rows: list[dict[str, str]] = []
                idx += 2
                while idx < len(lines):
                    row_line = lines[idx].strip()
                    if not (row_line.startswith("|") and row_line.endswith("|")):
                        break
                    cells = [cell.strip() for cell in row_line.strip("|").split("|")]
                    if len(cells) == len(headers):
                        rows.append(dict(zip(headers, cells)))
                    idx += 1
                tables.append(rows)
                continue
        idx += 1
    return tables


def resolve_repo_path(root: Path, rel: str) -> Path | None:
    """Resolve a repo-relative path without allowing escapes or symlinks."""
    candidate = Path(rel)
    if candidate.is_absolute() or not candidate.parts or ".." in candidate.parts:
        return None
    cur = root
    for part in candidate.parts:
        cur = cur / part
        if cur.is_symlink():
            return None
    resolved = cur.resolve()
    if not resolved.is_relative_to(root.resolve()):
        return None
    return resolved


def check_local_links(report_path: Path, root: Path, text: str) -> list[str]:
    issues: list[str] = []
    base_dir = report_path.resolve().parent
    root_resolved = root.resolve()
    seen: set[str] = set()
    for _, raw_target in LINK_RE.findall(text):
        if raw_target.startswith(("http://", "https://", "mailto:", "#")):
            continue
        path_part = raw_target.split("#", 1)[0]
        if not path_part or path_part in seen:
            continue
        seen.add(path_part)
        if Path(path_part).is_absolute():
            issues.append(f"[link] absolute local link is not allowed: {raw_target}")
            continue
        target = (base_dir / path_part).resolve()
        if not target.is_relative_to(root_resolved):
            issues.append(f"[link] local link escapes repository root: {raw_target}")
            continue
        if not target.exists():
            issues.append(f"[link] broken local link: {raw_target}")
    return issues


def check_status_table(section: str, body: str, *, require_link: bool = True) -> list[str]:
    issues: list[str] = []
    tables = parse_tables(body)
    if not tables or not tables[0]:
        return [f"[section] '{section}' must include a non-empty status table"]
    for row in tables[0]:
        if "Status" not in row:
            continue
        item = next((v for k, v in row.items() if k != "Status"), "item")
        status = row["Status"].strip("` ").upper()
        if status not in PASSING_STATUSES:
            issues.append(f"[evidence] {section} -> {item}: status is {status}")
        if require_link and not any(LINK_RE.search(v) for v in row.values()):
            issues.append(f"[link] {section} -> {item}: row has no file or issue link")
    return issues


def check_report(report_path: Path, root: Path | None = None) -> list[str]:
    """Return a list of readiness failures; an empty list means v1.0 is ready."""
    if not report_path.is_file():
        return [f"[report] readiness report not found: {report_path}"]

    report_resolved = report_path.resolve()
    if root is None:
        root = report_resolved.parents[1] if report_resolved.parent.name == "docs" else report_resolved.parent
    root = root.resolve()

    raw_text = report_resolved.read_text(encoding="utf-8")
    failures: list[str] = []

    # 1. Privacy check on the readiness report itself (content withheld).
    try:
        check_privacy.check_text_values(raw_text)
    except EvidenceError as exc:
        failures.append(f"[privacy] readiness report failed privacy check ({exc.code}; content withheld)")

    stripped = strip_fenced_code(raw_text)
    preamble, sections = parse_sections(stripped)
    meta = parse_metadata(preamble)

    # 2. Metadata & release status.
    status = meta.get("Status", "")
    outcome = meta.get("Release outcome", "")
    if status not in {"READY", "READY (reduced-scope)"}:
        failures.append(f"[status] report status is '{status or 'MISSING'}' (must be READY or READY (reduced-scope))")
    if outcome not in {"full-pass", "owner-signed-reduced-scope"}:
        failures.append(
            f"[status] release outcome is '{outcome or 'MISSING'}' "
            "(must be full-pass or owner-signed-reduced-scope)"
        )

    # 3. Required sections.
    for name in REQUIRED_SECTIONS:
        if name not in sections or not sections[name].strip():
            failures.append(f"[section] missing or empty required section: '## {name}'")

    # 4. Local link verification across the whole report.
    failures.extend(check_local_links(report_resolved, root, stripped))

    # 5. Qualification privacy check (reusing tools/qualification/check_privacy.py).
    qual_rel = meta.get("Qualification directory", "docs/qualification")
    qual_dir = resolve_repo_path(root, qual_rel)
    if qual_dir is None or not qual_dir.is_dir():
        failures.append(f"[privacy] qualification directory missing or unsafe: {qual_rel}")
    else:
        try:
            check_privacy.scan(qual_dir)
        except (EvidenceError, OSError, UnicodeError, ValueError, RecursionError) as exc:
            code = exc.code if isinstance(exc, EvidenceError) else type(exc).__name__
            failures.append(f"[privacy] qualification directory failed check_privacy.py ({code}; content withheld)")

    # 6. Wired evidence package (reusing tools/qualification/check_wired.py).
    wired_rel = meta.get("Wired manifest", "docs/qualification/wired.json")
    wired_path = resolve_repo_path(root, wired_rel)
    if wired_path is None or not wired_path.is_file():
        failures.append(f"[evidence] wired qualification manifest missing: {wired_rel}")
    else:
        try:
            check_wired.check(wired_path)
        except (EvidenceError, OSError, UnicodeError, ValueError, RecursionError) as exc:
            code = exc.code if isinstance(exc, EvidenceError) else type(exc).__name__
            failures.append(f"[evidence] wired manifest failed check_wired.py: {wired_rel} ({code})")

    # 7. Wireless evidence package (reusing tools/qualification/check_wireless.py).
    wireless_rel = meta.get("Wireless manifest", "docs/qualification/wireless.json")
    wireless_path = resolve_repo_path(root, wireless_rel)
    if wireless_path is None or not wireless_path.is_file():
        failures.append(f"[evidence] wireless qualification manifest missing: {wireless_rel}")
    else:
        try:
            check_wireless.check(wireless_path)
        except (EvidenceError, OSError, UnicodeError, ValueError, RecursionError) as exc:
            code = exc.code if isinstance(exc, EvidenceError) else type(exc).__name__
            failures.append(f"[evidence] wireless manifest failed check_wireless.py: {wireless_rel} ({code})")

    # 8. Target qualification, security review, and package rollback tables.
    for sec in ("Target qualification", "Security review", "Package rollback"):
        if sec in sections:
            failures.extend(check_status_table(sec, sections[sec]))

    # 9. Reduced-scope todos and owner sign-offs.
    has_reduced_scope_signoff = False
    if "Reduced-scope todos and owner sign-offs" in sections:
        tables = parse_tables(sections["Reduced-scope todos and owner sign-offs"])
        if not tables or not tables[0]:
            failures.append("[sign-off] reduced-scope todos table is missing or empty")
        else:
            seen_todos: dict[str, dict[str, str]] = {}
            for row in tables[0]:
                todo_id = row.get("Todo", "").strip("` ")
                seen_todos[todo_id] = row
                withdrawn = row.get("Withdrawn claims", "").strip("` ")
                signoff = row.get("Owner sign-off", "").strip("` ")
                if withdrawn.lower() in PLACEHOLDER_VALUES:
                    failures.append(f"[sign-off] todo {todo_id}: withdrawn claims must be named")
                if signoff == "FULL-PASS":
                    pass
                elif SIGNOFF_RE.match(signoff):
                    has_reduced_scope_signoff = True
                else:
                    failures.append(
                        f"[sign-off] todo {todo_id}: missing valid owner sign-off (found '{signoff or 'EMPTY'}')"
                    )
                if not any(LINK_RE.search(v) for v in row.values()):
                    failures.append(f"[link] reduced-scope todo {todo_id}: row has no file or issue link")
            for required_id in REQUIRED_REDUCED_SCOPE_TODOS:
                if required_id not in seen_todos:
                    failures.append(f"[sign-off] missing required reduced-scope todo {required_id}")

    if has_reduced_scope_signoff and outcome == "full-pass":
        failures.append(
            "[status] release outcome cannot be 'full-pass' while reduced-scope owner sign-offs remain"
        )

    # 10. Out-of-scope items explicitly restated as not claimed.
    if "Out-of-scope items (not claimed)" in sections:
        lower_oos = sections["Out-of-scope items (not claimed)"].lower()
        for label, keywords in REQUIRED_OUT_OF_SCOPE_TOPICS:
            if not all(kw in lower_oos for kw in keywords):
                failures.append(f"[scope] out-of-scope section missing explicit disclaimer: {label}")

    # 11. Final verification wave (F1-F4).
    if "Final verification wave (F1-F4)" in sections:
        tables = parse_tables(sections["Final verification wave (F1-F4)"])
        if not tables or not tables[0]:
            failures.append("[verification] final verification wave table (F1-F4) is missing or empty")
        else:
            seen_gates: dict[str, str] = {}
            for row in tables[0]:
                gate = row.get("Gate", "").strip("` ")
                gate_status = row.get("Status", "").strip("` ").upper()
                seen_gates[gate] = gate_status
                if gate_status != "APPROVED":
                    failures.append(f"[verification] gate {gate}: status is {gate_status or 'EMPTY'} (must be APPROVED)")
            for req_gate in REQUIRED_VERIFICATION_GATES:
                if req_gate not in seen_gates:
                    failures.append(f"[verification] missing required verification gate {req_gate}")

    # 12. Evidence index rows must link to existing files or issues.
    if "Evidence index" in sections:
        tables = parse_tables(sections["Evidence index"])
        if not tables or not tables[0]:
            failures.append("[evidence] evidence index table is missing or empty")
        else:
            for row in tables[0]:
                if not any(LINK_RE.search(v) for v in row.values()):
                    label = next(iter(row.values()), "row")
                    failures.append(f"[link] evidence index -> {label}: row has no file or issue link")

    return failures


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, help="Path to docs/READINESS.md")
    parser.add_argument("--root", type=Path, default=None, help="Repository root (default: inferred from report path)")
    args = parser.parse_args(argv)

    failures = check_report(args.report, root=args.root)
    if failures:
        print(f"readiness-check: NOT READY ({len(failures)} blocking item(s))")
        for item in failures:
            print(f"  - {item}")
        return 1
    print("readiness-check: PASS v1.0 readiness report verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
