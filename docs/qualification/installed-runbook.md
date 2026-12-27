# Installed Jetson qualification runbook (#191)

This runbook covers the live Jetson session for `installed-jetson-e2e` and
`live-jetson-rollback` in [docs/READINESS.md](../READINESS.md). It is a
procedure, not evidence. Nothing is claimed qualified until a live run on the
Jetson and approved phone writes a verified `docs/qualification/installed.json`.

Steps that require the owner are marked **`[OWNER: sudo]`**,
**`[OWNER: credentials]`**, or **`[OWNER: phone]`**.

Under Decision A, the long wired and wireless soaks run beforehand from the
candidate build tree without the owner, and `run_installed.py` proves that
`cmake --install --component receiver-deb --strip` of that same build tree
produces the exact packaged files. Owner hands-on time on the Jetson is roughly
15–25 minutes total (setup + short installed smokes/recovery + timed rollback).

## 1. Offline gap check (host, no Jetson contact)

```sh
python3 -B tools/qualification/check_installed.py --plan docs/qualification/installed.json
```

With today's exports, both `docs/qualification/wired.json` and
`docs/qualification/wireless.json` must be repeated because neither records the
installed package digest (`android-auto-receiver.sha256`), the binary hashes
(`aa-wired-receiver.sha256` / `aa-wireless-receiver.sha256` and
`aa-dummy-display.sha256`), or `aa-receiver.service`, and `wireless.json` is
still `PENDING` for fresh pairing enrolment (`#187`).

## 2. Build once and keep both build and staged trees (ARM64 builder)

Build two distinct `arm64` `.deb` packages from clean commits (`pkgA` baseline
version strictly less than `pkgB` candidate version). For the candidate `pkgB`,
**keep both `build/host-release` and the staged tree**:

```sh
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
cmake --preset host-release -DAA_ENABLE_DEB_PACKAGE=ON
cmake --build --preset host-release --target receiver-deb-binaries
stage="$PWD/build/stage-candidate"
rm -rf -- "$stage"
DESTDIR="$stage" cmake --install build/host-release --prefix /usr \
  --component receiver-deb --strip
tools/packaging/build-deb.py "$stage" build/dist
```

Keep `AA_ENABLE_GPU_V4L2` at the owner-approved setting (`#85`); the assembler
records `X-AA-Source-Commit`, `X-AA-Source-Digest`, and `X-AA-Build-Options`
without changing any build options. When `AA_ENABLE_GPU_V4L2=OFF`, any soak
export that reports a GPU video path (`gpu_zero_copy`, `gpu_upload`,
`gpu_blit`) is rejected.

## 3. Pre-session soaks from the candidate build tree (no owner needed)

Run the 30-minute and 2-hour wired and wireless soaks from `build/host-release`
(required by `aa_build_guard.py`, which checks unstripped build-tree binaries):

```sh
# Record the unstripped binary hashes that run the soaks:
sha256sum build/host-release/aa-wired-receiver \
  build/host-release/aa-wireless-receiver \
  build/host-release/aa-dummy-display
```

Pass the generated `--provenance` JSON (which binds `source_commit`,
`android-auto-receiver.sha256`, `aa-wired-receiver.sha256` /
`aa-wireless-receiver.sha256`, `aa-dummy-display.sha256`, and both unit
digests) to `tools/perf/aa_soak_chain.py --provenance ...` /
`tools/perf/aa-projection-perf.sh --provenance ...`, then update
`docs/qualification/wired.json` and `docs/qualification/wireless.json`.

## 4. Target prerequisites `[OWNER: sudo]` `[OWNER: credentials]`

Confirm on the Jetson before running the driver (leave `~/Desktop/infotainment`
untouched for the entire session; git-ignored files are excluded from the
inventory):

1. Passwordless `sudo -n`, `/etc/android-auto-receiver/ap.conf` (mode `0600`,
   `jurisdiction-confirmed`), `/etc/android-auto-receiver/session.uid`, and the
   per-user D-Bus policy fragment are provisioned per [docs/deploy.md](../deploy.md).
2. **`[OWNER: sudo]`** Apply the documented `journald` retention policy if not
   yet present (raises the host-wide persistent cap from `200M` to `256M`):
   ```sh
   sudo install -d -m 0755 /etc/systemd/journald.conf.d
   sudo tee /etc/systemd/journald.conf.d/60-android-auto-receiver.conf >/dev/null <<'EOF'
   [Journal]
   SystemMaxUse=256M
   RuntimeMaxUse=64M
   MaxRetentionSec=14day
   RateLimitIntervalSec=30s
   RateLimitBurst=1000
   EOF
   sudo systemctl restart systemd-journald
   systemd-analyze cat-config systemd/journald.conf
   journalctl --disk-usage
   ```
