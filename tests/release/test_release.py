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
    "tools/tls",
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


def tree_snapshot(root: Path) -> dict[str, str]:
    """Return {rel_path: sha256} for all non-.git regular files in root."""
    snap: dict[str, str] = {}
    for path in sorted(root.rglob("*")):
        if ".git" in path.parts or not path.is_file():
            continue
        snap[path.relative_to(root).as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
    return snap


def blob_oid(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0" + data).hexdigest()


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
            self.assertIn("[VALID_FORMAT_UNBOUND] wired-qualification", out)
            self.assertIn("[MISSING] wireless-qualification", out)
            self.assertIn("[OPEN] historical-key-counsel", out)
            self.assertIn("[OPEN] old-local-key-copies-cleanup", out)
            self.assertIn("WARNING: NOT READY", out)
            self.assertNotIn("git tag -a", out)

            # Dry run must leave git state completely untouched.
            self.assertEqual(run(["git", "status", "--porcelain"], cwd=repo).stdout.strip(), "")
            self.assertEqual(run(["git", "tag"], cwd=repo).stdout.strip(), "")
            self.assertEqual(run(["git", "rev-parse", "HEAD"], cwd=repo).stdout.strip(), head_before)

            # Strict evidence mode must fail while evidence is missing or open.
            strict = run([str(PREPARE_SH), "--dry-run", "--strict-evidence", "--root", str(repo)])
            self.assertNotEqual(strict.returncode, 0)
            self.assertIn("EVIDENCE_INCOMPLETE", strict.stderr)

    def test_empty_readiness_doc_stays_manual_review_not_present(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            repo = make_scratch_repo(Path(tmp))
            (repo / "docs/READINESS.md").write_text("", encoding="utf-8")
            run(["git", "add", "docs/READINESS.md"], cwd=repo)
            run(["git", "commit", "-q", "-m", "add empty readiness doc"], cwd=repo)

            res = run([str(PREPARE_SH), "--dry-run", "--json", "--root", str(repo)])
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(res.stdout)
            by_id = {item["id"]: item for item in data["evidence"]["qualification_evidence"]}
            self.assertEqual(by_id["installed-jetson-and-readiness"]["status"], "MANUAL_REVIEW")
            self.assertFalse(data["evidence"]["release_ready"])

    def test_dry_run_fails_on_shallow_clone(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            tmp_path = Path(tmp)
            origin = make_scratch_repo(tmp_path)
            (origin / "EXTRA.txt").write_text("second commit\n", encoding="utf-8")
            run(["git", "add", "EXTRA.txt"], cwd=origin)
            run(["git", "commit", "-q", "-m", "second commit"], cwd=origin)

            shallow = tmp_path / "shallow"
            clone = run(["git", "clone", "--depth=1", f"file://{origin}", str(shallow)])
            self.assertEqual(clone.returncode, 0, clone.stderr)

            res = run([str(PREPARE_SH), "--dry-run", "--root", str(shallow)])
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("SHALLOW_CLONE", res.stderr)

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

            before = tree_snapshot(repo)
            apply_res = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "aasdk",
                "--commit", new_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
            ])
            self.assertNotEqual(apply_res.returncode, 0)
            self.assertEqual(tree_snapshot(repo), before)

    def test_update_deps_refuses_dirty_tree_and_oaa_failure_leaves_tree_identical(self) -> None:
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            tmp_path = Path(tmp)
            repo = make_scratch_repo(tmp_path)
            upstream = tmp_path / "upstream-oaa"
            (upstream / "oaa").mkdir(parents=True)
            (upstream / "LICENSE").write_text("MIT\n", encoding="utf-8")
            (upstream / "README.md").write_text("# OAA\n", encoding="utf-8")
            # Symlink inside included oaa/*.proto subset must fail extraction cleanly.
            (upstream / "oaa/bad.proto").symlink_to("LICENSE")
            git_init_and_commit(upstream, "bad symlink in oaa")
            bad_sha = run(["git", "rev-parse", "HEAD"], cwd=upstream).stdout.strip()

            before = tree_snapshot(repo)
            fail = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "oaa",
                "--commit", bad_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
            ])
            self.assertNotEqual(fail.returncode, 0)
            self.assertIn("UNSUPPORTED_OBJECT", fail.stderr)
            self.assertEqual(tree_snapshot(repo), before)

            # Dirty tree must be refused before doing any work.
            (repo / "PROVENANCE.md").write_text("dirty\n", encoding="utf-8")
            dirty = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "oaa",
                "--commit", bad_sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
            ])
            self.assertNotEqual(dirty.returncode, 0)
            self.assertIn("DIRTY_WORKTREE", dirty.stderr)

    def test_update_deps_aasdk_reapply_with_dotfile_sanitization_and_tls_patch_failure(self) -> None:
        """Exercise AASDK --apply with a synthetic upstream containing a dotfile and sanitized files."""
        with tempfile.TemporaryDirectory(prefix="aa-rel-") as tmp:
            tmp_path = Path(tmp)
            repo = make_scratch_repo(tmp_path)

            # Build a small synthetic upstream AASDK using the real CMakeLists.txt so
            # deps/patches/aasdk-googletest.patch applies cleanly, plus a dotfile and
            # synthetic (non-real) credential files.
            upstream = tmp_path / "upstream-aasdk"
            (upstream / "cert").mkdir(parents=True)
            (upstream / "src/Messenger").mkdir(parents=True)
            cmake_bytes = (repo / "third_party/aasdk/CMakeLists.txt").read_bytes()
            (upstream / "CMakeLists.txt").write_bytes(cmake_bytes)
            (upstream / ".gitignore").write_text("build/\n*.o\n", encoding="utf-8")

            syn_crt = b"SYNTHETIC-TEST-CERT-NOT-REAL\n"
            syn_key = b"SYNTHETIC-TEST-KEY-NOT-REAL\n"
            syn_readme_orig = b"# Upstream cert readme (synthetic)\n"
            syn_readme_san = b"# Sanitized cert readme (HU_KEY_PATH only)\n"
            syn_cryptor_orig = b"// SPDX-License-Identifier: GPL-3.0-or-later\nconst char* k = \"SYNTHETIC-EMBEDDED-KEY\";\n"
            syn_cryptor_san = b"// SPDX-License-Identifier: GPL-3.0-or-later\n// sanitized HU_KEY_PATH loader\n"

            (upstream / "cert/headunit.crt").write_bytes(syn_crt)
            (upstream / "cert/headunit.key").write_bytes(syn_key)
            (upstream / "cert/README.md").write_bytes(syn_readme_orig)
            (upstream / "src/Messenger/Cryptor.cpp").write_bytes(syn_cryptor_orig)
            git_init_and_commit(upstream, "synthetic aasdk")
            sha = run(["git", "rev-parse", "HEAD"], cwd=upstream).stdout.strip()
            tree_oid = run(["git", "rev-parse", f"{sha}^{{tree}}"], cwd=upstream).stdout.strip()
            ls_tree = subprocess.check_output(["git", "-C", str(upstream), "ls-tree", "-r", "-l", sha])
            archive = subprocess.check_output(["git", "-C", str(upstream), "archive", "--format=tar", sha])
            listing_sha = hashlib.sha256(ls_tree).hexdigest()
            archive_sha = hashlib.sha256(archive).hexdigest()

            # Point the scratch repo's vendored AASDK + provenance + TLS patch at this synthetic baseline.
            shutil.rmtree(repo / "third_party/aasdk")
            (repo / "third_party/aasdk/cert").mkdir(parents=True)
            (repo / "third_party/aasdk/src/Messenger").mkdir(parents=True)
            (repo / "third_party/aasdk/CMakeLists.txt").write_bytes(cmake_bytes)
            (repo / "third_party/aasdk/.gitignore").write_text("build/\n*.o\n", encoding="utf-8")
            (repo / "third_party/aasdk/cert/README.md").write_bytes(syn_readme_san)
            (repo / "third_party/aasdk/src/Messenger/Cryptor.cpp").write_bytes(syn_cryptor_san)
            (repo / "third_party/provenance/aasdk.ls-tree").write_bytes(ls_tree)

            # Update TLS patch recipe to target our synthetic sanitized Cryptor.cpp.
            tls_recipe = {
                "schema": "aa-locked-source-patch/1",
                "files": [
                    {
                        "path": "src/Messenger/Cryptor.cpp",
                        "original_sha256": hashlib.sha256(syn_cryptor_san).hexdigest(),
                        "replace": [
                            {"old": "HU_KEY_PATH loader", "new": "HU_KEY_PATH patched loader"}
                        ],
                    }
                ],
            }
            tls_patch_path = repo / "deps/patches/aasdk-tls-credentials.patch"
            tls_patch_path.write_text(json.dumps(tls_recipe, indent=2) + "\n", encoding="utf-8")
            tls_patch_sha = hashlib.sha256(tls_patch_path.read_bytes()).hexdigest()

            # Update inventory.py with the synthetic AASDK source + sanitization digests.
            inv_py = repo / "tools/provenance/inventory.py"
            inv_text = inv_py.read_text(encoding="utf-8")
            for old_s, new_s in (
                ("9bf6adf933665dee26532201719fac14a047ccf1", sha),
                ("19fbb172a1f7390e4f6618018029de8b7f10c3b0", tree_oid),
                ("9327631eeae914a72eee8aa59aa639d07ec655b7b2e1fd90a4aafd367fd4521a", listing_sha),
                ("45ad6cc4fd9fe202fa4e83c98bcc214f11b7332e", blob_oid(syn_crt)),
                ("85b5043a09b1ba9464f745e6917bdbaa2bc582fe48cb727a7787c1a832a773e4", hashlib.sha256(syn_crt).hexdigest()),
                ("c2b2666a80217d4c1d64d8a9fe85ac39a62016ce", blob_oid(syn_key)),
                ("9e837a172a1eef5b05cda9df9d086753639648a17f76c2c939bcbd094aa972f2", hashlib.sha256(syn_key).hexdigest()),
                ("429467a2d8b89609dd1e9029d24672832bc51a01", blob_oid(syn_readme_orig)),
                ("73f7d67eadd4619276d655a4597529e14c9be79d27994bfb2d2f67b27e3c3bcd", hashlib.sha256(syn_readme_orig).hexdigest()),
                ("0e19ca804e43a4dc42ba033f235ddcbd70f14c2c", blob_oid(syn_readme_san)),
                ("33b985853b7743f93aa57102ad2698eddb1ef9200284a71b0dd92c90da30ee2a", hashlib.sha256(syn_readme_san).hexdigest()),
                ("71c679ff32e1c457925a201beb4a17fd96d05bd2", blob_oid(syn_cryptor_orig)),
                ("af6d9f58d135229a0ef1de3a09caf59b32a3cf064c0198d4a82626ca2fc2be9d", hashlib.sha256(syn_cryptor_orig).hexdigest()),
                ("cce822d47b7ee11e8806478d7f10cd01aa3ee1b9", blob_oid(syn_cryptor_san)),
                ("6c895a8ea672225bb750ee6cc2d19add84fdc66f5f5fbe3393ef271372f7b4b7", hashlib.sha256(syn_cryptor_san).hexdigest()),
            ):
                inv_text = inv_text.replace(old_s, new_s)
            inv_py.write_text(inv_text, encoding="utf-8")

            # Update manifest.json, manifest.lock, check_manifest.py, and regenerate inventory.json.
            manifest_path = repo / "deps/manifest.json"
            m_text = manifest_path.read_text(encoding="utf-8")
            m_text = m_text.replace("9bf6adf933665dee26532201719fac14a047ccf1", sha)
            m_text = m_text.replace("78f570189bf504e7323b28cbfa5159b6f16d722a3c547ad3a0f9bdc12a9ca111", archive_sha)
            manifest_path.write_text(m_text, encoding="utf-8")
            lock_path = repo / "deps/manifest.lock"
            lock_doc = json.loads(lock_path.read_text(encoding="utf-8"))
            lock_doc["manifest_sha256"] = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
            lock_doc["source_commits"]["aasdk"] = sha
            lock_doc["tls_patch_sha256"] = tls_patch_sha
            lock_path.write_text(json.dumps(lock_doc, indent=2) + "\n", encoding="utf-8")

            cm_path = repo / "tools/deps/check_manifest.py"
            cm_text = cm_path.read_text(encoding="utf-8")
            for old_s, new_s in (
                ("9bf6adf933665dee26532201719fac14a047ccf1", sha),
                ("78f570189bf504e7323b28cbfa5159b6f16d722a3c547ad3a0f9bdc12a9ca111", archive_sha),
                ("1c0c02d505d07ccb8b5ce101523a676a6304e83f8cbe2ed25a71b332098448cf", tls_patch_sha),
            ):
                cm_text = cm_text.replace(old_s, new_s)
            cm_path.write_text(cm_text, encoding="utf-8")

            regen = subprocess.check_output([sys.executable, "-B", str(inv_py), str(repo)])
            (repo / "third_party/provenance/inventory.json").write_bytes(regen)
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "synthetic aasdk baseline"], cwd=repo)

            # 1. Successful re-apply of the same AASDK commit with dotfile + sanitized files.
            ok = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "aasdk",
                "--commit", sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
                "--json",
            ])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            self.assertTrue((repo / "third_party/aasdk/.gitignore").is_file())
            self.assertFalse((repo / "third_party/aasdk/gitignore").exists())
            self.assertFalse((repo / "third_party/aasdk/cert/headunit.crt").exists())
            self.assertFalse((repo / "third_party/aasdk/cert/headunit.key").exists())
            self.assertEqual((repo / "third_party/aasdk/src/Messenger/Cryptor.cpp").read_bytes(), syn_cryptor_san)
            self.assertEqual((repo / "third_party/aasdk/cert/README.md").read_bytes(), syn_readme_san)

            # 2. TLS patch failure must fail cleanly and leave the working tree byte-identical.
            tls_recipe["files"][0]["replace"][0]["old"] = "NONEXISTENT_TEXT"
            tls_patch_path.write_text(json.dumps(tls_recipe, indent=2) + "\n", encoding="utf-8")
            bad_tls_sha = hashlib.sha256(tls_patch_path.read_bytes()).hexdigest()
            lock_doc["tls_patch_sha256"] = bad_tls_sha
            lock_path.write_text(json.dumps(lock_doc, indent=2) + "\n", encoding="utf-8")
            cm_path.write_text(cm_path.read_text(encoding="utf-8").replace(tls_patch_sha, bad_tls_sha), encoding="utf-8")
            run(["git", "add", "-A"], cwd=repo)
            run(["git", "commit", "-q", "-m", "break tls patch"], cwd=repo)

            before_tls_fail = tree_snapshot(repo)
            tls_fail = run([
                sys.executable, "-B", str(UPDATE_DEPS_PY),
                "--component", "aasdk",
                "--commit", sha,
                "--upstream-repo", str(upstream),
                "--root", str(repo),
                "--apply",
            ])
            self.assertNotEqual(tls_fail.returncode, 0)
            self.assertIn("TLS_PATCH_CONFLICT", tls_fail.stderr)
            self.assertEqual(tree_snapshot(repo), before_tls_fail)


if __name__ == "__main__":
    unittest.main()
