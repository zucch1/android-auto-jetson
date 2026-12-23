#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Prepare a manual SemVer release: version, changelog, artifacts, provenance diff, and evidence."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import difflib
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Any, Final

ROOT: Final = Path(__file__).resolve().parents[2]
SEMVER_RE: Final = re.compile(r"^(?:0|[1-9]\d*)\.(?:0|[1-9]\d*)\.(?:0|[1-9]\d*)$")
PLAIN_TAG_RE: Final = re.compile(r"^v((?:0|[1-9]\d*)\.(?:0|[1-9]\d*)\.(?:0|[1-9]\d*))$")
DEB_NAME: Final = "android-auto-receiver"
ARCHITECTURES: Final = ("arm64", "amd64")
PRE_RELEASE_BASELINE_DEB: Final = "0.0.0+git999999999.gffffffffffff"

REQUIRED_INPUTS: Final = (
    "deps/manifest.json",
    "deps/manifest.lock",
    "third_party/provenance/inventory.json",
    "third_party/compat-credentials/README.md",
    "PROVENANCE.md",
    "THIRD_PARTY_NOTICES.md",
    "tools/deps/check_manifest.py",
    "tools/provenance/check.py",
    "tools/provenance/inventory.py",
    "tools/packaging/build-deb.py",
    "tools/qualification/check_wired.py",
    "tools/qualification/check_wireless.py",
    "tools/qualification/check_privacy.py",
    "docs/qualification",
)

DEB_PAYLOAD_BINARIES: Final = (
    "usr/bin/aa-wireless-receiver",
    "usr/bin/aa-wired-receiver",
    "usr/bin/aa-wired-enrol",
    "usr/bin/aa-dummy-display",
    "usr/bin/aa-decode-probe",
    "usr/bin/aa-usb-aoa-probe",
    "usr/bin/aa-ipc-bench",
    "usr/libexec/aa-system-helper",
)

DEB_PAYLOAD_LIBRARIES: Final = (
    "usr/lib/android-auto-receiver/libaasdk.so.*",
    "usr/lib/android-auto-receiver/libaap_protobuf.so.*",
    "usr/lib/android-auto-receiver/libaareceiver-consumer.a",
)


class ReleaseError(Exception):
    """Deterministic release-preparation failure."""

    def __init__(self, code: str, detail: str) -> None:
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


@dataclass(frozen=True, slots=True)
class CommandResult:
    returncode: int
    stdout: str
    stderr: str


def run_cmd(cmd: list[str], cwd: Path | None = None) -> CommandResult:
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)
    return CommandResult(proc.returncode, proc.stdout, proc.stderr)


def git(root: Path, *args: str) -> str:
    res = run_cmd(["git", "-C", str(root), *args])
    if res.returncode != 0:
        msg = (res.stderr or res.stdout).strip() or f"git {' '.join(args)} failed"
        raise ReleaseError("GIT_ERROR", msg)
    return res.stdout.strip()


def dpkg_validate_version(version: str) -> None:
    res = run_cmd(["dpkg", "--validate-version", version])
    if res.returncode != 0:
        raise ReleaseError("INVALID_DEB_VERSION", (res.stderr or res.stdout).strip() or version)


def dpkg_compare_versions(lhs: str, op: str, rhs: str) -> bool:
    res = run_cmd(["dpkg", "--compare-versions", lhs, op, rhs])
    if res.returncode not in (0, 1):
        raise ReleaseError("DPKG_ERROR", (res.stderr or res.stdout).strip())
    return res.returncode == 0


