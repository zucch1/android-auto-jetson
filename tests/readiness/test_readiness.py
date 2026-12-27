#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for tools/readiness/check.py and docs/READINESS.md.

All fixture evidence, identifiers, and sign-offs in these tests are synthetic
and never represent live Jetson or phone qualification.
"""
from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CHECK_PY = ROOT / "tools/readiness/check.py"
REPO_REPORT = ROOT / "docs/READINESS.md"

sys.path.insert(0, str(ROOT / "tests/qualification"))
sys.path.insert(0, str(ROOT / "tools/qualification"))
sys.path.insert(0, str(ROOT / "tools/perf"))
sys.path.insert(0, str(ROOT / "tools/readiness"))

import check as readiness_check  # noqa: E402
from installed_fixture import receipt  # noqa: E402
import fixture as wired_fixture  # noqa: E402
import test_wireless as wireless_fixture  # noqa: E402

SYNTHETIC_SIGNOFF_URL = "https://github.com/zucch1/android-auto-jetson/issues/195#issuecomment-9990001"
SYNTHETIC_SECURITY_URL = "https://github.com/zucch1/android-auto-jetson/issues/194#issuecomment-9990002"


def run_checker(report: Path, *extra: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(CHECK_PY), str(report), *extra],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )


def render_complete_report(
    *,
    status: str = "READY (reduced-scope)",
    outcome: str = "owner-signed-reduced-scope",
    signoff_value: str = "SIGNED (owner, 2026-12-23)",
    signoff_evidence: str = f"[owner sign-off]({SYNTHETIC_SIGNOFF_URL})",
) -> str:
    target_rows = "\n".join(
        f"| `{item_id}` | Synthetic {item_id} | `QUALIFIED` | [evidence](evidence/{item_id}.md) |"
        for item_id in readiness_check.TARGET_QUAL_IDS
    )
    todo_rows = "\n".join(
        f"| `{tid}` | Synthetic todo {tid} | Synthetic withdrawn claim {tid} | `{signoff_value}` | {signoff_evidence} |"
        for tid in readiness_check.REQUIRED_REDUCED_SCOPE_TODOS
    )
    gate_rows = "\n".join(
        f"| `{gate}` | Synthetic {gate} | `APPROVED` | [receipt](evidence/{gate.lower()}.md) |"
        for gate in readiness_check.REQUIRED_VERIFICATION_GATES
    )
    return f"""# Synthetic v1.0 Readiness Report

- **Status:** `{status}`
- **Release outcome:** `{outcome}`
- **Wired manifest:** `docs/qualification/wired/wired.json`
- **Wireless manifest:** `docs/qualification/wireless/wireless.json`
- **Qualification directory:** `docs/qualification`

Synthetic fixture only.

## Capability gate

- **Status:** `COMPLETE`

See [docs/capability-gate.md](capability-gate.md).

## Wired evidence

- **Status:** `COMPLETE`

See [wired.json](qualification/wired/wired.json).

## Wireless evidence

- **Status:** `COMPLETE`

See [wireless.json](qualification/wireless/wireless.json).

## Target qualification

| ID | Area | Status | Evidence |
| --- | --- | --- | --- |
{target_rows}

## Security review

| ID | Item | Status | Evidence |
| --- | --- | --- | --- |
| `threat-model` | Threat model and hardening | `COMPLETE` | [SECURITY.md](../SECURITY.md) |
| `historical-key-counsel` | Counsel question on historical key | `RESOLVED` | [owner decision]({SYNTHETIC_SECURITY_URL}) |
| `local-key-cleanup` | Old local key cleanup | `RESOLVED` | [cleanup receipt](evidence/local-key-cleanup.md) |

## Package rollback

| ID | Item | Status | Evidence |
| --- | --- | --- | --- |
| `deb-package-build` | Debian package build | `COMPLETE` | [docs/debian-package.md](debian-package.md) |
| `deploy-rollback-tooling` | Deploy and rollback tooling | `COMPLETE` | [docs/deploy.md](deploy.md) |
| `live-jetson-rollback` | Live Jetson install and rollback | `QUALIFIED` | [rollback receipt](evidence/live-jetson-rollback.md) |

## Integration handoff

See [docs/INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md).

