#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the manual release workflow and pinned dependency updates."""
from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PREPARE_SH = ROOT / "tools/release/prepare.sh"
PREPARE_PY = ROOT / "tools/release/prepare.py"
UPDATE_DEPS_PY = ROOT / "tools/release/update-deps.py"
BUILD_DEB_PY = ROOT / "tools/packaging/build-deb.py"

COPY_DIRS = (
    "deps",
    "docs/qualification",
    "third_party",
    "toolchains",
    "tools/deps",
    "tools/packaging",
    "tools/perf",
    "tools/provenance",
    "tools/qualification",
    "tools/release",
)
COPY_FILES = (
    "PROVENANCE.md",
    "THIRD_PARTY_NOTICES.md",
    "SECURITY.md",
)


def run(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)


def git_init_and_commit(repo: Path, message: str = "initial commit") -> None:
    for args in (
        ["git", "init", "-q"],
        ["git", "config", "user.name", "Release Test"],
        ["git", "config", "user.email", "release-test@example.invalid"],
        ["git", "add", "-A"],
        ["git", "commit", "-q", "-m", message],
    ):
        res = run(args, cwd=repo)
        if res.returncode != 0:
            raise RuntimeError(f"{' '.join(args)} failed: {res.stdout}{res.stderr}")


def make_scratch_repo(base: Path) -> Path:
    repo = base / "repo"
    repo.mkdir()
    for rel in COPY_DIRS:
        shutil.copytree(ROOT / rel, repo / rel)
    for rel in COPY_FILES:
        shutil.copy2(ROOT / rel, repo / rel)
    git_init_and_commit(repo, "feat: baseline release fixture")
    return repo


def load_build_deb_package_version(repo: Path) -> str:
    spec = importlib.util.spec_from_file_location("aa_test_build_deb", repo / "tools/packaging/build-deb.py")
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    # Stub imports that build-deb.py only uses during ELF packaging, not package_version().
    saved = {}
    for name in ("tools", "tools.mode", "tools.mode.mode", "tools.build", "tools.build.hardening", "tools.tls", "tools.tls.scan"):
        saved[name] = sys.modules.get(name)
    try:
        import types
        for pkg in ("tools", "tools.mode", "tools.build", "tools.tls"):
            sys.modules[pkg] = types.ModuleType(pkg)
        m_mode = types.ModuleType("tools.mode.mode")
        m_mode.IMAGES = {}  # type: ignore[attr-defined]
        sys.modules["tools.mode.mode"] = m_mode
        m_hard = types.ModuleType("tools.build.hardening")
        m_hard.check = lambda *_a, **_k: []  # type: ignore[attr-defined]
        m_hard.readelf = lambda *_a, **_k: ""  # type: ignore[attr-defined]
        sys.modules["tools.build.hardening"] = m_hard
        m_scan = types.ModuleType("tools.tls.scan")
        m_scan.rejection = lambda *_a, **_k: None  # type: ignore[attr-defined]
        sys.modules["tools.tls.scan"] = m_scan
        spec.loader.exec_module(mod)
        mod.ROOT = repo  # type: ignore[attr-defined]
        return str(mod.package_version())  # type: ignore[attr-defined]
    finally:
        for name, val in saved.items():
            if val is None:
                sys.modules.pop(name, None)
            else:
                sys.modules[name] = val


