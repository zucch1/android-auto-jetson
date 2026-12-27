# Installed Jetson qualification runbook (#191)

This runbook covers the live Jetson session for `installed-jetson-e2e` and
`live-jetson-rollback` in [docs/READINESS.md](../READINESS.md). It is a
procedure, not evidence. Nothing is claimed qualified until a live run on the
Jetson and approved phone writes a verified `docs/qualification/installed.json`.

Steps that require the owner are marked **`[OWNER: sudo]`** or
**`[OWNER: phone]`**.

## 1. Offline gap check (host, no Jetson contact)

Run before touching the Jetson:

```sh
python3 -B tools/qualification/check_installed.py --plan docs/qualification/installed.json
```

With today's exports, both `docs/qualification/wired.json` and
`docs/qualification/wireless.json` must be repeated on the installed candidate
because neither records the installed package digest
(`android-auto-receiver.sha256` in `provenance.dependency_versions`) or the
packaged `aa-receiver.service` digest, and `wireless.json` is still `PENDING`
for fresh pairing enrolment (`#187`).

## 2. Target prerequisites `[OWNER: sudo]`

Confirm on the Jetson before starting the timed run:

1. Passwordless `sudo -n`, `/etc/android-auto-receiver/ap.conf` (mode `0600`,
   `jurisdiction-confirmed`), `/etc/android-auto-receiver/session.uid`, and the
   per-user D-Bus policy fragment are provisioned per [docs/deploy.md](../deploy.md).
2. **`[OWNER: sudo]`** Apply the documented `journald` retention policy if not
   yet present (this raises the host-wide persistent cap from `200M` to `256M`,
   see [docs/deploy.md#host-log-retention-journald](../deploy.md#host-log-retention-journald)):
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
3. Note on crash handling (`#89` L15): the probe verifies `LimitCORE=0` and
   `LimitCORESoft=0` on both packaged services. Whether Apport remains enabled
   host-wide is an owner decision.

## 3. Build two ARM64 packages (ARM64 builder)

Build two distinct `arm64` `.deb` packages from clean commits so that
`pkgA` (baseline) has a strictly lower Debian version than `pkgB` (candidate)
and `pkgB` embeds both `X-AA-Source-Digest` and `X-AA-Build-Options`:

```sh
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
cmake --preset host-release -DAA_ENABLE_DEB_PACKAGE=ON
cmake --build --preset host-release --target receiver-deb-binaries
stage="$(mktemp -d)"
DESTDIR="$stage" cmake --install build/host-release --prefix /usr \
  --component receiver-deb --strip
tools/packaging/build-deb.py "$stage" build/dist
rm -r -- "$stage"
```

Keep `AA_ENABLE_GPU_V4L2` at the owner-approved setting (`#85`); the assembler
records the configured build options into `X-AA-Build-Options` without changing
them.

## 4. Timed install, upgrade, phone verification, and rollback

Run from the host checkout (choose a new path for `--provenance`):

```sh
python3 -B tools/qualification/run_installed.py --live \
  <user>@<jetson-host> "$pkgA" "$pkgB" \
  --confirm-jurisdiction US \
  --provenance "$XDG_RUNTIME_DIR/installed-provenance.json"
```

What runs automatically vs. where the driver pauses for the owner:

1. **Automated:** snapshots `~/Desktop/infotainment` (`before`), times install
   of `pkgA` and service activation, verifies the installed payload via
   `aa-deploy.sh --adopt-installed`, checks ELF hardening, both services active,
   helper D-Bus ownership and receiver introspection, journal logs and
   retention, `LimitCORE=0`, `receiver.sha256`, and snapshots infotainment
   (`install`).
2. **Automated:** times upgrade to `pkgB` and service activation, runs the same
   verification and infotainment snapshot (`upgrade`), writes
   `--provenance`, and prints any wired/wireless equivalence gaps.
3. **`[OWNER: phone]` Pause 1 (candidate `pkgB`):** run the required wired and
   wireless qualification runs against the installed `pkgB` binaries, passing
   `--provenance "$XDG_RUNTIME_DIR/installed-provenance.json"` to the perf/soak
   harness so both exports bind to `pkgB`'s source, artifact, package, config,
   and service digests. Update `docs/qualification/wired.json` and
   `docs/qualification/wireless.json`, restore `aa-receiver.service`, then press
   Enter.
4. **Automated:** re-verifies `pkgB` has not drifted, snapshots infotainment
   (`after_phone`), times rollback to `pkgA` (must complete in `< 60 s`), and
   verifies `pkgA` is active and intact.
5. **`[OWNER: phone]` Pause 2 (rolled-back `pkgA`):** restore projection on
   `pkgA` through `aa-receiver.service` and press Enter while projecting.
6. **Automated:** checks `GetState` reports `projecting`, takes the final
   infotainment snapshot (`rollback`), validates the receipt and both bound
   exports, and writes `docs/qualification/installed.json`.

## 5. Offline verification before committing

```sh
python3 -B tools/qualification/check_installed.py docs/qualification/installed.json
python3 -B tools/qualification/check_privacy.py docs/qualification
python3 -B tools/readiness/check.py docs/READINESS.md
```

Once `docs/qualification/installed.json` passes `check_installed.py`, link it in
`docs/READINESS.md` for both `installed-jetson-e2e` and `live-jetson-rollback`.
