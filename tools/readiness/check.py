#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tools/readiness/check.py docs/READINESS.md
"""Check v1.0 readiness report, links, sign-offs, and qualification evidence.

Exits 0 only when v1.0 is ready: all required sections and fixed table items
exist with exact columns, local links resolve to non-empty files, privacy
checks pass, wired and wireless qualification manifests pass their checkers,
qualification/rollback/FULL-PASS/F1-F4 items link to non-empty evidence files
under docs/qualification/ or docs/evidence/ that record a passing result (plus
commands and zero exit codes for F1-F4), the capability, wired and wireless
sections are marked COMPLETE, the installed-package receipt passes its checker
and qualifies a commit since which only evidence and this report changed, and
every reduced-scope sign-off links to a GitHub issue comment in this repository. Sign-off links and evidence files are printed so a person can
confirm them: the checker can't tell whether a recorded result is true.
Exits 1 otherwise, and 2 on CLI usage errors.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path
from typing import Final

QUALIFICATION_DIR: Final = Path(__file__).resolve().parents[1] / "qualification"
if str(QUALIFICATION_DIR) not in sys.path:
    sys.path.insert(0, str(QUALIFICATION_DIR))

import check_installed  # noqa: E402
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

# Sections without a table: each needs exactly one "- **Status:** `COMPLETE`" line.
STATUS_LINE_SECTIONS: Final = ("Capability gate", "Wired evidence", "Wireless evidence")
SECTION_STATUS_RE: Final = re.compile(r"(?m)^-\s+\*\*Status:\*\*\s+`([^`\r\n]+)`")

TARGET_QUAL_HEADERS: Final = ("ID", "Area", "Status", "Evidence")
TARGET_QUAL_IDS: Final = (
    "installed-jetson-e2e",
    "gpu-zero-copy",
    "video-profile-1080p60",
    "managed-mode",
    "audio-handoff",
    "navigation-focus",
    "car-sensors",
)

SECURITY_HEADERS: Final = ("ID", "Item", "Status", "Evidence")
SECURITY_IDS: Final = (
    "threat-model",
    "historical-key-counsel",
    "local-key-cleanup",
)

ROLLBACK_HEADERS: Final = ("ID", "Item", "Status", "Evidence")
ROLLBACK_IDS: Final = (
    "deb-package-build",
    "deploy-rollback-tooling",
    "live-jetson-rollback",
)

REDUCED_SCOPE_HEADERS: Final = ("Todo", "Scope summary", "Withdrawn claims", "Owner sign-off", "Evidence")
REQUIRED_REDUCED_SCOPE_TODOS: Final = ("30", "31", "32", "34", "35", "36", "37", "38", "49")

VERIFICATION_HEADERS: Final = ("Gate", "Scope", "Status", "Evidence")
REQUIRED_VERIFICATION_GATES: Final = ("F1", "F2", "F3", "F4")

EVIDENCE_ROOTS: Final = ("docs/qualification", "docs/evidence")
# These two rows are one live session, so they link the one receipt that check_installed.py judges.
INSTALLED_RECEIPT_IDS: Final = ("installed-jetson-e2e", "live-jetson-rollback")
# What may change after the qualified commit: the evidence and the report that need committing.
AFTER_QUALIFICATION: Final = ("docs/qualification/", "docs/evidence/", "docs/READINESS.md")
PLACEHOLDER_VALUES: Final = {"", "-", "n/a", "none", "pending", "tbd", "unknown"}

REQUIRED_OUT_OF_SCOPE_TOPICS: Final[tuple[tuple[str, tuple[str, ...]], ...]] = (
    ("infotainment-plan non-mutation / no production UI", ("infotainment", "production ui")),
    ("no Google certification / official SDK / road approval", ("google certification", "official")),
    ("no microphone / voice / HFP call / physical touch qualification", ("microphone", "hfp")),
    ("no phone-hosted hotspot or Wi-Fi Direct / P2P", ("hotspot", "wi-fi direct")),
    ("no fabricated sensors or high-rate A/V over D-Bus", ("sensor", "d-bus")),
    ("no BSP / kernel / device-tree update inside package", ("bsp", "kernel")),
    ("no physical HDMI audibility or physical A/V sync claim", ("hdmi", "physical")),
)

META_RE: Final = re.compile(r"^-\s+\*\*([^*:]+):\*\*\s+`([^`\r\n]+)`\s*$")
LINK_RE: Final = re.compile(r"(?<!!)\[([^\]]+)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
SIGNOFF_RE: Final = re.compile(r"^SIGNED\s*\(owner,\s*\d{4}-\d{2}-\d{2}\)$")
ISSUE_COMMENT_RE: Final = re.compile(
    r"^https://github\.com/zucch1/android-auto-jetson/issues/[1-9]\d*#issuecomment-[1-9]\d*$"
)
CMD_RE: Final = re.compile(r'(?im)(?:"command"\s*:|^\s*(?:command|cmd)\s*:\s*\S|^\s*\$\s+\S)')
EXIT_CODE_RE: Final = re.compile(
    r'(?i)(?:"exit_code"\s*:\s*|\bexit(?:[_ ]?(?:code|status))?\s*[:=]\s*)(-?\d+)\b'
)
# Runbooks and general docs don't carry this line; a recorded result must.
RESULT_RE: Final = re.compile(r'(?im)^\s*(?:-\s+)?"?result"?\s*:(.*)$')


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


def parse_strict_table(
    section: str,
    body: str,
    expected_headers: tuple[str, ...],
    expected_ids: tuple[str, ...] | None,
) -> tuple[dict[str, dict[str, str]], list[str]]:
    """Parse one markdown table with exact headers and fixed IDs."""
    lines = body.splitlines()
    tables: list[tuple[tuple[str, ...], list[list[str]]]] = []
    idx = 0
    while idx < len(lines):
        line = lines[idx].strip()
        if line.startswith("|") and line.endswith("|") and idx + 1 < len(lines):
            sep = lines[idx + 1].strip()
            if sep.startswith("|") and set(sep.replace("|", "").replace("-", "").replace(":", "").strip()) == set():
                headers = tuple(cell.strip() for cell in line.strip("|").split("|"))
                raw_rows: list[list[str]] = []
                idx += 2
                while idx < len(lines):
                    row_line = lines[idx].strip()
                    if not (row_line.startswith("|") and row_line.endswith("|")):
                        break
                    raw_rows.append([cell.strip() for cell in row_line.strip("|").split("|")])
                    idx += 1
                tables.append((headers, raw_rows))
                continue
        idx += 1

    if len(tables) != 1:
        return {}, [f"[table] '{section}' must contain exactly one table (found {len(tables)})"]

    headers, raw_rows = tables[0]
    if headers != expected_headers:
        return {}, [f"[table] '{section}' columns must be {expected_headers}, got {headers}"]
    if not raw_rows:
        return {}, [f"[table] '{section}' table has no rows"]

    issues: list[str] = []
    by_id: dict[str, dict[str, str]] = {}
    id_col = expected_headers[0]
    allowed_ids = set(expected_ids) if expected_ids is not None else None

    for row_num, cells in enumerate(raw_rows, start=1):
        if len(cells) != len(expected_headers):
            issues.append(f"[table] '{section}' row {row_num} has {len(cells)} cells, expected {len(expected_headers)}")
            continue
        row = dict(zip(expected_headers, cells))
        row_id = row[id_col].strip("` ")
        if not row_id:
            issues.append(f"[table] '{section}' row {row_num} has empty {id_col}")
            continue
        if row_id in by_id:
            issues.append(f"[table] '{section}' has duplicate {id_col} '{row_id}'")
            continue
        if allowed_ids is not None and row_id not in allowed_ids:
            issues.append(f"[table] '{section}' has unknown {id_col} '{row_id}'")
            continue
        by_id[row_id] = row

    if expected_ids is not None:
        for req_id in expected_ids:
            if req_id not in by_id:
                issues.append(f"[table] '{section}' is missing required {id_col} '{req_id}'")

    return by_id, issues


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


def resolve_local_link(report_path: Path, root: Path, raw_target: str) -> tuple[Path | None, str | None]:
    """Resolve a markdown link target relative to report_path inside root."""
    path_part = raw_target.split("#", 1)[0]
    if not path_part:
        return None, None
    if Path(path_part).is_absolute():
        return None, f"[link] absolute local link is not allowed: {raw_target}"
    base_dir = report_path.resolve().parent
    root_resolved = root.resolve()
    candidate = base_dir / path_part
    resolved = candidate.resolve()
    if not resolved.is_relative_to(root_resolved):
        return None, f"[link] local link escapes repository root: {raw_target}"
    # Reject symlinks anywhere along the repo-relative path.
    rel_parts = resolved.relative_to(root_resolved).parts
    cur = root_resolved
    for part in rel_parts:
        cur = cur / part
        if cur.is_symlink():
            return None, f"[link] symlink target is not allowed: {raw_target}"
    if not resolved.exists():
        return None, f"[link] broken local link: {raw_target}"
    return resolved, None


def is_nonempty_regular_file(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    try:
        return bool(path.read_text(encoding="utf-8").strip())
    except (OSError, UnicodeError):
        return False


def check_local_links(report_path: Path, root: Path, text: str) -> list[str]:
    issues: list[str] = []
    seen: set[str] = set()
    for _, raw_target in LINK_RE.findall(text):
        if raw_target.startswith(("http://", "https://", "mailto:", "#")):
            continue
        path_part = raw_target.split("#", 1)[0]
        if not path_part or path_part in seen:
            continue
        seen.add(path_part)
        resolved, err = resolve_local_link(report_path, root, raw_target)
        if err is not None:
            issues.append(err)
        elif resolved is not None and resolved.is_file() and not is_nonempty_regular_file(resolved):
            issues.append(f"[link] linked file is empty or unreadable: {raw_target}")
    return issues


def extract_links(cell: str) -> list[str]:
    return [target for _, target in LINK_RE.findall(cell)]


def records_passing_result(path: Path) -> bool:
    """True when the file has at least one result line and every one says PASS."""
    results = RESULT_RE.findall(path.read_text(encoding="utf-8"))
    return bool(results) and all(value.strip(' \t",') == "PASS" for value in results)


def find_evidence_files(
    cell: str,
    report_path: Path,
    root: Path,
    *,
    under_evidence_roots: bool = True,
) -> list[Path]:
    """Return non-empty files linked from cell; every linked evidence file must record a pass."""
    found: list[Path] = []
    root_resolved = root.resolve()
    allowed_dirs = tuple((root_resolved / rel).resolve() for rel in EVIDENCE_ROOTS)
    for target in extract_links(cell):
        if target.startswith(("http://", "https://", "mailto:", "#")):
            continue
        resolved, err = resolve_local_link(report_path, root_resolved, target)
        if err is not None or resolved is None or not is_nonempty_regular_file(resolved):
            continue
        if under_evidence_roots:
            if not any(resolved.is_relative_to(d) for d in allowed_dirs):
                continue
            if not records_passing_result(resolved):
                return []  # one failing file must not hide behind a passing one
        found.append(resolved)
    return found


def installed_receipt_problem(files: list[Path], manifests: dict[str, Path | None], root: Path) -> str:
    """Return why the installed-package receipt does not qualify this checkout, or ''."""
    if len(files) != 1 or files[0].suffix != ".json":
        return "link exactly one receipt written by check_installed.py"
    if None in manifests.values():
        return "the wired or wireless manifest is missing"
    try:
        commit = check_installed.check(files[0], manifests)
    except (EvidenceError, OSError, KeyError, TypeError, UnicodeError, ValueError, RecursionError) as exc:
        return f"the receipt failed check_installed.py ({exc})"

    def git(*args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, check=False)

    if git("merge-base", "--is-ancestor", commit, "HEAD").returncode:
        return f"the qualified commit {commit} is not in this checkout's history"
    changed = git("diff", "--name-only", "--no-renames", "-z", commit)
    others = [name for name in changed.stdout.split("\0") if name and not name.startswith(AFTER_QUALIFICATION)]
    if changed.returncode or others:
        return f"changed since the qualified commit: {', '.join(others[:5]) or 'unknown'}"
    return ""


def find_issue_comment_links(cell: str) -> list[str]:
    return [target for target in extract_links(cell) if ISSUE_COMMENT_RE.match(target)]


def evidence_has_commands_and_exits(path: Path) -> bool:
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeError):
        return False
    codes = EXIT_CODE_RE.findall(text)
    return bool(CMD_RE.search(text) and codes and all(int(code) == 0 for code in codes))


def check_report(report_path: Path, root: Path | None = None) -> tuple[list[str], list[str]]:
    """Return (failures, items a person must confirm). Empty failures means v1.0 is ready."""
    if not report_path.is_file():
        return [f"[report] readiness report not found: {report_path}"], []

    report_resolved = report_path.resolve()
    if root is None:
        root = report_resolved.parents[1] if report_resolved.parent.name == "docs" else report_resolved.parent
    root = root.resolve()

    raw_text = report_resolved.read_text(encoding="utf-8")
    failures: list[str] = []
    to_confirm: list[str] = []

    def recorded_evidence(label: str, cell: str) -> list[Path]:
        files = find_evidence_files(cell, report_resolved, root, under_evidence_roots=True)
        if files and label in INSTALLED_RECEIPT_IDS:
            manifests = {"wired": wired_path, "wireless": wireless_path}
            if problem := installed_receipt_problem(files, manifests, root):
                failures.append(f"[evidence] {label}: {problem}")
        to_confirm.extend(f"{label}: {path.relative_to(root)}" for path in files)
        return files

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

    for name in STATUS_LINE_SECTIONS:
        found = SECTION_STATUS_RE.findall(sections.get(name, ""))
        if found != ["COMPLETE"]:
            failures.append(f"[evidence] '{name}' status is '{', '.join(found) or 'MISSING'}' (must be COMPLETE)")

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

    has_reduced_scope = False

    # 8. Target qualification (fixed IDs + evidence files under docs/qualification or docs/evidence).
    if "Target qualification" in sections:
        rows, errs = parse_strict_table(
            "Target qualification", sections["Target qualification"], TARGET_QUAL_HEADERS, TARGET_QUAL_IDS
        )
        failures.extend(errs)
        for item_id, row in rows.items():
            st = row["Status"].strip("` ")
            ev = row["Evidence"]
            if st == "QUALIFIED":
                if not recorded_evidence(item_id, ev):
                    failures.append(
                        f"[evidence] Target qualification '{item_id}': QUALIFIED requires a non-empty evidence file "
                        "under docs/qualification/ or docs/evidence/ with result: PASS"
                    )
            elif st == "OWNER-SIGNED-REDUCED-SCOPE":
                has_reduced_scope = True
                comments = find_issue_comment_links(ev)
                if not comments:
                    failures.append(
                        f"[sign-off] Target qualification '{item_id}': OWNER-SIGNED-REDUCED-SCOPE requires an owner "
                        "GitHub issue comment link (#issuecomment-<id>)"
                    )
                else:
                    to_confirm.extend(f"Target qualification '{item_id}': {u}" for u in comments)
            else:
                failures.append(f"[evidence] Target qualification '{item_id}': status is '{st or 'EMPTY'}'")

    # 9. Security review (fixed IDs).
    if "Security review" in sections:
        rows, errs = parse_strict_table(
            "Security review", sections["Security review"], SECURITY_HEADERS, SECURITY_IDS
        )
        failures.extend(errs)
        for item_id, row in rows.items():
            st = row["Status"].strip("` ")
            ev = row["Evidence"]
            if st not in {"COMPLETE", "RESOLVED"}:
                failures.append(f"[evidence] Security review '{item_id}': status is '{st or 'EMPTY'}'")
                continue
            if item_id == "threat-model":
                if not find_evidence_files(ev, report_resolved, root, under_evidence_roots=False):
                    failures.append(f"[evidence] Security review '{item_id}': requires a non-empty local file link")
            else:
                comments = find_issue_comment_links(ev)
                ev_files = recorded_evidence(item_id, ev)
                if comments:
                    to_confirm.extend(f"Security review '{item_id}': {u}" for u in comments)
                elif not ev_files:
                    failures.append(
                        f"[evidence] Security review '{item_id}': requires an owner issue comment link "
                        "(#issuecomment-<id>) or a non-empty evidence file "
                        "under docs/qualification/ or docs/evidence/ with result: PASS"
                    )

    # 10. Package rollback (fixed IDs; live-jetson-rollback requires recorded evidence file).
    if "Package rollback" in sections:
        rows, errs = parse_strict_table(
            "Package rollback", sections["Package rollback"], ROLLBACK_HEADERS, ROLLBACK_IDS
        )
        failures.extend(errs)
        for item_id, row in rows.items():
            st = row["Status"].strip("` ")
            ev = row["Evidence"]
            if item_id == "live-jetson-rollback":
                if st != "QUALIFIED":
                    failures.append(f"[evidence] Package rollback '{item_id}': status is '{st or 'EMPTY'}'")
                elif not recorded_evidence(item_id, ev):
                    failures.append(
                        f"[evidence] Package rollback '{item_id}': QUALIFIED requires a non-empty evidence file "
                        "under docs/qualification/ or docs/evidence/ with result: PASS"
                    )
            else:
                if st != "COMPLETE":
                    failures.append(f"[evidence] Package rollback '{item_id}': status is '{st or 'EMPTY'}'")
                elif not find_evidence_files(ev, report_resolved, root, under_evidence_roots=False):
                    failures.append(f"[evidence] Package rollback '{item_id}': requires a non-empty local file link")

    # 11. Reduced-scope todos and owner sign-offs (fixed IDs).
    if "Reduced-scope todos and owner sign-offs" in sections:
        rows, errs = parse_strict_table(
            "Reduced-scope todos and owner sign-offs",
            sections["Reduced-scope todos and owner sign-offs"],
            REDUCED_SCOPE_HEADERS,
            REQUIRED_REDUCED_SCOPE_TODOS,
        )
        failures.extend(errs)
        for todo_id, row in rows.items():
            withdrawn = row["Withdrawn claims"].strip("` ")
            signoff = row["Owner sign-off"].strip("` ")
            ev = row["Evidence"]
            if withdrawn.lower() in PLACEHOLDER_VALUES:
                failures.append(f"[sign-off] todo {todo_id}: withdrawn claims must be named")
            if signoff == "FULL-PASS":
                if not recorded_evidence(f"Todo {todo_id}", ev):
                    failures.append(
                        f"[evidence] todo {todo_id}: FULL-PASS requires a non-empty evidence file "
                        "under docs/qualification/ or docs/evidence/ with result: PASS"
                    )
            elif SIGNOFF_RE.match(signoff):
                has_reduced_scope = True
                comments = find_issue_comment_links(ev)
                if not comments:
                    failures.append(
                        f"[sign-off] todo {todo_id}: SIGNED requires an owner GitHub issue comment link "
                        "(#issuecomment-<id>) in Evidence"
                    )
                else:
                    to_confirm.extend(f"Todo {todo_id}: {u}" for u in comments)
            else:
                failures.append(
                    f"[sign-off] todo {todo_id}: missing valid owner sign-off (found '{signoff or 'EMPTY'}')"
                )

    if has_reduced_scope and outcome == "full-pass":
        failures.append(
            "[status] release outcome cannot be 'full-pass' while reduced-scope owner sign-offs remain"
        )

    # 12. Out-of-scope items explicitly restated as not claimed.
    if "Out-of-scope items (not claimed)" in sections:
        lower_oos = sections["Out-of-scope items (not claimed)"].lower()
        for label, keywords in REQUIRED_OUT_OF_SCOPE_TOPICS:
            if not all(kw in lower_oos for kw in keywords):
                failures.append(f"[scope] out-of-scope section missing explicit disclaimer: {label}")

    # 13. Final verification wave (F1-F4) with evidence files recording commands and exit codes.
    if "Final verification wave (F1-F4)" in sections:
        rows, errs = parse_strict_table(
            "Final verification wave (F1-F4)",
            sections["Final verification wave (F1-F4)"],
            VERIFICATION_HEADERS,
            REQUIRED_VERIFICATION_GATES,
        )
        failures.extend(errs)
        for gate_id, row in rows.items():
            st = row["Status"].strip("` ")
            ev = row["Evidence"]
            if st != "APPROVED":
                failures.append(f"[verification] gate {gate_id}: status is '{st or 'EMPTY'}' (must be APPROVED)")
                continue
            ev_files = recorded_evidence(f"Gate {gate_id}", ev)
            if not ev_files:
                failures.append(
                    f"[verification] gate {gate_id}: APPROVED requires a non-empty evidence file "
                    "under docs/qualification/ or docs/evidence/ with result: PASS"
                )
            elif not all(evidence_has_commands_and_exits(p) for p in ev_files):
                failures.append(
                    f"[verification] gate {gate_id}: evidence file must record commands and exit codes, all 0"
                )

    # 14. Evidence index rows must each have a link.
    if "Evidence index" in sections:
        rows, errs = parse_strict_table(
            "Evidence index",
            sections["Evidence index"],
            ("Artifact / Area", "State", "Location / Tracker"),
            None,
        )
        failures.extend(errs)
        for label, row in rows.items():
            if not any(LINK_RE.search(v) for v in row.values()):
                failures.append(f"[link] Evidence index '{label}': row has no file or issue link")

    return failures, to_confirm


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, help="Path to docs/READINESS.md")
    parser.add_argument("--root", type=Path, default=None, help="Repository root (default: inferred from report path)")
    args = parser.parse_args(argv)

    failures, to_confirm = check_report(args.report, root=args.root)
    if to_confirm:
        print("Open and confirm each of these; only their format was checked:")
        for entry in to_confirm:
            print(f"  - {entry}")
    if failures:
        print(f"readiness-check: NOT READY ({len(failures)} blocking item(s))")
        for item in failures:
            print(f"  - {item}")
        return 1
    print("readiness-check: PASS v1.0 readiness report verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