class ReleaseWorkflowTests(unittest.TestCase):
    def test_dry_run_clean_first_release_no_mutations(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            head_before = run(["git", "rev-parse", "HEAD"], cwd=repo).stdout.strip()

            res = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertEqual(res.returncode, 0, res.stderr)
            out = res.stdout
            self.assertIn("1. Version & Tag", out)
            self.assertIn("release_version:        1.0.0", out)
            self.assertIn("previous_tag:           none (first release)", out)
            self.assertIn("2. Changelog", out)
            self.assertIn("feat: baseline release fixture", out)
            self.assertIn("3. Package Artifact List", out)
            self.assertIn("build/dist/android-auto-receiver_1.0.0_arm64.deb", out)
            self.assertIn("4. Provenance Regeneration & Diff", out)
            self.assertIn("provenance_diff:        none", out)
            self.assertIn("5. Required Evidence & Pre-Release Checklist", out)
            self.assertIn("NOT Jetson or phone qualification", out)
            self.assertIn("[MISSING] wired-qualification", out)
            self.assertIn("[MISSING] wireless-qualification", out)
            self.assertIn("[OPEN] historical-key-counsel", out)
            self.assertIn("[OPEN] old-local-key-copies-cleanup", out)

            # Dry run must leave git state completely untouched.
            self.assertEqual(run(["git", "status", "--porcelain"], cwd=repo).stdout.strip(), "")
            self.assertEqual(run(["git", "tag"], cwd=repo).stdout.strip(), "")
            self.assertEqual(run(["git", "rev-parse", "HEAD"], cwd=repo).stdout.strip(), head_before)

            # Strict evidence mode must fail while evidence is missing or open.
            strict = run([str(PREPARE_SH), "--dry-run", "--strict-evidence", "--root", str(repo)])
            self.assertNotEqual(strict.returncode, 0)
            self.assertIn("EVIDENCE_INCOMPLETE", strict.stderr)

    def test_dry_run_fails_on_dirty_tree(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            (repo / "PROVENANCE.md").write_text("dirty\n", encoding="utf-8")
            res = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("DIRTY_WORKTREE", res.stderr)

            run(["git", "checkout", "--", "PROVENANCE.md"], cwd=repo)
            (repo / "untracked.txt").write_text("hi\n", encoding="utf-8")
            res2 = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("DIRTY_WORKTREE", res2.stderr)

    def test_dry_run_fails_on_missing_input(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            (repo / "deps/manifest.lock").unlink()
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "remove lock"], cwd=repo)
            res = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("MISSING_INPUT", res.stderr)
            self.assertIn("deps/manifest.lock", res.stderr)

    def test_dependency_sha_change_without_provenance_fails(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            fake_sha = "a" * 40
            old_oaa = "61eab61c5f9968154ff1a80faa8c0a427b208479"

            # Case 1: Only lock file changed -> check_manifest fails.
            lock_path = repo / "deps/manifest.lock"
            lock_doc = json.loads(lock_path.read_text(encoding="utf-8"))
            lock_doc["source_commits"]["oaa"] = fake_sha
            lock_path.write_text(json.dumps(lock_doc, indent=2) + "\n", encoding="utf-8")
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "bump lock only"], cwd=repo)

            res1 = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertNotEqual(res1.returncode, 0)
            self.assertIn("DEPENDENCY_CHECK_FAILED", res1.stderr)

            # Case 2: Update manifest.json, manifest.lock, AND check_manifest.py so
            # check_manifest.py passes, but leave provenance at the old SHA -> prepare.py
            # must still reject the mismatch against provenance.
            manifest_path = repo / "deps/manifest.json"
            manifest_path.write_text(
                manifest_path.read_text(encoding="utf-8").replace(old_oaa, fake_sha),
                encoding="utf-8",
            )
            lock_doc["manifest_sha256"] = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
            lock_path.write_text(json.dumps(lock_doc, indent=2) + "\n", encoding="utf-8")
            cm_path = repo / "tools/deps/check_manifest.py"
            cm_path.write_text(
                cm_path.read_text(encoding="utf-8").replace(old_oaa, fake_sha),
                encoding="utf-8",
            )
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "bump deps without provenance"], cwd=repo)

            res2 = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("PROVENANCE_DEP_MISMATCH", res2.stderr)

    def test_semver_versioning_deb_consistency_and_dpkg_ordering(self) -> None:
        # Direct dpkg --compare-versions checks for upgrade path from 0.0.0+git...
        comparisons = (
            ("1.0.0", "gt", "0.0.0+git175.g6fce7b151054"),
            ("0.1.0", "gt", "0.0.0+git999999.gffffffffffff"),
            ("1.0.0+git1.g0123456789ab", "gt", "1.0.0"),
            ("1.0.1", "gt", "1.0.0+git1.g0123456789ab"),
        )
        for lhs, op, rhs in comparisons:
            cmp = run(["dpkg", "--compare-versions", lhs, op, rhs])
            self.assertEqual(cmp.returncode, 0, f"expected {lhs} {op} {rhs}")

        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))

            # Untagged repo: prepare.py current_deb_version matches build-deb.py.
            res = run([str(PREPARE_SH), "--dry-run", "--json", "--root", str(repo)])
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(res.stdout)
            self.assertEqual(data["version"]["current_deb_version"], load_build_deb_package_version(repo))
            self.assertTrue(data["version"]["current_deb_version"].startswith("0.0.0+git"))

            # Pre-release tag must be ignored (consistent with build-deb.py).
            run(["git", "tag", "v1.0.0-rc1"], cwd=repo)
            res_rc = run([str(PREPARE_SH), "--dry-run", "--json", "--root", str(repo)])
            self.assertEqual(res_rc.returncode, 0, res_rc.stderr)
            data_rc = json.loads(res_rc.stdout)
            self.assertEqual(data_rc["version"]["current_deb_version"], load_build_deb_package_version(repo))
            self.assertTrue(data_rc["version"]["first_release"])

            # Reject 0.0.0 (does not upgrade from 0.0.0+git...) and reject pre-release target.
            bad_zero = run([str(PREPARE_SH), "--dry-run", "--version", "0.0.0", "--root", str(repo)])
            self.assertNotEqual(bad_zero.returncode, 0)
            self.assertIn("VERSION_ORDERING", bad_zero.stderr)

            bad_rc = run([str(PREPARE_SH), "--dry-run", "--version", "1.0.0-rc2", "--root", str(repo)])
            self.assertNotEqual(bad_rc.returncode, 0)
            self.assertIn("INVALID_SEMVER", bad_rc.stderr)

            # Tag v1.0.0, add a new commit, verify 1.0.0+git1... -> next release 1.0.1.
            run(["git", "tag", "-a", "v1.0.0", "-m", "v1.0.0"], cwd=repo)
            (repo / "NOTES.txt").write_text("post-1.0.0 change\n", encoding="utf-8")
            run(["git", "add", "NOTES.txt"], cwd=repo)
            run(["git", "commit", "-q", "-m", "fix: post-release fix"], cwd=repo)

            res_next = run([str(PREPARE_SH), "--dry-run", "--json", "--root", str(repo)])
            self.assertEqual(res_next.returncode, 0, res_next.stderr)
            data_next = json.loads(res_next.stdout)
            self.assertEqual(data_next["version"]["version"], "1.0.1")
            self.assertEqual(data_next["version"]["previous_tag"], "v1.0.0")
            self.assertEqual(data_next["version"]["current_deb_version"], load_build_deb_package_version(repo))
            self.assertTrue(data_next["version"]["current_deb_version"].startswith("1.0.0+git1.g"))
            self.assertEqual(data_next["changelog"]["commit_count"], 1)
            self.assertEqual(data_next["changelog"]["entries"][0]["subject"], "fix: post-release fix")

            # Downgrade version must be rejected.
            bad_down = run([str(PREPARE_SH), "--dry-run", "--version", "0.9.0", "--root", str(repo)])
            self.assertNotEqual(bad_down.returncode, 0)
            self.assertIn("VERSION_ORDERING", bad_down.stderr)

    def test_write_mode_and_unsafe_output_dir(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            bad = run([str(PREPARE_SH), "--write", str(repo / "docs"), "--root", str(repo)])
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("UNSAFE_OUTPUT_DIR", bad.stderr)

            out_dir = repo / "build/release-staging"
            ok = run([str(PREPARE_SH), "--write", str(out_dir), "--root", str(repo)])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            self.assertTrue((out_dir / "release-notes.md").is_file())
            self.assertTrue((out_dir / "provenance-inventory.json").is_file())
            self.assertTrue((out_dir / "release-report.json").is_file())
            self.assertEqual(run(["git", "tag"], cwd=repo).stdout.strip(), "")

    def test_update_deps_rejects_unpinned_refs(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            upstream = Path(tmp) / "upstream"
            upstream.mkdir()
            (upstream / "README.md").write_text("upstream\n", encoding="utf-8")
            git_init_and_commit(upstream)

            for bad_ref in ("main", "HEAD", "v1.0.0", "61eab61c", "A" * 40, "g" * 40):
                res = run([
                    sys.executable, "-B", str(UPDATE_DEPS_PY),
                    "--component", "oaa",
                    "--commit", bad_ref,
                    "--upstream-repo", str(upstream),
                    "--root", str(repo),
                    "--dry-run",
                ])
                self.assertNotEqual(res.returncode, 0, f"expected {bad_ref!r} to be rejected")
                self.assertIn("UNPINNED_COMMIT", res.stderr)

    def test_update_deps_oaa_dry_run_and_apply_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            tmp_path = Path(tmp)
            repo = make_scratch_repo(tmp_path)
            upstream = tmp_path / "upstream-oaa"
            (upstream / "oaa/test").mkdir(parents=True)
            (upstream / "research").mkdir(parents=True)
            (upstream / "LICENSE").write_text("MIT License\nCopyright (c) Test\n", encoding="utf-8")
            (upstream / "README.md").write_text("# Open Android Auto Test\n", encoding="utf-8")
            (upstream / "oaa/test/Sample.proto").write_text('syntax = "proto2";\nmessage Sample {}\n', encoding="utf-8")
            (upstream / "research/excluded.txt").write_text("must never be vendored\n", encoding="utf-8")
            git_init_and_commit(upstream, "synthetic oaa commit")
            new_sha = run(["git", "rev-parse", "HEAD"], cwd=upstream).stdout.strip()

            # Dry run must not modify anything.
            dry = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "oaa",
                "--commit", new_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--dry-run",
                "--json",
            ])
            self.assertEqual(dry.returncode, 0, dry.stderr)
            dry_data = json.loads(dry.stdout)
            self.assertEqual(dry_data["candidate"]["commit"], new_sha)
            self.assertEqual(run(["git", "status", "--porcelain"], cwd=repo).stdout.strip(), "")

            # Apply must update vendored subset, lock, manifest, provenance, and pass both gates.
            applied = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "oaa",
                "--commit", new_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
                "--json",
            ])
            self.assertEqual(applied.returncode, 0, applied.stderr)
            app_data = json.loads(applied.stdout)
            self.assertEqual(app_data["applied"]["extracted_files"], 3)
            new_dir = repo / "third_party/reference/open-android-auto" / new_sha
            self.assertTrue((new_dir / "oaa/test/Sample.proto").is_file())
            self.assertFalse((new_dir / "research/excluded.txt").exists())

            # Commit the updated scratch repo and verify prepare.sh --dry-run passes!
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "chore(deps): update oaa pin"], cwd=repo)
            prep = run([str(PREPARE_SH), "--dry-run", "--root", str(repo)])
            self.assertEqual(prep.returncode, 0, prep.stderr)
            self.assertIn(f"oaa={new_sha[:12]}", prep.stdout)

    def test_update_deps_aasdk_patch_conflict_rejected(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            tmp_path = Path(tmp)
            repo = make_scratch_repo(tmp_path)
            upstream = tmp_path / "upstream-aasdk"
            upstream.mkdir()
            (upstream / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\n", encoding="utf-8")
            git_init_and_commit(upstream, "incompatible aasdk")
            new_sha = run(["git", "rev-parse", "HEAD"], cwd=upstream).stdout.strip()

            dry = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "aasdk",
                "--commit", new_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--dry-run",
                "--json",
            ])
            self.assertEqual(dry.returncode, 0, dry.stderr)
            self.assertFalse(json.loads(dry.stdout)["patch_checks"]["aasdk-googletest.patch"]["applies_cleanly"])

            apply_res = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "aasdk",
                "--commit", new_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
            ])
            self.assertNotEqual(apply_res.returncode, 0)
            self.assertIn("PATCH_CONFLICT", apply_res.stderr)


if __name__ == "__main__":
    unittest.main()