def current_deb_version(root: Path) -> str:
    """Match tools/packaging/build-deb.py:package_version() exactly."""
    tag = git(
        root,
        "describe",
        "--tags",
        "--long",
        "--always",
        "--match",
        "v[0-9]*.[0-9]*.[0-9]*",
        "--exclude",
        "*-*",
        "--abbrev=12",
    )
    match = re.fullmatch(r"v(\d+\.\d+\.\d+)-(\d+)-g([0-9a-f]+)", tag)
    if match:
        release, distance, commit = match.groups()
        return release if distance == "0" else f"{release}+git{distance}.g{commit}"
    if not re.fullmatch(r"[0-9a-f]+", tag):
        raise ReleaseError("INVALID_TAG", "expected a vMAJOR.MINOR.PATCH release tag")
    count = git(root, "rev-list", "--count", "HEAD")
    return f"0.0.0+git{count}.g{tag}"


def exact_head_release_tag(root: Path) -> str | None:
    tags = git(root, "tag", "--points-at", "HEAD").splitlines()
    plain = sorted(t for t in tags if PLAIN_TAG_RE.fullmatch(t))
    return plain[-1] if plain else None


def find_previous_release_tag(root: Path, exclude_tag: str | None = None) -> str | None:
    """Return the newest reachable plain vMAJOR.MINOR.PATCH tag before HEAD."""
    # --merged HEAD finds tags reachable from HEAD; sort by version descending.
    output = git(root, "tag", "--merged", "HEAD", "--sort=-v:refname")
    for raw in output.splitlines():
        tag = raw.strip()
        if not tag or not PLAIN_TAG_RE.fullmatch(tag):
            continue
        if exclude_tag is not None and tag == exclude_tag:
            continue
        return tag
    return None


def bump_patch(version: str) -> str:
    major, minor, patch = (int(part) for part in version.split("."))
    return f"{major}.{minor}.{patch + 1}"


def parse_version_arg(raw: str) -> str:
    candidate = raw[1:] if raw.startswith("v") else raw
    if not SEMVER_RE.fullmatch(candidate):
        raise ReleaseError(
            "INVALID_SEMVER",
            f"{raw!r} is not a plain SemVer release version (expected MAJOR.MINOR.PATCH; "
            "pre-release suffixes are ignored by tools/packaging/build-deb.py)",
        )
    return candidate


def check_clean_tree(root: Path) -> None:
    inside = run_cmd(["git", "-C", str(root), "rev-parse", "--is-inside-work-tree"])
    if inside.returncode != 0 or inside.stdout.strip() != "true":
        raise ReleaseError("NOT_A_GIT_REPO", str(root))
    head = run_cmd(["git", "-C", str(root), "rev-parse", "--verify", "HEAD"])
    if head.returncode != 0:
        raise ReleaseError("MISSING_HEAD", "repository has no commits")
    shallow = run_cmd(["git", "-C", str(root), "rev-parse", "--is-shallow-repository"])
    if shallow.returncode == 0 and shallow.stdout.strip() == "true":
        raise ReleaseError(
            "SHALLOW_CLONE",
            "shallow clone cannot determine release tags or full commit history; fetch full history and tags first",
        )
    status = git(root, "status", "--porcelain", "--untracked-files=normal")
    if status:
        lines = [line for line in status.splitlines() if line.strip()]
        preview = ", ".join(lines[:5])
        suffix = f" (+{len(lines) - 5} more)" if len(lines) > 5 else ""
        raise ReleaseError(
            "DIRTY_WORKTREE",
            f"working tree has uncommitted or untracked changes: {preview}{suffix}",
        )


def check_required_inputs(root: Path) -> None:
    missing = [rel for rel in REQUIRED_INPUTS if not (root / rel).exists()]
    if missing:
        raise ReleaseError("MISSING_INPUT", ", ".join(missing))


