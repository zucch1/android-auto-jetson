#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Update a pinned AASDK or OAA dependency from a local upstream Git checkout.

Never fetches from the network and never accepts unpinned refs (branches, tags,
HEAD, or abbreviated SHAs). Always updates manifest/lock/provenance together
and verifies them with tools/deps/check_manifest.py and tools/provenance/check.py.
"""
from __future__ import annotations

import argparse
import hashlib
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
AASDK_SANITIZED_DELETED: Final = frozenset(("cert/headunit.crt", "cert/headunit.key"))


class UpdateError(Exception):
    def __init__(self, code: str, detail: str) -> None:
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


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


def oaa_includes(rel_path: str) -> bool:
    return rel_path in ("LICENSE", "README.md") or (
        rel_path.startswith("oaa/") and rel_path.endswith(".proto")
    )


def check_aasdk_patches(root: Path, upstream_repo: Path, commit: str) -> dict[str, Any]:
    """Dry-run existing AASDK patches against the candidate upstream commit."""
    results: dict[str, Any] = {}
    with tempfile.TemporaryDirectory(prefix="aa-dep-patch-") as tmp:
        tmp_dir = Path(tmp)
        cmake_bytes = git_bytes(upstream_repo, "show", f"{commit}:CMakeLists.txt")
        cmake_file = tmp_dir / "CMakeLists.txt"
        cmake_file.write_bytes(cmake_bytes)
        patch_path = root / "deps/patches/aasdk-googletest.patch"
        proc = run_cmd(
            [
                "patch",
                "--batch",
                "--fuzz=0",
                "--posix",
                "--dry-run",
                "--input",
                str(patch_path),
                str(cmake_file),
            ]
        )
        results["aasdk-googletest.patch"] = {
            "applies_cleanly": proc.returncode == 0,
            "detail": (proc.stdout + proc.stderr).decode("utf-8", errors="replace").strip(),
        }

        tls_patch_path = root / "deps/patches/aasdk-tls-credentials.patch"
        tls_recipe = json.loads(tls_patch_path.read_text(encoding="utf-8"))
        tls_matches: list[dict[str, Any]] = []
        all_tls_match = True
        for op in tls_recipe.get("operations", []):
            rel = op.get("path", "")
            expected_sha = op.get("original_sha256")
            if not rel or not expected_sha:
                continue
            show_proc = run_cmd(["git", "-C", str(upstream_repo), "show", f"{commit}:{rel}"])
            actual_sha = sha256_bytes(show_proc.stdout) if show_proc.returncode == 0 else None
            matched = actual_sha == expected_sha
            if not matched:
                all_tls_match = False
            tls_matches.append({"path": rel, "original_sha256_matches": matched})
        results["aasdk-tls-credentials.patch"] = {
            "applies_cleanly": all_tls_match,
            "targets": tls_matches,
        }
    return results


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

    patch_checks: dict[str, Any] = {}
    if component == "aasdk":
        patch_checks = check_aasdk_patches(root, upstream_repo, commit)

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
        "patch_checks": patch_checks,
        "ls_tree_bytes": ls_tree_bytes,
        "archive_bytes": archive_bytes,
    }


def extract_tar_subset(archive_bytes: bytes, dest: Path, component: str) -> int:
    """Extract only regular files allowed for the component; reject symlinks/traversal."""
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    count = 0
    with tarfile.open(fileobj=io.BytesIO(archive_bytes), mode="r:") as tf:
        for member in tf.getmembers():
            rel = PurePosixPath(member.name).as_posix().lstrip("./")
            if not rel or rel.startswith("/") or ".." in PurePosixPath(rel).parts:
                raise UpdateError("UNSAFE_ARCHIVE_PATH", member.name)
            if member.isdir():
                continue
            if component == "oaa":
                if not oaa_includes(rel):
                    continue
            elif component == "aasdk":
                if rel in AASDK_SANITIZED_DELETED:
                    continue
            if not member.isfile():
                raise UpdateError("UNSUPPORTED_OBJECT", f"{rel} (only regular files allowed)")
            stream = tf.extractfile(member)
            if stream is None:
                raise UpdateError("ARCHIVE_EXTRACT_FAILED", rel)
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            with stream:
                target.write_bytes(stream.read())
            target.chmod(0o755 if (member.mode & 0o111) else 0o644)
            count += 1
    return count


def replace_exact(path: Path, old: str, new: str, label: str) -> None:
    text = path.read_text(encoding="utf-8")
    if text.count(old) != 1:
        raise UpdateError("ANCHOR_UPDATE_FAILED", f"expected 1 occurrence of {label} in {path}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def apply_update(root: Path, info: dict[str, Any]) -> dict[str, Any]:
    component = info["component"]
    old_commit = info["current"]["commit"]
    old_archive_sha = info["current"]["archive_sha256"]
    cand = info["candidate"]
    new_commit = cand["commit"]
    new_tree = cand["tree"]
    new_archive_sha = cand["archive_sha256"]
    new_listing_sha = cand["listing_sha256"]

    if component == "aasdk":
        gpatch = info["patch_checks"].get("aasdk-googletest.patch", {})
        if not gpatch.get("applies_cleanly"):
            raise UpdateError(
                "PATCH_CONFLICT",
                "deps/patches/aasdk-googletest.patch does not apply cleanly to the new AASDK commit; "
                "refresh the patch and deps/manifest.lock before applying",
            )

    # 1. Update vendored tree
    if component == "oaa":
        old_dest = root / "third_party/reference/open-android-auto" / old_commit
        new_dest = root / "third_party/reference/open-android-auto" / new_commit
        extracted = extract_tar_subset(info["archive_bytes"], new_dest, "oaa")
        if old_dest != new_dest and old_dest.exists():
            shutil.rmtree(old_dest)
        new_dest_rel = f"third_party/reference/open-android-auto/{new_commit}"
    else:
        dest = root / "third_party/aasdk"
        extracted = extract_tar_subset(info["archive_bytes"], dest, "aasdk")
        new_dest_rel = "third_party/aasdk"

    # 2. Write upstream ls-tree listing
    ls_tree_path = root / "third_party/provenance" / f"{component}.ls-tree"
    ls_tree_path.write_bytes(info["ls_tree_bytes"])

    # 3. Update tools/provenance/inventory.py anchors
    inv_py = root / "tools/provenance/inventory.py"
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

    # 4. Update deps/manifest.json, deps/manifest.lock, and tools/deps/check_manifest.py
    manifest_path = root / "deps/manifest.json"
    replace_exact(manifest_path, f'"commit": "{old_commit}"', f'"commit": "{new_commit}"', f"{component}.commit")
    replace_exact(
        manifest_path,
        f'"archive_sha256": "{old_archive_sha}"',
        f'"archive_sha256": "{new_archive_sha}"',
        f"{component}.archive_sha256",
    )
    new_manifest_sha = sha256_bytes(manifest_path.read_bytes())

    lock_path = root / "deps/manifest.lock"
    lock_doc = json.loads(lock_path.read_text(encoding="utf-8"))
    lock_doc["manifest_sha256"] = new_manifest_sha
    lock_doc["source_commits"][component] = new_commit
    lock_path.write_text(json.dumps(lock_doc, indent=2, ensure_ascii=True) + "\n", encoding="utf-8")

    check_manifest_py = root / "tools/deps/check_manifest.py"
    replace_exact(check_manifest_py, f"'{old_commit}'", f"'{new_commit}'", f"SOURCES.{component}.commit")
    replace_exact(
        check_manifest_py,
        f"'{old_archive_sha}'",
        f"'{new_archive_sha}'",
        f"SOURCES.{component}.archive_sha256",
    )

    # 5. Regenerate third_party/provenance/inventory.json via tools/provenance/inventory.py
    regen = run_cmd([sys.executable, "-B", str(root / "tools/provenance/inventory.py"), str(root)])
    if regen.returncode != 0:
        detail = (regen.stderr or regen.stdout).decode("utf-8", errors="replace").strip()
        raise UpdateError("PROVENANCE_REGEN_FAILED", detail)
    (root / "third_party/provenance/inventory.json").write_bytes(regen.stdout)

    # 6. Verify with both existing checkers (fail-closed)
    dep_check = run_cmd(
        [sys.executable, "-B", str(root / "tools/deps/check_manifest.py"), "--lock", str(lock_path)]
    )
    if dep_check.returncode != 0:
        detail = (dep_check.stdout + dep_check.stderr).decode("utf-8", errors="replace").strip()
        raise UpdateError("POST_UPDATE_DEP_CHECK_FAILED", detail)

    prov_check = run_cmd([sys.executable, "-B", str(root / "tools/provenance/check.py"), "--root", str(root)])
    if prov_check.returncode != 0:
        detail = (prov_check.stdout + prov_check.stderr).decode("utf-8", errors="replace").strip()
        raise UpdateError("POST_UPDATE_PROVENANCE_FAILED", detail)

    return {
        "extracted_files": extracted,
        "manifest_sha256": new_manifest_sha,
        "dependency_check": dep_check.stdout.decode("utf-8", errors="replace").strip(),
        "provenance_check": prov_check.stdout.decode("utf-8", errors="replace").strip(),
    }


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component", choices=("aasdk", "oaa"), required=True, help="upstream dependency to update")
    parser.add_argument("--commit", required=True, help="exact 40-hex upstream commit SHA (unpinned refs are rejected)")
    parser.add_argument("--upstream-repo", type=Path, required=True, help="path to local upstream Git clone")
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--dry-run", action="store_true", help="compute pin metadata and check patches without modifying files")
    mode.add_argument("--apply", action="store_true", help="apply the pinned update, regenerate provenance, and verify")
    parser.add_argument("--json", action="store_true", help="emit JSON output")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    root = args.root.resolve()
    try:
        info = inspect_candidate(root, args.component, args.commit, args.upstream_repo.resolve())
        applied = apply_update(root, info) if args.apply else None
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
        "patch_checks": info["patch_checks"],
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
        for pname, pinfo in info["patch_checks"].items():
            state = "OK" if pinfo.get("applies_cleanly") else "NEEDS_REFRESH"
            print(f"patch {pname}: {state}")
        if applied is not None:
            print(f"extracted_files:  {applied['extracted_files']}")
            print(f"dependency_check: {applied['dependency_check']}")
            print(f"provenance_check: {applied['provenance_check']}")
        else:
            print("files_to_update:  third_party/, third_party/provenance/, tools/provenance/inventory.py, "
                  "deps/manifest.json, deps/manifest.lock, tools/deps/check_manifest.py, PROVENANCE.md")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
