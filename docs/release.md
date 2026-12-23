# Release and Dependency-Update Workflow

Releases and dependency updates are manual maintainer operations. There is no
dependency dashboard, no scheduled update job, no auto-merge, and no script
that pushes Git tags or publishes GitHub releases.

## Versioning

- Release tags use plain SemVer `vMAJOR.MINOR.PATCH` (for example `v1.0.0`).
- Pre-release tags with a hyphen (such as `v1.0.0-rc1`) are ignored by
  [tools/packaging/build-deb.py](../tools/packaging/build-deb.py) so Debian
  package versions stay consistent with [cmake/DebPackage.cmake](../cmake/DebPackage.cmake).
- Before the first release tag, packages use `0.0.0+git<count>.g<short12>`.
  Any release version `>= 0.1.0` (including `1.0.0`) sorts strictly newer than
  every `0.0.0+git...` package under `dpkg --compare-versions`. `0.0.0` is
  rejected.
- Commits after a release tag `vX.Y.Z` automatically produce
  `X.Y.Z+git<distance>.g<short12>`, and the next release `vX.Y.(Z+1)` sorts
  strictly newer.

## Preparing a release

1. Start from a clean checkout of `main` with full history and tags.
2. Run the read-only dry run:

   ```sh
   tools/release/prepare.sh --dry-run
   ```

   Pass `--version X.Y.Z` to override the default (`1.0.0` when no release tag
   exists yet, or the next patch version after the latest `vMAJOR.MINOR.PATCH`
   tag). Pass `--archive /path/to/googletest-v1.15.2.tar.gz` to also verify a
   pre-staged GoogleTest archive.

   `prepare.sh --dry-run` modifies nothing in the tree, in Git, or on GitHub.
   It fails closed on a dirty tree, missing inputs, invalid version ordering,
   dependency lock mismatches, or provenance drift. It reuses
   [tools/deps/check_manifest.py](../tools/deps/check_manifest.py),
   [tools/provenance/check.py](../tools/provenance/check.py), and
   [tools/provenance/inventory.py](../tools/provenance/inventory.py) directly.

3. Review the emitted sections:
   - **Version & Tag** and `dpkg --compare-versions` upgrade check.
   - **Changelog** (full first-parent history on the first release;
     `<previous-tag>..HEAD` on later releases).
   - **Package Artifact List** (`build/dist/android-auto-receiver_<version>_arm64.deb`,
     `.sha256` sidecar, and provenance files).
   - **Provenance Regeneration & Diff** (must be empty against
     `third_party/provenance/inventory.json`, and `deps/manifest.lock` commits
     must match provenance).
   - **Required Evidence & Pre-Release Checklist**.

