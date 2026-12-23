#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for tools/readiness/check.py and docs/READINESS.md.

All fixture evidence, identifiers, and sign-offs in these tests are synthetic
and never represent live Jetson or phone qualification.
"""
from __future__ import annotations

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

import fixture as wired_fixture  # noqa: E402
import test_wireless as wireless_fixture  # noqa: E402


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
    signoff_value: str = "SIGNED (Newton, 2026-12-23, synthetic-ref)",
) -> str:
    todo_rows = "\n".join(
        f"| `{tid}` | Synthetic todo {tid} | Synthetic withdrawn claim {tid} | `{signoff_value}` | "
        f"[docs/capability-gate.md](capability-gate.md) |"
        for tid in ("30", "31", "32", "34", "35", "36", "37", "38", "49")
    )
    return f"""# Synthetic v1.0 Readiness Report

- **Status:** `{status}`
- **Release outcome:** `{outcome}`
- **Wired manifest:** `docs/qualification/wired/wired.json`
- **Wireless manifest:** `docs/qualification/wireless/wireless.json`
- **Qualification directory:** `docs/qualification`

Synthetic fixture only.

## Capability gate

See [docs/capability-gate.md](capability-gate.md).

## Wired evidence

See [wired.json](qualification/wired/wired.json).

## Wireless evidence

See [wireless.json](qualification/wireless/wireless.json).

## Target qualification

| Area | Status | Evidence / Tracker |
| --- | --- | --- |
| Installed Jetson E2E | `QUALIFIED` | [docs/deploy.md](deploy.md) |
| Shipped video profile | `QUALIFIED` | [docs/video-pipeline.md](video-pipeline.md) |

## Security review

| Security / release item | Status | Evidence / Tracker |
| --- | --- | --- |
| Threat model and pre-tag checks | `COMPLETE` | [SECURITY.md](../SECURITY.md) |

## Package rollback

| Packaging / rollback item | Status | Evidence / Tracker |
| --- | --- | --- |
| Live Jetson install and rollback | `QUALIFIED` | [docs/deploy.md](deploy.md) |

## Integration handoff

See [docs/INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md).

## Reduced-scope todos and owner sign-offs

| Todo | Scope summary | Withdrawn claims | Owner sign-off | Reference |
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

| Gate | Scope | Status | Evidence / Reference |
| --- | --- | --- | --- |
| `F1` | Plan compliance audit | `APPROVED` | [docs/capability-gate.md](capability-gate.md) |
| `F2` | Code quality review | `APPROVED` | [SECURITY.md](../SECURITY.md) |
| `F3` | Real-device QA | `APPROVED` | [docs/deploy.md](deploy.md) |
| `F4` | Scope fidelity | `APPROVED` | [docs/INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md) |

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

        # Create stub target docs referenced by local links.
        for rel in (
            "SECURITY.md",
            "docs/capability-gate.md",
            "docs/deploy.md",
            "docs/video-pipeline.md",
            "docs/INTEGRATION-CONTRACT.md",
        ):
            target = cls.base_root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("# Synthetic stub\n", encoding="utf-8")

        wired_fixture.make_package(cls.base_root / "docs/qualification/wired")
        wireless_fixture.make_package(cls.base_root / "docs/qualification/wireless")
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
        # Committed draft must have valid structure, valid local links, and clean privacy.
        self.assertNotIn("[link]", out)
        self.assertNotIn("[section]", out)
        self.assertNotIn("[scope]", out)
        self.assertNotIn("[privacy]", out)
        # Must plainly list missing evidence, pending sign-offs, and pending F1-F4.
        self.assertIn("wired qualification manifest missing", out)
        self.assertIn("wireless manifest failed check_wireless.py", out)
        for tid in ("30", "31", "32", "34", "35", "36", "37", "38", "49"):
            self.assertIn(f"todo {tid}: missing valid owner sign-off", out)
        for gate in ("F1", "F2", "F3", "F4"):
            self.assertIn(f"gate {gate}: status is PENDING", out)

    def test_complete_fixture_passes(self) -> None:
        repo = self.make_copy()
        res = run_checker(repo / "docs/READINESS.md")
        self.assertEqual(res.returncode, 0, f"expected PASS:\n{res.stdout}\n{res.stderr}")
        self.assertIn("PASS", res.stdout)

    def test_full_pass_consistency_enforced(self) -> None:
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

        # When all todos are FULL-PASS, full-pass outcome succeeds.
        report.write_text(
            render_complete_report(status="READY", outcome="full-pass", signoff_value="FULL-PASS"),
            encoding="utf-8",
        )
        res_ok = run_checker(report)
        self.assertEqual(res_ok.returncode, 0, res_ok.stdout)

    def test_missing_evidence_fails(self) -> None:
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

        # 3. Pending target qualification row.
        repo3 = self.make_copy()
        report3 = repo3 / "docs/READINESS.md"
        report3.write_text(
            report3.read_text(encoding="utf-8").replace("| `QUALIFIED` |", "| `PENDING` |", 1),
            encoding="utf-8",
        )
        res3 = run_checker(report3)
        self.assertEqual(res3.returncode, 1)
        self.assertIn("Target qualification", res3.stdout)
        self.assertIn("PENDING", res3.stdout)

    def test_missing_signoff_fails(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        text = report.read_text(encoding="utf-8")
        report.write_text(
            text.replace(
                "| `34` | Synthetic todo 34 | Synthetic withdrawn claim 34 | `SIGNED (Newton, 2026-12-23, synthetic-ref)` |",
                "| `34` | Synthetic todo 34 | Synthetic withdrawn claim 34 | `PENDING` |",
            ),
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("todo 34: missing valid owner sign-off", res.stdout)

        # Missing required todo row altogether.
        lines = [line for line in text.splitlines() if not line.startswith("| `49` |")]
        report.write_text("\n".join(lines) + "\n", encoding="utf-8")
        res2 = run_checker(report)
        self.assertEqual(res2.returncode, 1)
        self.assertIn("missing required reduced-scope todo 49", res2.stdout)

    def test_broken_link_fails(self) -> None:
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

        # Path escaping repo root also fails.
        report.write_text(
            text.replace("[docs/deploy.md](deploy.md)", "[escape](../../../../etc/passwd)", 1),
            encoding="utf-8",
        )
        res2 = run_checker(report)
        self.assertEqual(res2.returncode, 1)
        self.assertIn("escapes repository root", res2.stdout)

    def test_missing_out_of_scope_and_pending_verification_fail(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        text = report.read_text(encoding="utf-8")
        lines = [line for line in text.splitlines() if "Google certification" not in line]
        report.write_text(
            "\n".join(lines).replace("| `F3` | Real-device QA | `APPROVED` |", "| `F3` | Real-device QA | `PENDING` |"),
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("[scope]", res.stdout)
        self.assertIn("gate F3: status is PENDING", res.stdout)

    def test_privacy_violation_fails_without_echoing_secret(self) -> None:
        repo = self.make_copy()
        report = repo / "docs/READINESS.md"
        secret_mac = "02:11:22:33:44:55"
        report.write_text(
            report.read_text(encoding="utf-8") + f"\nSynthetic leak {secret_mac}\n",
            encoding="utf-8",
        )
        res = run_checker(report)
        self.assertEqual(res.returncode, 1)
        self.assertIn("[privacy]", res.stdout)
        self.assertNotIn(secret_mac, res.stdout)
        self.assertNotIn(secret_mac, res.stderr)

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