## Reduced-scope todos and owner sign-offs

| Todo | Scope summary | Withdrawn claims | Owner sign-off | Evidence |
| --- | --- | --- | --- | --- |
{todo_rows}

## Out-of-scope items (not claimed)

- No modification of `infotainment-plan` and no production UI, autostart, or settings integration.
- No claim of Google certification, official Android Auto SDK status, or road approval.
- No claim of physical microphone, voice, HFP call control, or physical touch qualification.
- No phone-hosted hotspot or Wi-Fi Direct / P2P wireless transport.
- No fabricated vehicle sensor values or high-rate audio/video over D-Bus.
- No BSP, kernel, or device-tree update inside the application package.
- No claim of physical HDMI audio audibility or physical A/V sync.

## Known limitations

- Software-endpoint A/V measurements only ([SECURITY.md](../SECURITY.md)).

## Follow-ups

- Future work tracked in [#196](https://github.com/zucch1/android-auto-jetson/issues/196) is not claimed for v1.0.

## Final verification wave (F1-F4)

| Gate | Scope | Status | Evidence |
| --- | --- | --- | --- |
{gate_rows}

## Evidence index

| Artifact / Area | State | Location / Tracker |
| --- | --- | --- |
| Capability gate | Qualified | [docs/capability-gate.md](capability-gate.md) |
| Wired evidence | Qualified | [wired.json](qualification/wired/wired.json) |
| Wireless evidence | Qualified | [wireless.json](qualification/wireless/wireless.json) |
"""


class ReadinessCheckerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._base_tmp = tempfile.TemporaryDirectory(prefix="aa-readiness-base-")
        cls.addClassCleanup(cls._base_tmp.cleanup)
        cls.base_root = Path(cls._base_tmp.name) / "repo"
        (cls.base_root / "docs/qualification/wired").mkdir(parents=True)
        (cls.base_root / "docs/qualification/wireless").mkdir(parents=True)
        (cls.base_root / "docs/evidence").mkdir(parents=True)

        for rel in (
            "SECURITY.md",
            "docs/capability-gate.md",
            "docs/debian-package.md",
            "docs/deploy.md",
            "docs/INTEGRATION-CONTRACT.md",
        ):
            target = cls.base_root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("# Synthetic doc stub\n", encoding="utf-8")

        for item_id in (*readiness_check.TARGET_QUAL_IDS, "live-jetson-rollback", "local-key-cleanup", "todo-full-pass"):
            (cls.base_root / f"docs/evidence/{item_id}.md").write_text(
                f"# Synthetic evidence for {item_id}\nresult: PASS\n", encoding="utf-8"
            )

        for gate in readiness_check.REQUIRED_VERIFICATION_GATES:
            (cls.base_root / f"docs/evidence/{gate.lower()}.md").write_text(
                f"# Synthetic {gate} verification\nresult: PASS\ncommand: ctest --preset host-dev\nexit_code: 0\n",
                encoding="utf-8",
            )

        wired_fixture.make_package(cls.base_root / "docs/qualification/wired")
        wireless_fixture.make_package(cls.base_root / "docs/qualification/wireless")
        paths = {mode: cls.base_root / f"docs/qualification/{mode}/{mode}.json"
                 for mode in ("wired", "wireless")}
        for label in ("installed-jetson-e2e", "live-jetson-rollback"):
            (cls.base_root / f"docs/evidence/{label}.md").write_text(json.dumps(receipt(paths), indent=2))
        (cls.base_root / "docs/READINESS.md").write_text(render_complete_report(), encoding="utf-8")

    def make_copy(self) -> Path:
        tmp = tempfile.TemporaryDirectory(prefix="aa-readiness-case-")
        self.addCleanup(tmp.cleanup)
        dst = Path(tmp.name) / "repo"
        shutil.copytree(self.base_root, dst)
        return dst

    def test_repo_readiness_report_currently_fails_with_plain_reasons(self) -> None:
        res = run_checker(REPO_REPORT)
        self.assertEqual(res.returncode, 1, f"expected nonzero exit today, got {res.returncode}\n{res.stdout}")
        out = res.stdout
        self.assertIn("NOT READY", out)
        # Committed draft must have valid structure, exact table schemas, valid links, and clean privacy.
        self.assertNotIn("[table]", out)
        self.assertNotIn("[link]", out)
        self.assertNotIn("[section]", out)
        self.assertNotIn("[scope]", out)
        self.assertNotIn("[privacy]", out)
        # Must plainly list missing evidence, pending sign-offs, and pending F1-F4.
        self.assertNotIn("wired qualification manifest", out)
        self.assertNotIn("wired manifest failed", out)
        self.assertNotIn("'Wired evidence' status", out)
        self.assertIn("wireless manifest failed check_wireless.py", out)
        # Sign-offs arrive one at a time: each todo is either signed (link printed) or listed as missing.
        for tid in readiness_check.REQUIRED_REDUCED_SCOPE_TODOS:
            missing = f"todo {tid}: missing valid owner sign-off" in out
            self.assertNotEqual(missing, f"Todo {tid}: https://" in out, tid)
        for gate in readiness_check.REQUIRED_VERIFICATION_GATES:
            self.assertIn(f"gate {gate}: status is 'PENDING'", out)

    def test_complete_fixture_passes_and_prints_signoff_links(self) -> None:
        repo = self.make_copy()
        res = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res.returncode, 0, f"expected PASS:\n{res.stdout}\n{res.stderr}")
        self.assertIn("PASS", res.stdout)
        self.assertIn(SYNTHETIC_SIGNOFF_URL, res.stdout)
        self.assertIn(SYNTHETIC_SECURITY_URL, res.stdout)
        self.assertIn("installed-jetson-e2e: docs/evidence/installed-jetson-e2e.md", res.stdout)

    def test_full_pass_consistency_and_evidence_enforced(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"

        # Signed reduced-scope todos cannot claim full-pass outcome.
        report.write_text(
            render_complete_report(status="READY", outcome="full-pass"),
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("cannot be 'full-pass'", res.stdout)

        # Bare FULL-PASS without an evidence file under docs/qualification/ or docs/evidence/ fails.
        report.write_text(
            render_complete_report(
                status="READY",
                outcome="full-pass",
                signoff_value="FULL-PASS",
                signoff_evidence="[docs/deploy.md](deploy.md)",
            ),
            encoding="utf-8",
        )
        res_bare = run_checker(report)
        self.assertEqual(res_bare.returncode, 1)
        self.assertIn("FULL-PASS requires a non-empty evidence file", res_bare.stdout)

        # FULL-PASS with non-empty evidence under docs/evidence/ passes.
        report.write_text(
            render_complete_report(
                status="READY",
                outcome="full-pass",
                signoff_value="FULL-PASS",
                signoff_evidence="[receipt](evidence/todo-full-pass.md)",
            ),
            encoding="utf-8",
        )
        res_ok = run_checker(report)
        self.assertEqual(res_ok.returncode, 0, res_ok.stdout)

    def test_removing_each_required_item_in_turn_blocks(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        original = report.read_text(encoding="utf-8")
        all_required_ids = (
            *readiness_check.TARGET_QUAL_IDS,
            *readiness_check.SECURITY_IDS,
            *readiness_check.ROLLBACK_IDS,
            *readiness_check.REQUIRED_REDUCED_SCOPE_TODOS,
            *readiness_check.REQUIRED_VERIFICATION_GATES,
        )
        for item_id in all_required_ids:
            with self.subTest(removed_id=item_id):
                lines = [line for line in original.splitlines() if not line.startswith(f"| `{item_id}` |")]
                self.assertLess(len(lines), len(original.splitlines()), f"did not find row for {item_id}")
                report.write_text("\n".join(lines) + "\n", encoding="utf-8")
                res = run_checker(report)
                self.assertEqual(res.returncode, 1, f"removing {item_id} must block")
                self.assertIn(f"missing required", res.stdout)
                self.assertIn(item_id, res.stdout)

    def test_misspelled_header_and_unknown_or_duplicate_rows_block(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        original = report.read_text(encoding="utf-8")

        # Misspelled 'Status' header with a FAILED row must block.
        bad_header = original.replace("| ID | Area | Status | Evidence |", "| ID | Area | Stauts | Evidence |", 1)
        bad_header = bad_header.replace("| `gpu-zero-copy` | Synthetic gpu-zero-copy | `QUALIFIED` |",
                                        "| `gpu-zero-copy` | Synthetic gpu-zero-copy | `FAILED` |", 1)
        report.write_text(bad_header, encoding="utf-8")
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("columns must be", res.stdout)

        # Duplicate ID must block.
        dup_line = "| `gpu-zero-copy` | Synthetic gpu-zero-copy | `QUALIFIED` | [evidence](evidence/gpu-zero-copy.md) |"
        report.write_text(original.replace(dup_line, dup_line + "\n" + dup_line, 1), encoding="utf-8")
        res_dup = run_checker(report)
        self.assertEqual(res_dup.returncode, 1)
        self.assertIn("duplicate ID 'gpu-zero-copy'", res_dup.stdout)

        # Unknown ID must block.
        extra_line = "| `unknown-extra` | Extra | `QUALIFIED` | [evidence](evidence/gpu-zero-copy.md) |"
        report.write_text(original.replace(dup_line, dup_line + "\n" + extra_line, 1), encoding="utf-8")
        res_unk = run_checker(report)
        self.assertEqual(res_unk.returncode, 1)
        self.assertIn("unknown ID 'unknown-extra'", res_unk.stdout)

    def test_empty_linked_file_and_general_doc_as_evidence_block(self) -> None:
        # 1. Truncating a linked file (docs/deploy.md) to zero bytes blocks.
        repo = self.make_copy()
        (repo / "docs/deploy.md").write_text("", encoding="utf-8")
        res = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res.returncode, 1)
        self.assertIn("linked file is empty", res.stdout)

        # 2. Pointing a qualification item at a general doc (docs/deploy.md) instead of docs/evidence/ blocks.
        repo2 = self.make_copy()
        report2 = repo2 / "docs/READINESS.md"
        report2.write_text(
            report2.read_text(encoding="utf-8").replace(
                "[evidence](evidence/installed-jetson-e2e.md)",
                "[docs/deploy.md](deploy.md)",
            ),
            encoding="utf-8",
        )
        res2 = run_checker(report2)
        self.assertEqual(res2.returncode, 1)
        self.assertIn("QUALIFIED requires a non-empty evidence file under docs/qualification/ or docs/evidence/",
                      res2.stdout)

        # 3. Pointing live-jetson-rollback at a general doc blocks.
        repo3 = self.make_copy()
        report3 = repo3 / "docs/READINESS.md"
        report3.write_text(
            report3.read_text(encoding="utf-8").replace(
                "[rollback receipt](evidence/live-jetson-rollback.md)",
                "[docs/deploy.md](deploy.md)",
            ),
            encoding="utf-8",
        )
        res3 = run_checker(report3)
        self.assertEqual(res3.returncode, 1)
        self.assertIn("live-jetson-rollback", res3.stdout)

    def test_bad_signoff_and_pending_f3_evidence_block(self) -> None:
        # 1. Bogus sign-off string or missing #issuecomment-<id> link blocks.
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        report.write_text(
            render_complete_report(
                signoff_value="SIGNED (owner, 2026-12-23, PENDING)",
                signoff_evidence="PENDING",
            ),
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("missing valid owner sign-off", res.stdout)

        # Valid SIGNED header but Evidence is PENDING (no #issuecomment-<id> link) blocks.
        report.write_text(
            render_complete_report(
                signoff_value="SIGNED (owner, 2026-12-23)",
                signoff_evidence="PENDING",
            ),
            encoding="utf-8",
        )
        res_no_url = run_checker(report)
        self.assertEqual(res_no_url.returncode, 1)
        self.assertIn("#issuecomment-<id>", res_no_url.stdout)

        # 2. F3 APPROVED with PENDING evidence blocks.
        repo2 = self.make_copy()
        report2 = repo2 / "docs/READINESS.md"
        report2.write_text(
            report2.read_text(encoding="utf-8").replace(
                "| `F3` | Synthetic F3 | `APPROVED` | [receipt](evidence/f3.md) |",
                "| `F3` | Synthetic F3 | `APPROVED` | PENDING |",
            ),
            encoding="utf-8",
        )
        res_f3 = run_checker(report2)
        self.assertEqual(res_f3.returncode, 1)
        self.assertIn("gate F3: APPROVED requires a non-empty evidence file", res_f3.stdout)

        # 3. F3 evidence file missing commands / exit codes blocks.
        repo3 = self.make_copy()
        (repo3 / "docs/evidence/f3.md").write_text("# F3 looks good\nresult: PASS\n", encoding="utf-8")
        res_f3_cmd = run_checker(repo3 / "docs/READINESS.md")
        self.assertEqual(res_f3_cmd.returncode, 1)
        self.assertIn("gate F3: evidence file must record commands and exit codes", res_f3_cmd.stdout)

    def test_evidence_must_record_a_pass(self) -> None:
        runbook = (ROOT / "docs/qualification/wired-live-qa.md").read_text(encoding="utf-8")
        installed_runbook = (ROOT / "docs/qualification/installed-runbook.md").read_text(encoding="utf-8")
        pending_installed = (ROOT / "docs/qualification/installed.json").read_text(encoding="utf-8")
        cases = {
            "bare pass": ("installed-jetson-e2e", "result: PASS\n"),
            "real runbook": ("installed-jetson-e2e", runbook),
            "installed runbook": ("installed-jetson-e2e", installed_runbook),
            "pending installed": ("installed-jetson-e2e", pending_installed),
            "failed result": ("installed-jetson-e2e", "result: FAIL, see notes\n"),
            "mixed results": ("installed-jetson-e2e", "result: PASS\nresult: FAIL, see notes\n"),
            "qualified pass": ("installed-jetson-e2e", "result: PASS except audio\n"),
            "failed command": ("f3", "result: PASS\ncommand: ctest --preset host-dev\nexit_code: 8\n"),
            "one failed command": ("f3", "result: PASS\ncommand: a\nexit_code: 0\ncommand: b\nexit_code: 1\n"),
        }
        for name, (item, content) in cases.items():
            with self.subTest(name):
                repo = self.make_copy()
                (repo / f"docs/evidence/{item}.md").write_text(content, encoding="utf-8")
                res = run_checker(repo / "docs/READINESS.md")
                self.assertEqual(res.returncode, 1, res.stdout)
                self.assertIn("NOT READY (1 blocking", res.stdout)

    def test_passing_evidence_does_not_hide_a_failing_file(self) -> None:
        cases = {
            "installed-jetson-e2e": "result: FAIL\n",
            "f3": "result: PASS\ncommand: ctest --preset host-dev\nexit_code: 8\n",
        }
        for item, content in cases.items():
            with self.subTest(item):
                repo = self.make_copy()
                (repo / "docs/evidence/second.md").write_text(content, encoding="utf-8")
                report = repo / "docs/READINESS.md"
                text = report.read_text(encoding="utf-8")
                link = f"(evidence/{item}.md)"
                self.assertIn(link, text)
                report.write_text(text.replace(link, f"{link}, [second](evidence/second.md)"), encoding="utf-8")
                res = run_checker(report)
                self.assertEqual(res.returncode, 1, res.stdout)
                self.assertIn("NOT READY (1 blocking", res.stdout)

    def test_installed_receipt_must_match_repo_head_commit(self) -> None:
        # Review item #10: tie readiness gate to the commit being released.
        repo = self.make_copy()
        subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(repo), "config", "user.email", "test@example.com"], check=True)
        subprocess.run(["git", "-C", str(repo), "config", "user.name", "Test"], check=True)
        (repo / "README.md").write_text("release\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
        subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "release"], check=True)
        head = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

        # Receipt has source_commit='1'*40 != head -> must fail readiness.
        res_mismatch = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res_mismatch.returncode, 1, res_mismatch.stdout)

        # Updating exports + installed receipt to match HEAD passes.
        for mode in ("wired", "wireless"):
            mpath = repo / f"docs/qualification/{mode}/{mode}.json"
            doc = json.loads(mpath.read_text(encoding="utf-8"))
            doc["provenance"]["dependency_versions"]["source_commit"] = head
            for key in (("perf_30m", "soak_2h") if mode == "wired" else ()):
                ppath = mpath.parent / doc[key]["path"]
                pdoc = json.loads(ppath.read_text(encoding="utf-8"))
                pdoc["provenance"]["dependency_versions"]["source_commit"] = head
                ppath.write_text(json.dumps(pdoc), encoding="utf-8")
                doc[key]["sha256"] = hashlib.sha256(ppath.read_bytes()).hexdigest()
            if mode == "wireless":
                for stage in ("perf_30m", "soak_2h"):
                    ppath = mpath.parent / doc["performance"][stage]["result"]["path"]
                    pdoc = json.loads(ppath.read_text(encoding="utf-8"))
                    pdoc["provenance"]["dependency_versions"]["source_commit"] = head
                    ppath.write_text(json.dumps(pdoc), encoding="utf-8")
                    doc["performance"][stage]["result"]["sha256"] = hashlib.sha256(ppath.read_bytes()).hexdigest()
            mpath.write_text(json.dumps(doc), encoding="utf-8")
        paths = {mode: repo / f"docs/qualification/{mode}/{mode}.json" for mode in ("wired", "wireless")}
        for label in ("installed-jetson-e2e", "live-jetson-rollback"):
            (repo / f"docs/evidence/{label}.md").write_text(
                json.dumps(receipt(paths, source_commit=head), indent=2), encoding="utf-8"
            )
        res_match = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res_match.returncode, 0, res_match.stdout)

    def test_section_status_must_be_complete(self) -> None:
        for name in readiness_check.STATUS_LINE_SECTIONS:
            heading = f"## {name}\n\n"
            good = heading + "- **Status:** `COMPLETE`\n"
            for bad in (heading, heading + "- **Status:** `FAILED`\n", good + "- **Status:** `PENDING`\n"):
                with self.subTest(section=name, bad=bad):
                    repo = self.make_copy()
                    report = repo / "docs/READINESS.md"
                    text = report.read_text(encoding="utf-8")
                    self.assertIn(good, text)
                    report.write_text(text.replace(good, bad), encoding="utf-8")
                    res = run_checker(report)
                    self.assertEqual(res.returncode, 1)
                    self.assertIn(f"'{name}' status is", res.stdout)

    def test_missing_evidence_manifests_fail(self) -> None:
        # 1. Missing wired manifest.
        repo = self.make_copy()
        (repo / "docs/qualification/wired/wired.json").unlink()
        res = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res.returncode, 1)
        self.assertIn("wired qualification manifest missing", res.stdout)

        # 2. Pending wireless manifest.
        repo2 = self.make_copy()
        wpath = repo2 / "docs/qualification/wireless/wireless.json"
        wdata = json.loads(wpath.read_text(encoding="utf-8"))
        wdata["status"] = "PENDING"
        wpath.write_text(json.dumps(wdata), encoding="utf-8")
        res2 = run_checker(repo2 / "docs/READINESS.md")
        self.assertEqual(res2.returncode, 1)
        self.assertIn("wireless manifest failed check_wireless.py", res2.stdout)

    def test_broken_and_escaping_links_fail(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        text = report.read_text(encoding="utf-8")
        report.write_text(
            text.replace("[docs/deploy.md](deploy.md)", "[docs/missing.md](does-not-exist.md)", 1),
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("[link] broken local link: does-not-exist.md", res.stdout)

        report.write_text(
            text.replace("[docs/deploy.md](deploy.md)", "[escape](../../../../etc/passwd)", 1),
            encoding="utf-8",
        )
        res2 = run_checker(report)
        self.assertEqual(res2.returncode, 1)
        self.assertIn("escapes repository root", res2.stdout)

    def test_missing_out_of_scope_fails(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        lines = [line for line in report.read_text(encoding="utf-8").splitlines() if "Google certification" not in line]
        report.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("[scope]", res.stdout)

    def test_privacy_violation_fails_without_echoing_identifier(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        synthetic_mac = "02:11:22:33:44:55"
        report.write_text(
            report.read_text(encoding="utf-8") + f"\nSynthetic leak {synthetic_mac}\n",
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("[privacy]", res.stdout)
        self.assertNotIn(synthetic_mac, res.stdout)
        self.assertNotIn(synthetic_mac, res.stderr)

    def test_cli_usage_error_exits_2(self) -> None:
        res = subprocess.run(
            [sys.executable, "-B", str(CHECK_PY)],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        self.assertEqual(res.returncode, 2)


if __name__ == "__main__":
    unittest.main()