def resolve_version_and_range(
    root: Path, requested_version: str | None, previous_tag_override: str | None
) -> dict[str, Any]:
    head_sha = git(root, "rev-parse", "HEAD")
    head_short = git(root, "rev-parse", "--short=12", "HEAD")
    head_epoch = int(git(root, "show", "-s", "--format=%ct", "HEAD"))
    head_tag = exact_head_release_tag(root)
    deb_now = current_deb_version(root)

    if previous_tag_override is not None:
        if not PLAIN_TAG_RE.fullmatch(previous_tag_override):
            raise ReleaseError("INVALID_PREVIOUS_TAG", f"{previous_tag_override!r} is not vMAJOR.MINOR.PATCH")
        verify = run_cmd(["git", "-C", str(root), "rev-parse", "--verify", f"refs/tags/{previous_tag_override}"])
        if verify.returncode != 0:
            raise ReleaseError("MISSING_PREVIOUS_TAG", f"tag {previous_tag_override!r} does not exist")
        prev_tag = previous_tag_override
    else:
        prev_tag = find_previous_release_tag(root, exclude_tag=head_tag)

    if requested_version is not None:
        version = parse_version_arg(requested_version)
    elif head_tag is not None:
        version = head_tag[1:]
    elif prev_tag is not None:
        version = bump_patch(prev_tag[1:])
    else:
        version = "1.0.0"

    target_tag = f"v{version}"
    already_tagged = head_tag == target_tag

    dpkg_validate_version(version)
    dpkg_validate_version(deb_now)

    # Every release version must strictly upgrade from 0.0.0+git... packages.
    if not dpkg_compare_versions(version, "gt", PRE_RELEASE_BASELINE_DEB):
        raise ReleaseError(
            "VERSION_ORDERING",
            f"release version {version} does not sort newer than pre-release 0.0.0+git... packages",
        )
    if not already_tagged and not dpkg_compare_versions(version, "gt", deb_now):
        raise ReleaseError(
            "VERSION_ORDERING",
            f"release version {version} does not sort newer than current package version {deb_now}",
        )
    if prev_tag is not None:
        prev_ver = prev_tag[1:]
        if not dpkg_compare_versions(version, "gt", prev_ver):
            raise ReleaseError(
                "VERSION_ORDERING",
                f"release version {version} is not greater than previous release {prev_ver}",
            )

    return {
        "version": version,
        "tag": target_tag,
        "already_tagged_at_head": already_tagged,
        "previous_tag": prev_tag,
        "first_release": prev_tag is None,
        "head_commit": head_sha,
        "head_short": head_short,
        "source_date_epoch": head_epoch,
        "source_date_utc": datetime.fromtimestamp(head_epoch, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "current_deb_version": deb_now,
        "release_deb_version": version,
        "upgrades_from_pre_release_git": dpkg_compare_versions(version, "gt", PRE_RELEASE_BASELINE_DEB),
        "upgrades_from_current_deb": True if already_tagged else dpkg_compare_versions(version, "gt", deb_now),
    }


def collect_changelog(root: Path, previous_tag: str | None) -> dict[str, Any]:
    rev_range = f"{previous_tag}..HEAD" if previous_tag else "HEAD"
    raw = git(root, "log", "--first-parent", "--format=%h\t%cs\t%s", rev_range)
    entries: list[dict[str, str]] = []
    for line in raw.splitlines():
        if not line.strip():
            continue
        sha, date_str, subject = line.split("\t", 2)
        entries.append({"commit": sha, "date": date_str, "subject": subject})
    root_commit = git(root, "rev-list", "--max-parents=0", "HEAD").splitlines()[0]
    display_range = f"{previous_tag}..HEAD" if previous_tag else f"{root_commit[:12]}..HEAD (initial release)"
    return {
        "range": display_range,
        "commit_count": len(entries),
        "entries": entries,
    }


def collect_artifacts(root: Path, version: str, arch: str) -> dict[str, Any]:
    deb_rel = f"build/dist/{DEB_NAME}_{version}_{arch}.deb"
    sha_rel = f"{deb_rel}.sha256"
    deb_exists = (root / deb_rel).is_file()
    return {
        "package_name": DEB_NAME,
        "architecture": arch,
        "version": version,
        "primary_package": deb_rel,
        "primary_package_present": deb_exists,
        "checksum_file": sha_rel,
        "provenance_files": [
            "third_party/provenance/inventory.json",
            "PROVENANCE.md",
            "THIRD_PARTY_NOTICES.md",
        ],
        "deb_payload_binaries": list(DEB_PAYLOAD_BINARIES),
        "deb_payload_libraries": list(DEB_PAYLOAD_LIBRARIES),
        "build_command_hint": (
            f'SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)" '
            "cmake --preset host-release -DAA_ENABLE_DEB_PACKAGE=ON && "
            "cmake --build --preset host-release --target receiver-deb-binaries && "
            'stage="$(mktemp -d)" && '
            'DESTDIR="$stage" cmake --install build/host-release --prefix /usr '
            "--component receiver-deb --strip && "
            f'tools/packaging/build-deb.py "$stage" build/dist --arch {arch} && '
            'rm -r -- "$stage"'
        ),
    }


def check_deps_and_provenance(root: Path, archive: Path | None) -> dict[str, Any]:
    dep_cmd = [
        sys.executable,
        "-B",
        str(root / "tools/deps/check_manifest.py"),
        "--lock",
        str(root / "deps/manifest.lock"),
    ]
    if archive is not None:
        dep_cmd.extend(["--archive", str(archive)])
    dep_res = run_cmd(dep_cmd)
    if dep_res.returncode != 0:
        detail = (dep_res.stdout + dep_res.stderr).strip() or "dependency manifest check failed"
        raise ReleaseError("DEPENDENCY_CHECK_FAILED", detail)

    prov_res = run_cmd(
        [sys.executable, "-B", str(root / "tools/provenance/check.py"), "--root", str(root)]
    )
    if prov_res.returncode != 0:
        detail = (prov_res.stdout + prov_res.stderr).strip() or "provenance check failed"
        raise ReleaseError("PROVENANCE_CHECK_FAILED", detail)

    regen_res = run_cmd(
        [sys.executable, "-B", str(root / "tools/provenance/inventory.py"), str(root)]
    )
    if regen_res.returncode != 0:
        detail = (regen_res.stderr or regen_res.stdout).strip() or "inventory regeneration failed"
        raise ReleaseError("PROVENANCE_REGEN_FAILED", detail)

    committed_path = root / "third_party/provenance/inventory.json"
    committed_text = committed_path.read_text(encoding="utf-8")
    regenerated_text = regen_res.stdout

    diff_lines = list(
        difflib.unified_diff(
            committed_text.splitlines(keepends=True),
            regenerated_text.splitlines(keepends=True),
            fromfile="a/third_party/provenance/inventory.json",
            tofile="b/third_party/provenance/inventory.json",
        )
    )
    if diff_lines:
        raise ReleaseError(
            "PROVENANCE_INVENTORY_DRIFT",
            "regenerated inventory differs from committed third_party/provenance/inventory.json",
        )

    lock_doc = json.loads((root / "deps/manifest.lock").read_text(encoding="utf-8"))
    manifest_doc = json.loads((root / "deps/manifest.json").read_text(encoding="utf-8"))
    inv_doc = json.loads(regenerated_text)

    lock_commits = lock_doc.get("source_commits", {})
    inv_commits = {
        comp["name"]: comp["upstream_commit"] for comp in inv_doc.get("components", [])
    }
    manifest_commits = {
        name: entry.get("commit") for name, entry in manifest_doc.get("sources", {}).items()
    }
    for comp in ("aasdk", "oaa"):
        lc = lock_commits.get(comp)
        mc = manifest_commits.get(comp)
        ic = inv_commits.get(comp)
        if not lc or lc != mc or lc != ic:
            raise ReleaseError(
                "PROVENANCE_DEP_MISMATCH",
                f"{comp} commit mismatch: lock={lc!r}, manifest={mc!r}, provenance={ic!r}",
            )

    return {
        "dependency_check": dep_res.stdout.strip(),
        "provenance_check": prov_res.stdout.strip(),
        "pinned_commits": lock_commits,
        "inventory_diff": "".join(diff_lines),
        "inventory_diff_empty": len(diff_lines) == 0,
        "regenerated_inventory": regenerated_text,
    }


def evaluate_evidence_checklist(root: Path) -> dict[str, Any]:
    """Evaluate real qualification evidence and open pre-release items.

    Host/CI checks are explicitly separated and never reported as Jetson or phone
    qualification evidence.
    """
    qual_dir = root / "docs/qualification"
    items: list[dict[str, str]] = []

    # 1. Wired qualification evidence package (#188)
    wired_json = qual_dir / "wired.json"
    wired_md = qual_dir / "wired.md"
    if not wired_json.is_file():
        items.append({
            "id": "wired-qualification",
            "issue": "#188",
            "scope": "jetson+phone",
            "status": "MISSING",
            "detail": "docs/qualification/wired.json is absent (and wired.md is required alongside it)",
        })
    else:
        res = run_cmd([sys.executable, "-B", str(root / "tools/qualification/check_wired.py"), str(wired_json)])
        if res.returncode == 0 and wired_md.is_file():
            items.append({
                "id": "wired-qualification",
                "issue": "#188",
                "scope": "jetson+phone",
                "status": "VALID_FORMAT_UNBOUND",
                "detail": f"valid format, not bound to this commit ({res.stdout.strip()})",
            })
        else:
            reason = res.stdout.strip() or res.stderr.strip() or "check_wired.py failed"
            if not wired_md.is_file():
                reason += "; docs/qualification/wired.md missing"
            items.append({
                "id": "wired-qualification",
                "issue": "#188",
                "scope": "jetson+phone",
                "status": "MISSING",
                "detail": reason,
            })

    # 2. Wireless qualification evidence package (#187 / #186)
    wireless_json = qual_dir / "wireless.json"
    if not wireless_json.is_file():
        items.append({
            "id": "wireless-qualification",
            "issue": "#187 / #186",
            "scope": "jetson+phone",
            "status": "MISSING",
            "detail": "docs/qualification/wireless.json is absent",
        })
    else:
        raw_status = None
        try:
            raw_status = json.loads(wireless_json.read_text(encoding="utf-8")).get("status")
        except (OSError, json.JSONDecodeError):
            raw_status = None
        res = run_cmd([sys.executable, "-B", str(root / "tools/qualification/check_wireless.py"), str(wireless_json)])
        if res.returncode == 0:
            items.append({
                "id": "wireless-qualification",
                "issue": "#187 / #186",
                "scope": "jetson+phone",
                "status": "VALID_FORMAT_UNBOUND",
                "detail": f"valid format, not bound to this commit ({res.stdout.strip()})",
            })
        else:
            status_note = f"manifest status={raw_status!r}; " if raw_status else ""
            items.append({
                "id": "wireless-qualification",
                "issue": "#187 / #186",
                "scope": "jetson+phone",
                "status": "MISSING",
                "detail": f"{status_note}awaiting live #186 30m + 2h wireless soak evidence ({res.stdout.strip() or 'check_wireless.py failed'})",
            })

    # 3. Remaining v1.0 Jetson/phone readiness records (#196 / #191 / #195)
    readiness_doc = root / "docs/READINESS.md"
    items.append({
        "id": "installed-jetson-and-readiness",
        "issue": "#191 / #195 / #196",
        "scope": "jetson+phone",
        "status": "MANUAL_REVIEW" if readiness_doc.is_file() else "MISSING",
        "detail": (
            "docs/READINESS.md exists but has no automated checker; manual verification required"
            if readiness_doc.is_file()
            else "docs/READINESS.md absent; installed Jetson E2E (#191), GPU matrix (#85), "
            "higher video profiles (#79), and managed/audio/nav handoff (#269, #235, #430) "
            "qualification records are still tracked in #196"
        ),
    })

    # 4. Open pre-release governance/security items (#194)
    open_items = [
        {
            "id": "historical-key-counsel",
            "issue": "#194",
            "status": "OPEN",
            "detail": (
                "Counsel question on historical head-unit key in pre-Oct-10 Git history "
                "(57f4045ebf2a...; history not rewritten per 2026-12-22 owner decision; "
                "see third_party/compat-credentials/README.md and SECURITY.md)"
            ),
        },
        {
            "id": "old-local-key-copies-cleanup",
            "issue": "#194",
            "status": "OPEN",
            "detail": (
                "Confirm cleanup of all old local copies of the removed head-unit credential "
                "outside Git before any public release or tag"
            ),
        },
    ]

    # 5. Host/CI checks (explicitly NOT Jetson or phone qualification)
    privacy_res = run_cmd(
        [sys.executable, "-B", str(root / "tools/qualification/check_privacy.py"), str(qual_dir)]
    )
    host_checks = [
        {
            "id": "qualification-privacy-redaction",
            "scope": "host-only",
            "status": "PASS" if privacy_res.returncode == 0 else "FAIL",
            "detail": (privacy_res.stdout or privacy_res.stderr).strip(),
        }
    ]

    missing_count = sum(1 for item in items if item["status"] != "PRESENT")
    open_count = sum(1 for item in open_items if item["status"] == "OPEN")
    host_fail_count = sum(1 for item in host_checks if item["status"] != "PASS")
    ready = missing_count == 0 and open_count == 0 and host_fail_count == 0

    return {
        "note": (
            "Host and CI checks verify packaging, provenance, and redaction on the host only; "
            "they are NOT Jetson or phone qualification evidence."
        ),
        "qualification_evidence": items,
        "open_pre_release_items": open_items,
        "host_checks": host_checks,
        "missing_evidence_count": missing_count,
        "open_pre_release_count": open_count,
        "release_ready": ready,
    }


def render_release_notes(
    ver: dict[str, Any], changelog: dict[str, Any], artifacts: dict[str, Any],
    prov: dict[str, Any], evidence: dict[str, Any], limit: int
) -> str:
    lines: list[str] = [
        f"# Android Auto Receiver {ver['tag']}",
        "",
        f"- **Version:** `{ver['version']}` (Git tag `{ver['tag']}`)",
        f"- **Commit:** `{ver['head_commit']}` (`SOURCE_DATE_EPOCH={ver['source_date_epoch']}`)",
        f"- **Previous release:** `{ver['previous_tag']}`" if ver["previous_tag"] else "- **Previous release:** none (first release)",
        f"- **Debian package:** `{artifacts['primary_package']}` (upgrades from `{ver['current_deb_version']}`)",
        "",
        f"## Changelog ({changelog['range']}, {changelog['commit_count']} commits)",
        "",
    ]
    entries = changelog["entries"]
    shown = entries if limit <= 0 else entries[:limit]
    for entry in shown:
        lines.append(f"- `{entry['commit']}` ({entry['date']}) {entry['subject']}")
    if limit > 0 and len(entries) > limit:
        lines.append(f"- ... and {len(entries) - limit} earlier commits (pass `--changelog-limit 0` for the full list)")

    lines.extend([
        "",
        "## Pinned Dependencies",
        "",
    ])
    for name, sha in sorted(prov["pinned_commits"].items()):
        lines.append(f"- `{name}`: `{sha}`")

    lines.extend([
        "",
        "## Compatibility Evidence Status",
        "",
        f"> {evidence['note']}",
        "",
    ])
    for item in evidence["qualification_evidence"]:
        lines.append(f"- [{item['status']}] **{item['id']}** ({item['issue']}, {item['scope']}): {item['detail']}")
    for item in evidence["open_pre_release_items"]:
        lines.append(f"- [{item['status']}] **{item['id']}** ({item['issue']}): {item['detail']}")
    return "\n".join(lines) + "\n"


def render_text_report(
    mode: str,
    ver: dict[str, Any],
    changelog: dict[str, Any],
    artifacts: dict[str, Any],
    prov: dict[str, Any],
    evidence: dict[str, Any],
    limit: int,
) -> str:
    lines: list[str] = [
        f"=== Release Preparation ({mode}) ===",
        "",
        "1. Version & Tag",
        f"   release_version:        {ver['version']}",
        f"   git_tag:                {ver['tag']}"
        + (" (already at HEAD)" if ver["already_tagged_at_head"] else " (not yet created)"),
        f"   previous_tag:           {ver['previous_tag'] or 'none (first release)'}",
        f"   head_commit:            {ver['head_commit']}",
        f"   source_date_epoch:      {ver['source_date_epoch']} ({ver['source_date_utc']})",
        f"   current_deb_version:    {ver['current_deb_version']}",
        f"   release_deb_version:    {ver['release_deb_version']}",
        f"   upgrades_from_0_0_0:    {'yes (dpkg --compare-versions)' if ver['upgrades_from_pre_release_git'] else 'NO'}",
        "",
        f"2. Changelog ({changelog['range']}, {changelog['commit_count']} commits)",
    ]
    entries = changelog["entries"]
    shown = entries if limit <= 0 else entries[:limit]
    for entry in shown:
        lines.append(f"   - {entry['commit']} {entry['date']} {entry['subject']}")
    if limit > 0 and len(entries) > limit:
        lines.append(f"   ... ({len(entries) - limit} earlier commits omitted; pass --changelog-limit 0 for all)")

    pkg_state = "present" if artifacts["primary_package_present"] else "not-built-locally"
    lines.extend([
        "",
        "3. Package Artifact List",
        f"   primary_deb:            {artifacts['primary_package']} ({pkg_state})",
        f"   checksum_sidecar:       {artifacts['checksum_file']}",
        f"   provenance_artifacts:   {', '.join(artifacts['provenance_files'])}",
        f"   packaged_binaries ({len(artifacts['deb_payload_binaries'])}):  "
        + ", ".join(Path(p).name for p in artifacts["deb_payload_binaries"]),
        f"   packaged_libraries ({len(artifacts['deb_payload_libraries'])}): "
        + ", ".join(Path(p).name for p in artifacts["deb_payload_libraries"]),
        "",
        "4. Provenance Regeneration & Diff",
        f"   dependency_check:       {prov['dependency_check']}",
        f"   provenance_check:       {prov['provenance_check']}",
        "   pinned_commits:         "
        + ", ".join(f"{k}={v[:12]}" for k, v in sorted(prov["pinned_commits"].items())),
        "   provenance_diff:        "
        + ("none (regenerated inventory matches third_party/provenance/inventory.json)"
           if prov["inventory_diff_empty"] else "DIFF PRESENT"),
        "",
        "5. Required Evidence & Pre-Release Checklist",
        f"   NOTE: {evidence['note']}",
        "   Jetson / Phone Qualification Evidence:",
    ])
    for item in evidence["qualification_evidence"]:
        lines.append(f"   - [{item['status']}] {item['id']} ({item['issue']}): {item['detail']}")
    lines.append("   Open Pre-Release Governance Items:")
    for item in evidence["open_pre_release_items"]:
        lines.append(f"   - [{item['status']}] {item['id']} ({item['issue']}): {item['detail']}")
    lines.append("   Host-Only Checks (not Jetson/phone qualification):")
    for item in evidence["host_checks"]:
        lines.append(f"   - [{item['status']}] {item['id']} ({item['scope']}): {item['detail']}")

    readiness = "READY" if evidence["release_ready"] else (
        f"NOT READY ({evidence['missing_evidence_count']} missing evidence, "
        f"{evidence['open_pre_release_count']} open pre-release items)"
    )
    lines.extend([
        "",
        f"Readiness: {readiness}",
    ])
    if evidence["release_ready"]:
        lines.extend([
            "Manual actions (never run by this script):",
            f"   git tag -a {ver['tag']} -m \"Android Auto Receiver {ver['tag']}\" {ver['head_commit']}",
            f"   git push origin {ver['tag']}",
            f"   sha256sum {artifacts['primary_package']} > {artifacts['checksum_file']}",
        ])
    else:
        lines.append(
            "WARNING: NOT READY — do not tag or publish until all missing/unbound evidence "
            "and open pre-release items are resolved."
        )
    return "\n".join(lines) + "\n"


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--dry-run",
        action="store_true",
        help="emit version, changelog, artifacts, provenance diff, and evidence checklist without writing anything",
    )
    mode.add_argument(
        "--write",
        type=Path,
        metavar="DIR",
        help="write staged release-notes.md, provenance-inventory.json, and release-report.json into DIR (never tags or pushes)",
    )
    parser.add_argument("--version", help="target SemVer release version (MAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH)")
    parser.add_argument("--previous-tag", help="override previous vMAJOR.MINOR.PATCH tag for changelog range")
    parser.add_argument("--arch", choices=ARCHITECTURES, default="arm64", help="target Debian package architecture")
    parser.add_argument("--archive", type=Path, help="optional pre-staged GoogleTest archive to verify")
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root (default: checkout containing this script)")
    parser.add_argument("--changelog-limit", type=int, default=20, help="max changelog lines in text output (0 = all)")
    parser.add_argument("--strict-evidence", action="store_true", help="exit non-zero if qualification evidence is missing or pre-release items are open")
    parser.add_argument("--json", action="store_true", help="emit machine-readable JSON instead of text report")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    root = args.root.resolve()
    try:
        check_clean_tree(root)
        check_required_inputs(root)
        ver = resolve_version_and_range(root, args.version, args.previous_tag)
        changelog = collect_changelog(root, ver["previous_tag"])
        artifacts = collect_artifacts(root, ver["version"], args.arch)
        prov = check_deps_and_provenance(root, args.archive.resolve() if args.archive else None)
        evidence = evaluate_evidence_checklist(root)
    except ReleaseError as err:
        print(f"release-prepare: FAIL {err}", file=sys.stderr)
        return 1
    except (OSError, json.JSONDecodeError, ValueError) as err:
        print(f"release-prepare: FAIL UNEXPECTED_ERROR: {err}", file=sys.stderr)
        return 1

    payload = {
        "mode": "dry-run" if args.dry_run else "write",
        "version": ver,
        "changelog": changelog,
        "artifacts": artifacts,
        "provenance": {k: v for k, v in prov.items() if k != "regenerated_inventory"},
        "evidence": evidence,
    }

    if args.write is not None:
        out_dir = args.write.resolve()
        if out_dir == root or (out_dir.is_relative_to(root) and not out_dir.is_relative_to(root / "build")):
            print(
                f"release-prepare: FAIL UNSAFE_OUTPUT_DIR: --write directory {out_dir} "
                "must be outside the tracked tree or under build/",
                file=sys.stderr,
            )
            return 1
        out_dir.mkdir(parents=True, exist_ok=True)
        notes = render_release_notes(ver, changelog, artifacts, prov, evidence, limit=0)
        (out_dir / "release-notes.md").write_text(notes, encoding="utf-8")
        (out_dir / "provenance-inventory.json").write_text(prov["regenerated_inventory"], encoding="utf-8")
        (out_dir / "release-report.json").write_text(
            json.dumps(payload, indent=2, ensure_ascii=True) + "\n", encoding="utf-8"
        )

    if args.json:
        print(json.dumps(payload, indent=2, ensure_ascii=True))
    else:
        print(
            render_text_report(
                "dry-run" if args.dry_run else f"staged -> {args.write}",
                ver,
                changelog,
                artifacts,
                prov,
                evidence,
                limit=args.changelog_limit,
            ),
            end="",
        )

    if args.strict_evidence and not evidence["release_ready"]:
        print(
            "release-prepare: FAIL EVIDENCE_INCOMPLETE: missing qualification evidence or open pre-release items",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