3. **`[OWNER: credentials]`** Configure the `HU_KEY_PATH` drop-in for the user
   receiver unit (the Jetson has none configured today; `run_installed.py`
   checks this before installing anything and never records the path value):
   ```sh
   install -d -m 0700 ~/.config/systemd/user/aa-receiver.service.d
   cat > ~/.config/systemd/user/aa-receiver.service.d/10-hu-key.conf <<'EOF'
   [Service]
   Environment=HU_KEY_PATH=%h/.config/android-auto-receiver/hu.pem
   EOF
   systemctl --user daemon-reload
   ```
4. Note on crash handling (`#89` L15): the probe verifies `LimitCORE=0` and
   `LimitCORESoft=0` on both packaged services. Whether Apport remains enabled
   host-wide is an owner decision.
5. Note on service mode: the packaged `aa-receiver.service` starts in
   `--pairing-only` mode. A registered consumer (for example `aa-dummy-display`
   or D-Bus `SetProjectionMode("projection_ready")` + `StartProjection`) is
   required to make it projection-ready.

## 5. Timed install, upgrade, installed smokes, and rollback

Run from the host checkout (choose a new `--provenance` path):

```sh
python3 -B tools/qualification/run_installed.py --live \
  <user>@<jetson-host> "$pkgA" "$pkgB" \
  --build-dir "$PWD/build/host-release" \
  --confirm-jurisdiction US \
  --provenance "$XDG_RUNTIME_DIR/installed-provenance.json" \
  --installed-smokes "$XDG_RUNTIME_DIR/installed-smokes.json"
```

Flow and owner pauses:

1. **Automated:** verifies `pkgB` metadata and ELF hardening, proves
   `cmake --install --component receiver-deb --strip` of `--build-dir` produces
   the exact files inside `pkgB`, checks `HU_KEY_PATH` drop-in on target,
   records initial package and service states, snapshots
   `~/Desktop/infotainment` (`before`), times install of `pkgA` and upgrade to
   `pkgB`, runs full target probes and `--adopt-installed`, writes
   `--provenance` and a resume checkpoint (`<provenance>.state.json`).
2. **`[OWNER: phone]` Pause 1 (candidate `pkgB`, validated BEFORE rollback):**
   - Run the short wired and wireless smokes and recovery checks against the
     installed `/usr/bin/aa-wired-receiver`, `/usr/bin/aa-wireless-receiver`,
     and `/usr/bin/aa-dummy-display`, recording their `PASS` results and binary
     SHA-256 hashes in `$XDG_RUNTIME_DIR/installed-smokes.json`.
   - Ensure `docs/qualification/wired.json` and `docs/qualification/wireless.json`
     are updated and bound to `pkgB` (via Decision A `build_binaries` or
     `packaged_files`).
   - Restore `aa-receiver.service` and press Enter. The driver loops and
     re-validates everything **before** rolling back (type `abort` to stop with
     `pkgB` installed).
3. **Automated + `[OWNER: phone]` Rollback (timed through restored projection, `< 60 s`):**
   - Have the display consumer ready to request projection on `pkgA`.
   - The driver starts the 60 s timer, runs `aa-deploy.sh --rollback`, restarts
     both services, and polls until `GetState` reports `projecting`, the D-Bus
     owner's `/proc/<pid>/exe` matches `/usr/bin/aa-wireless-receiver`,
     `GetVideoSettings` reports `profile.status == "selected"` with a non-empty
     `effective.path` and `effective.profile`, and a fresh post-rollback journal
     record is observed.
4. **Automated restore:** verifies `pkgA` via `--adopt-installed`, takes the
   final `~/Desktop/infotainment` snapshot, restores `aa-receiver.service` and
   `aa-system-helper.service` active/enabled states to their pre-run values,
   and writes `docs/qualification/installed.json`. **Baseline `pkgA` remains
   installed**; to re-upgrade to `pkgB` afterwards, run:
   ```sh
   tools/deploy/aa-deploy.sh <user>@<jetson-host> "$pkgB" --confirm-jurisdiction US
   ```

## 6. Recovery on failure

If the driver fails after `pkgB` is installed, it prints the sanitized cause,
the current state, and both recovery commands:

- **Roll back to `pkgA`:**
  ```sh
  tools/deploy/aa-deploy.sh <user>@<jetson-host> --rollback
  ```
- **Resume with `pkgB` already installed (once exports/smokes are fixed):**
  ```sh
  python3 -B tools/qualification/run_installed.py --live --resume-from-candidate \
    <user>@<jetson-host> "$pkgA" "$pkgB" \
    --build-dir "$PWD/build/host-release" \
    --confirm-jurisdiction US \
    --provenance "$XDG_RUNTIME_DIR/installed-provenance.json" \
    --installed-smokes "$XDG_RUNTIME_DIR/installed-smokes.json"
  ```

## 7. Offline verification before committing

```sh
python3 -B tools/qualification/check_installed.py docs/qualification/installed.json
python3 -B tools/qualification/check_privacy.py docs/qualification
python3 -B tools/readiness/check.py docs/READINESS.md
```

Once `docs/qualification/installed.json` passes `check_installed.py`, link it in
`docs/READINESS.md` for both `installed-jetson-e2e` and `live-jetson-rollback`.
