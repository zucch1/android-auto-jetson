#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Update a pinned AASDK or OAA dependency from a local upstream Git checkout.

Never fetches from the network and never accepts unpinned refs (branches, tags,
HEAD, or abbreviated SHAs). Refuses a dirty working tree, builds and verifies
the entire candidate in a temporary directory (including dependency lock,
provenance, patches, and tools/tls/scan.py) before copying anything into the
working tree, and never writes upstream credential bytes to disk.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import io
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from typing import Any, Final

ROOT: Final = Path(__file__).resolve().parents[2]
COMMIT_RE: Final = re.compile(r"^[0-9a-f]{40}$")


class UpdateError(Exception):
    def __init__(self, code: str, detail: str) -> None:
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def blob_oid(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0" + data).hexdigest()


def run_cmd(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, cwd=cwd, capture_output=True, check=False)


def git_bytes(repo: Path, *args: str) -> bytes:
    proc = run_cmd(["git", "-C", str(repo), *args])
    if proc.returncode != 0:
        msg = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
        raise UpdateError("GIT_ERROR", msg or f"git {' '.join(args)} failed")
    return proc.stdout


def git_text(repo: Path, *args: str) -> str:
    return git_bytes(repo, *args).decode("utf-8").strip()


def validate_commit_pin(commit: str) -> str:
    if not COMMIT_RE.fullmatch(commit):
        raise UpdateError(
            "UNPINNED_COMMIT",
            f"{commit!r} is not a pinned 40-character lowercase hex commit SHA "
            "(branches, tags, HEAD, and short SHAs are rejected)",
        )
    return commit


def check_clean_tree(root: Path) -> None:
    inside = run_cmd(["git", "-C", str(root), "rev-parse", "--is-inside-work-tree"])
    if inside.returncode != 0 or inside.stdout.decode("utf-8", errors="replace").strip() != "true":
        raise UpdateError("NOT_A_GIT_REPO", str(root))
    status = git_text(root, "status", "--porcelain", "--untracked-files=normal")
    if status:
        lines = [line for line in status.splitlines() if line.strip()]
        preview = ", ".join(lines[:5])
        suffix = f" (+{len(lines) - 5} more)" if len(lines) > 5 else ""
        raise UpdateError(
            "DIRTY_WORKTREE",
            f"working tree has uncommitted or untracked changes: {preview}{suffix}",
        )


def load_upstream_sanitizations(root: Path) -> dict[str, Any]:
    """Load UPSTREAM_SANITIZED directly from tools/provenance/inventory.py."""
    inv_path = root / "tools/provenance/inventory.py"
    spec = importlib.util.spec_from_file_location("aa_provenance_inventory", inv_path)
    if spec is None or spec.loader is None:
        raise UpdateError("MISSING_PROVENANCE_TOOL", str(inv_path))
    mod = importlib.util.module_from_spec(spec)
    sys.modules["aa_provenance_inventory"] = mod
    try:
        spec.loader.exec_module(mod)
        return dict(mod.UPSTREAM_SANITIZED)
    finally:
        sys.modules.pop("aa_provenance_inventory", None)


def oaa_includes(rel_path: str) -> bool:
    return rel_path in ("LICENSE", "README.md") or (
        rel_path.startswith("oaa/") and rel_path.endswith(".proto")
    )


def normalize_tar_member_path(name: str) -> str:
    """Normalize a tar member path without stripping leading dots from dotfiles."""
    raw = PurePosixPath(name)
    if raw.is_absolute() or ".." in raw.parts:
        raise UpdateError("UNSAFE_ARCHIVE_PATH", name)
    parts = [p for p in raw.parts if p not in ("", ".")]
    return "/".join(parts)


def extract_tar_subset(
    archive_bytes: bytes,
    dest: Path,
    component: str,
    root: Path,
    sanitizations: dict[str, Any],
) -> int:
    """Extract only allowed regular files into dest; never write upstream credential bytes."""
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    count = 0
    seen_sanitized: set[str] = set()
    with tarfile.open(fileobj=io.BytesIO(archive_bytes), mode="r:") as tf:
        for member in tf.getmembers():
            rel = normalize_tar_member_path(member.name)
            if not rel or member.isdir():
                continue
            if component == "oaa":
                if not oaa_includes(rel):
                    continue
            if not member.isfile():
                raise UpdateError("UNSUPPORTED_OBJECT", f"{rel} (only regular files allowed)")
            stream = tf.extractfile(member)
            if stream is None:
                raise UpdateError("ARCHIVE_EXTRACT_FAILED", rel)
            with stream:
                upstream_data = stream.read()

            if component == "aasdk" and rel in sanitizations:
                san = sanitizations[rel]
                seen_sanitized.add(rel)
                if (
                    sha256_bytes(upstream_data) != san.original_sha256
                    or blob_oid(upstream_data) != san.original_git_blob_oid
                ):
                    raise UpdateError(
                        "SANITIZATION_UPSTREAM_CHANGED",
                        f"upstream {rel} changed from the sanctioned original digest; "
                        "manual re-sanitization and a new sanitization record are required",
                    )
                if san.resulting_sha256 is None:
                    # Sanctioned deletion (e.g. cert/headunit.crt, cert/headunit.key): never write.
                    continue
                current_sanitized = root / "third_party/aasdk" / rel
                if not current_sanitized.is_file():
                    raise UpdateError("MISSING_SANITIZED_FILE", str(current_sanitized))
                sanitized_bytes = current_sanitized.read_bytes()
                if (
                    sha256_bytes(sanitized_bytes) != san.resulting_sha256
                    or blob_oid(sanitized_bytes) != san.resulting_git_blob_oid
                ):
                    raise UpdateError(
                        "SANITIZATION_LOCAL_MISMATCH",
                        f"local sanitized file third_party/aasdk/{rel} does not match inventory.py",
                    )
                target = dest / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(sanitized_bytes)
                target.chmod(0o755 if (member.mode & 0o111) else 0o644)
                count += 1
                continue

            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(upstream_data)
            target.chmod(0o755 if (member.mode & 0o111) else 0o644)
            count += 1

    if component == "aasdk":
        missing_sanitized = set(sanitizations) - seen_sanitized
        if missing_sanitized:
            raise UpdateError(
                "SANITIZATION_UPSTREAM_CHANGED",
                f"upstream AASDK no longer contains sanctioned path(s): {', '.join(sorted(missing_sanitized))}",
            )
    return count


def run_aasdk_patch_checks(stage_root: Path) -> dict[str, Any]:
    """Run both aasdk-googletest.patch and aasdk-tls-credentials.patch against stage_root."""
    results: dict[str, Any] = {}
    cmake_src = stage_root / "third_party/aasdk/CMakeLists.txt"
    if not cmake_src.is_file():
        raise UpdateError("PATCH_CONFLICT", "staged third_party/aasdk/CMakeLists.txt is missing")

    with tempfile.TemporaryDirectory(prefix="aa-patch-check-") as ptmp:
        effective_cmake = Path(ptmp) / "effective-CMakeLists.txt"
        gpatch_proc = run_cmd(
            [
                "patch",
                "--batch",
                "--fuzz=0",
                "--posix",
                "--output",
                str(effective_cmake),
                "--input",
                str(stage_root / "deps/patches/aasdk-googletest.patch"),
                str(cmake_src),
            ]
        )
        gpatch_ok = gpatch_proc.returncode == 0
        results["aasdk-googletest.patch"] = {
            "applies_cleanly": gpatch_ok,
            "detail": (gpatch_proc.stdout + gpatch_proc.stderr).decode("utf-8", errors="replace").strip(),
        }

        if not gpatch_ok:
            results["aasdk-tls-credentials.patch"] = {
                "applies_cleanly": False,
                "detail": "skipped because aasdk-googletest.patch failed",
            }
            return results

        tls_script = (
            "import sys; from pathlib import Path; "
            "root = Path(sys.argv[1]); eff = Path(sys.argv[2]).read_bytes(); "
            "sys.path.insert(0, str(root / 'tools/deps')); "
            "import tls_patch; tls_patch.apply(root, eff); print('OK')"
        )
        tls_proc = run_cmd(
            [sys.executable, "-B", "-c", tls_script, str(stage_root), str(effective_cmake)]
        )
        results["aasdk-tls-credentials.patch"] = {
            "applies_cleanly": tls_proc.returncode == 0,
            "detail": (tls_proc.stdout + tls_proc.stderr).decode("utf-8", errors="replace").strip(),
        }
    return results


def replace_exact(path: Path, old: str, new: str, label: str) -> None:
    text = path.read_text(encoding="utf-8")
    if text.count(old) != 1:
        raise UpdateError("ANCHOR_UPDATE_FAILED", f"expected 1 occurrence of {label} in {path}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def prepare_stage_skeleton(root: Path, stage_root: Path, component: str) -> None:
    """Copy the minimal verified workspace needed to stage and validate a dependency update."""
    for rel in (
        "deps",
        "toolchains",
        "tools/deps",
        "tools/provenance",
        "tools/tls",
        "third_party/LICENSES",
        "third_party/provenance",
    ):
        shutil.copytree(root / rel, stage_root / rel)
    if (root / "third_party/compat-credentials").exists():
        shutil.copytree(root / "third_party/compat-credentials", stage_root / "third_party/compat-credentials")
    # Preserve the sibling vendored tree so provenance/check.py validates both components.
    if component == "aasdk":
        shutil.copytree(root / "third_party/reference", stage_root / "third_party/reference")
    else:
        shutil.copytree(root / "third_party/aasdk", stage_root / "third_party/aasdk")
    for rel in ("PROVENANCE.md", "THIRD_PARTY_NOTICES.md"):
        shutil.copy2(root / rel, stage_root / rel)


def stage_and_validate_candidate(
    root: Path,
    stage_root: Path,
    info: dict[str, Any],
    sanitizations: dict[str, Any],
) -> dict[str, Any]:
    """Build the complete candidate update inside stage_root and run all gates there."""
    component = info["component"]
    old_commit = info["current"]["commit"]
    old_archive_sha = info["current"]["archive_sha256"]
    cand = info["candidate"]
    new_commit = cand["commit"]
    new_tree = cand["tree"]
    new_archive_sha = cand["archive_sha256"]
    new_listing_sha = cand["listing_sha256"]

    prepare_stage_skeleton(root, stage_root, component)

    # 1. Extract candidate component into stage_root (sanitizing AASDK without writing keys).
    if component == "oaa":
        new_dest_rel = f"third_party/reference/open-android-auto/{new_commit}"
        ref_parent = stage_root / "third_party/reference/open-android-auto"
        if ref_parent.exists():
            shutil.rmtree(ref_parent)
        extracted = extract_tar_subset(
            info["archive_bytes"], stage_root / new_dest_rel, "oaa", root, sanitizations
        )
    else:
        new_dest_rel = "third_party/aasdk"
        extracted = extract_tar_subset(
            info["archive_bytes"], stage_root / new_dest_rel, "aasdk", root, sanitizations
        )

    # 2. For AASDK, require every patch to apply cleanly against stage_root.
    patch_checks: dict[str, Any] = {}
    if component == "aasdk":
        patch_checks = run_aasdk_patch_checks(stage_root)
        if not patch_checks["aasdk-googletest.patch"]["applies_cleanly"]:
            raise UpdateError(
                "PATCH_CONFLICT",
                "deps/patches/aasdk-googletest.patch does not apply cleanly to the candidate AASDK commit",
            )
        if not patch_checks["aasdk-tls-credentials.patch"]["applies_cleanly"]:
            raise UpdateError(
                "TLS_PATCH_CONFLICT",
                "deps/patches/aasdk-tls-credentials.patch does not apply cleanly to the candidate AASDK commit: "
                + patch_checks["aasdk-tls-credentials.patch"]["detail"],
            )

    # 3. Write upstream ls-tree listing in stage_root.
    (stage_root / "third_party/provenance" / f"{component}.ls-tree").write_bytes(info["ls_tree_bytes"])

    # 4. Update tools/provenance/inventory.py anchors in stage_root.
    inv_py = stage_root / "tools/provenance/inventory.py"
    inv_text = inv_py.read_text(encoding="utf-8")
    source_re = re.compile(
        rf"(Source\('{component}',\s*'[^']+',\s*)'[0-9a-f]{{40}}'(,\s*)'[0-9a-f]{{40}}'(,\s*)'[^']+'(,\s*)'[0-9a-f]{{64}}'(\))",
        re.MULTILINE,
    )
    updated_inv, count = source_re.subn(
        rf"\g<1>'{new_commit}'\g<2>'{new_tree}'\g<3>'{new_dest_rel}'\g<4>'{new_listing_sha}'\g<5>",
        inv_text,
        count=1,
    )
    if count != 1:
        raise UpdateError("ANCHOR_UPDATE_FAILED", f"could not update Source({component!r}) in {inv_py}")
    inv_py.write_text(updated_inv, encoding="utf-8")

    # 5. Update deps/manifest.json, deps/manifest.lock, and tools/deps/check_manifest.py in stage_root.
    manifest_path = stage_root / "deps/manifest.json"
    replace_exact(manifest_path, f'"commit": "{old_commit}"', f'"commit": "{new_commit}"', f"{component}.commit")
    replace_exact(
        manifest_path,
        f'"archive_sha256": "{old_archive_sha}"',
        f'"archive_sha256": "{new_archive_sha}"',
        f"{component}.archive_sha256",
    )
    new_manifest_sha = sha256_bytes(manifest_path.read_bytes())

    lock_path = stage_root / "deps/manifest.lock"
    lock_doc = json.loads(lock_path.read_text(encoding="utf-8"))
    lock_doc["manifest_sha256"] = new_manifest_sha
    lock_doc["source_commits"][component] = new_commit
    lock_path.write_text(json.dumps(lock_doc, indent=2, ensure_ascii=True) + "\n", encoding="utf-8")

    check_manifest_py = stage_root / "tools/deps/check_manifest.py"
    replace_exact(check_manifest_py, f"'{old_commit}'", f"'{new_commit}'", f"SOURCES.{component}.commit")
    replace_exact(
        check_manifest_py,
        f"'{old_archive_sha}'",
        f"'{new_archive_sha}'",
        f"SOURCES.{component}.archive_sha256",
    )

    # 6. Regenerate third_party/provenance/inventory.json inside stage_root.
    regen = run_cmd([sys.executable, "-B", str(stage_root / "tools/provenance/inventory.py"), str(stage_root)])
    if regen.returncode != 0:
        detail = (regen.stderr or regen.stdout).decode("utf-8", errors="replace").strip()
        raise UpdateError("PROVENANCE_REGEN_FAILED", detail)
    (stage_root / "third_party/provenance/inventory.json").write_bytes(regen.stdout)

    # 7. Run all three verifiers inside stage_root before touching the working tree.
    dep_check = run_cmd(
        [sys.executable, "-B", str(stage_root / "tools/deps/check_manifest.py"), "--lock", str(lock_path)]
    )
    if dep_check.returncode != 0:
        detail = (dep_check.stdout + dep_check.stderr).decode("utf-8", errors="replace").strip()
        raise UpdateError("POST_UPDATE_DEP_CHECK_FAILED", detail)

    prov_check = run_cmd(
        [sys.executable, "-B", str(stage_root / "tools/provenance/check.py"), "--root", str(stage_root)]
    )
    if prov_check.returncode != 0:
        detail = (prov_check.stdout + prov_check.stderr).decode("utf-8", errors="replace").strip()
        raise UpdateError("POST_UPDATE_PROVENANCE_FAILED", detail)

    tls_scan = run_cmd([sys.executable, "-B", str(stage_root / "tools/tls/scan.py"), str(stage_root)])
    if tls_scan.returncode != 0:
        detail = (tls_scan.stdout + tls_scan.stderr).decode("utf-8", errors="replace").strip()
        raise UpdateError("POST_UPDATE_TLS_SCAN_FAILED", detail)

    return {
        "extracted_files": extracted,
        "new_dest_rel": new_dest_rel,
        "manifest_sha256": new_manifest_sha,
        "patch_checks": patch_checks,
        "dependency_check": dep_check.stdout.decode("utf-8", errors="replace").strip(),
        "provenance_check": prov_check.stdout.decode("utf-8", errors="replace").strip(),
        "tls_scan": tls_scan.stdout.decode("utf-8", errors="replace").strip(),
    }


def copy_validated_stage_into_root(root: Path, stage_root: Path, component: str, old_commit: str, new_commit: str) -> None:
    """Copy already-verified candidate files from stage_root into root."""
    if component == "oaa":
        old_dest = root / "third_party/reference/open-android-auto" / old_commit
        new_dest = root / "third_party/reference/open-android-auto" / new_commit
        src_dest = stage_root / "third_party/reference/open-android-auto" / new_commit
        if new_dest.exists():
            shutil.rmtree(new_dest)
        shutil.copytree(src_dest, new_dest)
        if old_dest != new_dest and old_dest.exists():
            shutil.rmtree(old_dest)
    else:
        dest = root / "third_party/aasdk"
        if dest.exists():
            shutil.rmtree(dest)
        shutil.copytree(stage_root / "third_party/aasdk", dest)

    for rel in (
        f"third_party/provenance/{component}.ls-tree",
        "third_party/provenance/inventory.json",
        "tools/provenance/inventory.py",
        "deps/manifest.json",
        "deps/manifest.lock",
        "tools/deps/check_manifest.py",
    ):
        shutil.copy2(stage_root / rel, root / rel)


def inspect_candidate(root: Path, component: str, commit: str, upstream_repo: Path) -> dict[str, Any]:
    validate_commit_pin(commit)
    if not upstream_repo.is_dir():
        raise UpdateError("MISSING_UPSTREAM_REPO", str(upstream_repo))
    obj_type = run_cmd(["git", "-C", str(upstream_repo), "cat-file", "-t", commit])
    if obj_type.returncode != 0 or obj_type.stdout.decode("utf-8", errors="replace").strip() != "commit":
        raise UpdateError("COMMIT_NOT_FOUND", f"{commit} is not a commit in {upstream_repo}")

    tree_oid = git_text(upstream_repo, "rev-parse", f"{commit}^{{tree}}")
    ls_tree_bytes = git_bytes(upstream_repo, "ls-tree", "-r", "-l", commit)
    listing_sha256 = sha256_bytes(ls_tree_bytes)
    archive_bytes = git_bytes(upstream_repo, "archive", "--format=tar", commit)
    archive_sha256 = sha256_bytes(archive_bytes)

    manifest = json.loads((root / "deps/manifest.json").read_text(encoding="utf-8"))
    current = manifest["sources"][component]

    return {
        "component": component,
        "upstream_repo": str(upstream_repo),
        "current": {
            "commit": current["commit"],
            "archive_sha256": current["archive_sha256"],
        },
        "candidate": {
            "commit": commit,
            "tree": tree_oid,
            "archive_sha256": archive_sha256,
            "listing_sha256": listing_sha256,
        },
        "ls_tree_bytes": ls_tree_bytes,
        "archive_bytes": archive_bytes,
    }


def dry_run_aasdk_patches(root: Path, info: dict[str, Any], sanitizations: dict[str, Any]) -> dict[str, Any]:
    """Run real patch checks in a temporary directory without mutating root."""
    with tempfile.TemporaryDirectory(prefix="aa-dep-dry-") as tmp:
        stage_root = Path(tmp) / "stage"
        stage_root.mkdir()
        prepare_stage_skeleton(root, stage_root, "aasdk")
        try:
            extract_tar_subset(
                info["archive_bytes"], stage_root / "third_party/aasdk", "aasdk", root, sanitizations
            )
        except UpdateError as err:
            return {
                "sanitization": {"applies_cleanly": False, "detail": str(err)},
                "aasdk-googletest.patch": {"applies_cleanly": False, "detail": "skipped due to sanitization error"},
                "aasdk-tls-credentials.patch": {"applies_cleanly": False, "detail": "skipped due to sanitization error"},
            }
        return run_aasdk_patch_checks(stage_root)


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component", choices=("aasdk", "oaa"), required=True, help="upstream dependency to update")
    parser.add_argument("--commit", required=True, help="exact 40-hex upstream commit SHA (unpinned refs are rejected)")
    parser.add_argument("--upstream-repo", type=Path, required=True, help="path to local upstream Git clone")
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--dry-run", action="store_true", help="compute pin metadata and check patches without modifying files")
    mode.add_argument("--apply", action="store_true", help="stage, verify, and apply the pinned update")
    parser.add_argument("--json", action="store_true", help="emit JSON output")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    root = args.root.resolve()
    try:
        if args.apply:
            check_clean_tree(root)
        info = inspect_candidate(root, args.component, args.commit, args.upstream_repo.resolve())
        sanitizations = load_upstream_sanitizations(root) if args.component == "aasdk" else {}

        applied: dict[str, Any] | None = None
        patch_checks: dict[str, Any] = {}
        if args.apply:
            with tempfile.TemporaryDirectory(prefix="aa-dep-stage-") as tmp:
                stage_root = Path(tmp) / "stage"
                stage_root.mkdir()
                staged = stage_and_validate_candidate(root, stage_root, info, sanitizations)
                patch_checks = staged["patch_checks"]
                copy_validated_stage_into_root(
                    root, stage_root, args.component, info["current"]["commit"], info["candidate"]["commit"]
                )
                applied = {
                    "extracted_files": staged["extracted_files"],
                    "manifest_sha256": staged["manifest_sha256"],
                    "dependency_check": staged["dependency_check"],
                    "provenance_check": staged["provenance_check"],
                    "tls_scan": staged["tls_scan"],
                }
        elif args.component == "aasdk":
            patch_checks = dry_run_aasdk_patches(root, info, sanitizations)
    except UpdateError as err:
        print(f"update-deps: FAIL {err}", file=sys.stderr)
        return 1
    except (OSError, json.JSONDecodeError, tarfile.TarError, ValueError) as err:
        print(f"update-deps: FAIL UNEXPECTED_ERROR: {err}", file=sys.stderr)
        return 1

    output: dict[str, Any] = {
        "mode": "dry-run" if args.dry_run else "apply",
        "component": info["component"],
        "current": info["current"],
        "candidate": info["candidate"],
        "patch_checks": patch_checks,
    }
    if applied is not None:
        output["applied"] = applied

    if args.json:
        print(json.dumps(output, indent=2, ensure_ascii=True))
    else:
        print(f"=== Dependency Update ({output['mode']}): {info['component']} ===")
        print(f"current_commit:   {info['current']['commit']}")
        print(f"candidate_commit: {info['candidate']['commit']}")
        print(f"candidate_tree:   {info['candidate']['tree']}")
        print(f"archive_sha256:   {info['candidate']['archive_sha256']}")
        print(f"listing_sha256:   {info['candidate']['listing_sha256']}")
        for pname, pinfo in patch_checks.items():
            state = "OK" if pinfo.get("applies_cleanly") else "NEEDS_REFRESH"
            print(f"patch {pname}: {state}")
        if applied is not None:
            print(f"extracted_files:  {applied['extracted_files']}")
            print(f"dependency_check: {applied['dependency_check']}")
            print(f"provenance_check: {applied['provenance_check']}")
            print(f"tls_scan:         {applied['tls_scan']}")
        else:
            print(
                "files_to_update:  third_party/, third_party/provenance/, tools/provenance/inventory.py, "
                "deps/manifest.json, deps/manifest.lock, tools/deps/check_manifest.py"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