4. Verify every required qualification and governance item before tagging:
   - **Wired qualification ([#188](https://github.com/zucch1/android-auto-jetson/issues/188)):**
     `docs/qualification/wired.json` and `docs/qualification/wired.md` present
     and passing `python3 -B tools/qualification/check_wired.py docs/qualification/wired.json`.
   - **Wireless qualification ([#187](https://github.com/zucch1/android-auto-jetson/issues/187), [#186](https://github.com/zucch1/android-auto-jetson/issues/186)):**
     `docs/qualification/wireless.json` filled with live 30 m + 2 h Jetson/phone
     soak results and passing `python3 -B tools/qualification/check_wireless.py docs/qualification/wireless.json`.
   - **Qualification privacy gate:**
     `python3 -B tools/qualification/check_privacy.py docs/qualification` passes
     (host redaction check only; not hardware qualification).
   - **v1.0 readiness records ([#196](https://github.com/zucch1/android-auto-jetson/issues/196), [#191](https://github.com/zucch1/android-auto-jetson/issues/191), [#195](https://github.com/zucch1/android-auto-jetson/issues/195)):**
     `docs/READINESS.md` and installed-Jetson / GPU / video-profile / managed-mode
     qualification evidence complete.
   - **Open pre-release items ([#194](https://github.com/zucch1/android-auto-jetson/issues/194)):**
     - Counsel question on the historical head-unit key in pre-2026-10-10 Git
       history (`57f4045ebf2a...`; history is not rewritten per the 2026-12-22
       owner decision — see [third_party/compat-credentials/README.md](../third_party/compat-credentials/README.md)
       and [SECURITY.md](../SECURITY.md)).
     - Cleanup of any old local copies of the removed head-unit credential
       outside Git.
     - Both `#194` items are hard-coded `OPEN` in
       [tools/release/prepare.py](../tools/release/prepare.py), so reaching
       `READY` (and passing `--strict-evidence`) requires resolving them and
       editing `prepare.py` to remove those open entries.
   - Host and CI passes are never Jetson or phone qualification evidence.
     Wired/wireless manifests whose format validates are still reported as
     `VALID_FORMAT_UNBOUND` (not bound to `HEAD`) and `docs/READINESS.md`
     requires manual review.

5. Stage release notes and provenance output locally if desired:

   ```sh
   tools/release/prepare.sh --write build/release-staging --version 1.0.0
   ```

6. Tag, build the ARM64 `.deb` (see [debian-package.md](debian-package.md)),
   deploy/verify on the Jetson (see [deploy.md](deploy.md)), and publish the
   GitHub release by hand:

   ```sh
   git tag -a v1.0.0 -m "Android Auto Receiver v1.0.0" HEAD
   git push origin v1.0.0
   # Build build/dist/android-auto-receiver_1.0.0_arm64.deb on the ARM64 builder
   sha256sum build/dist/android-auto-receiver_1.0.0_arm64.deb \
     > build/dist/android-auto-receiver_1.0.0_arm64.deb.sha256
   ```

## Updating AASDK or OAA

All dependency updates are offline and pinned to a full 40-character lowercase
hex commit SHA. Branches, tags, `HEAD`, and abbreviated SHAs are rejected.

1. Clone or fetch the upstream repository locally outside this checkout and
   identify the exact 40-hex commit SHA to adopt.
2. Inspect the candidate without changing any files:

   ```sh
   python3 -B tools/release/update-deps.py \
     --component oaa \
     --commit <40-hex-sha> \
     --upstream-repo /path/to/open-android-auto \
     --dry-run
   ```

   For `aasdk`, `--dry-run` also tests whether
   `deps/patches/aasdk-googletest.patch` and
   `deps/patches/aasdk-tls-credentials.patch` still apply cleanly against the
   candidate commit.
3. Apply the update on a topic branch (`aa/update-<component>-<shortsha>`):

   ```sh
   python3 -B tools/release/update-deps.py \
     --component <aasdk|oaa> \
     --commit <40-hex-sha> \
     --upstream-repo /path/to/upstream-clone \
     --apply
   ```

   `--apply` requires a clean working tree, stages the complete candidate in a
   temporary directory (preserving sanitized AASDK files and failing before
   writing if upstream changed their originals), checks all patches, refreshes
   `third_party/provenance/<component>.ls-tree`, updates the pin anchors in
   `tools/provenance/inventory.py`, `deps/manifest.json`, `deps/manifest.lock`,
   and `tools/deps/check_manifest.py`, regenerates
   `third_party/provenance/inventory.json` via `tools/provenance/inventory.py`,
   and verifies with `tools/deps/check_manifest.py`, `tools/provenance/check.py`,
   and `tools/tls/scan.py` before copying anything into the working tree.
   `PROVENANCE.md` is updated manually in step 5.

4. **AASDK-specific rules:**
   - Never edit pristine vendored build logic in place; keep build-stage
     adjustments in `deps/patches/` and re-lock their SHA-256 digests in
     `deps/manifest.lock` and `tools/deps/check_manifest.py`.
   - Keep the credential sanitization intact (`cert/headunit.crt` and
     `cert/headunit.key` deleted; `cert/README.md` and
     `src/Messenger/Cryptor.cpp` sanitized). If upstream changed those files,
     re-apply the fail-closed `HU_KEY_PATH` sanitization, update the
     `SANITIZATIONS` record in `tools/provenance/inventory.py` with a new dated
     record, and re-run `tools/tls/scan.py`.
5. Update `PROVENANCE.md` with the new commit and tree IDs, then run the
   no-build checkers before building and running CTest:

   ```sh
   python3 -B tools/deps/check_manifest.py --lock deps/manifest.lock
   tools/provenance/check.sh
   python3 -B tools/protocol/protobuf_audit.py --check
   tools/release/prepare.sh --dry-run
   ```
