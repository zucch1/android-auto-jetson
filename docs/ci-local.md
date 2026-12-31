# Reproducing public CI checks locally

## Fast checks without a build

Run `tools/ci/check-fast.sh` from the repository root, or use the script's
relative path from a subdirectory. It checks the integration and D-Bus contracts,
provenance, dependency lock, protobuf audit, qualification privacy and architecture
boundaries. It stops at the first failure and prints the command and its output.

To run these checks on the current working tree before each push, run
`tools/ci/install-hooks.sh`. This sets the repository-local `core.hooksPath`
to `tools/ci/hooks` across linked worktrees. Git then uses hooks from the checked-out
branch, so enable this only for trusted branches. This overrides global hooks and
bypasses `.git/hooks/` without editing its files. The installer preserves a different
local hooks path. Run `tools/ci/install-hooks.sh --uninstall` to remove the setting.

## Public CI checks

The public CI workflow ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml), which is the authority for active CI job names and steps) executes independent checks, including the following:

1. **`ci/host-build-test`**: a gate that requires four `ci/host-build-test-shard (N/4)` jobs and `ci/ipc-bench-600`. Each shard runs `cmake --build --preset host-dev` and one quarter of `ctest --preset host-dev` (`-I N,,4`, from `.github/actions/host-build-test-shard`). `ci/ipc-bench-600` runs `ipc-bench-happy-600`; PR runs skip it when benchmark sources and build commands are unchanged vs base.
2. **`ci/host-release-build`**: builds the host release product targets.
3. **`ci/base-validators` & `ci/provenance-lint`**: `ci/base-validators` runs `tools/deps/check_manifest.py`, `tools/provenance/check.py`, and `tools/tls/scan.py` from `main` in a scrubbed environment and gates `ci/provenance-lint`, which then runs `tools/deps/check_manifest.py --lock deps/manifest.lock`, `tools/provenance/check.sh`, all 13 `tests/provenance/scenarios.py` cases, `tools/protocol/protobuf_audit.py --check`, and all 42 `tests/protocol/audit_scenarios.py` cases.
4. **`ci/decode-overlay-cross`**: Probe, AArch64 ELF and bound overlay provenance, followed by full root cross provenance with an external overlay (commands below).
5. **ARM64 fixture cross-build** (`ci/arm64-cross-fixture`): A generated synthetic fixture sysroot with `AA_SYSROOT_REQUIRE_OBSERVED=OFF`; explicitly **fixture-not-target**. For exact-head target cross-acceptance, the maintainer runs the observed-sysroot smoke (`AA_SYSROOT_REQUIRE_OBSERVED=ON`) with `tools/ci/arm64-cross-relay.sh`, which posts the `ci/arm64-cross-build` commit status for that exact SHA.

Run the following setup from the repository root in Bash. The cross checks require
`ninja-build`, `cmake`, `g++-aarch64-linux-gnu`, `pkg-config`, and `binutils`;
the decode checks also require `libgstreamer1.0-dev` and
`libgstreamer-plugins-base1.0-dev` (the workflow's “Provision public synthetic
cross fixture dependencies” step). The archive is fetched and verified outside
configure, as in the workflow's “Fetch and verify locked GoogleTest archive” steps.

```bash
set -euo pipefail
export AA_CI_SCRATCH="$(mktemp -d /dev/shm/aa-ci.XXXXXXXX)"
export AA_GOOGLETEST_ARCHIVE="$AA_CI_SCRATCH/googletest-v1.15.2.tar.gz"
curl --fail --location --retry 3 --proto '=https' --proto-redir '=https' \
  https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.15.2 \
  --output "$AA_GOOGLETEST_ARCHIVE"
python3 -B tools/deps/check_manifest.py --lock deps/manifest.lock --archive "$AA_GOOGLETEST_ARCHIVE"
```

Run both decode checks in that shell. These match the workflow steps “Require
AVAILABLE probe, AArch64 ELF and bound overlay provenance” and “Require full root
cross provenance with an external overlay”, using local scratch paths.

```bash
python3 -B tests/media/cross_decode_overlay.py --scratch "$AA_CI_SCRATCH/decode-overlay-cross"
python3 -B tests/media/cross_decode_overlay.py --root-project \
  --archive "$AA_GOOGLETEST_ARCHIVE" --scratch "$AA_CI_SCRATCH/decode-root-cross"
```

Generate and bind the ARM64 fixture in the same shell. This adapts the fixture
cross-build job's “Generate fixture sysroot into RUNNER_TEMP (fixture-not-target)”
step in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml): the local scratch
variable replaces `RUNNER_TEMP`, and sourcing a shell file replaces `GITHUB_ENV`.

```bash
python3 -B - <<'PYTHON'
import os
import shlex
import sys
from pathlib import Path

sys.path.insert(0, 'tests/media')
from decode_cross_fixture import make_sysroot

base = Path(os.environ['AA_CI_SCRATCH']) / 'arm64-cross-fixture'
base.mkdir(parents=True, exist_ok=False)
rootfs, manifest = make_sysroot(base)
if not rootfs.is_dir() or not manifest.is_file():
    raise SystemExit('FIXTURE_SYSROOT_GENERATION_FAILED')
cache = base / 'build-binding'
cache.mkdir()
bindings = {
    'AA_SYSROOT_ROOTFS': str(rootfs),
    'AA_SYSROOT_PAYLOAD': str(rootfs),
    'AA_SYSROOT_MANIFEST': str(manifest),
    'AA_SYSROOT_CACHE': str(cache),
    'AA_SYSROOT_REQUIRE_OBSERVED': 'OFF',
}
with (base / 'fixture.env').open('w', encoding='utf-8') as environment:
    for name, value in bindings.items():
        environment.write(f'export {name}={shlex.quote(value)}\n')
PYTHON
source "$AA_CI_SCRATCH/arm64-cross-fixture/fixture.env"
```

**Workflow excerpt:** Continue in that shell with the fixture cross-build job's
“Configure and cross-build against the fixture sysroot”, “Cross-build IPC
libraries explicitly and verify the cross inventory”, and `build_hardening`
steps in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml). Fixture results
do not qualify a target.

```bash
export PKG_CONFIG_PATH=
test -d "${AA_SYSROOT_ROOTFS:?AA_SYSROOT_ROOTFS must be set}"
test -f "${AA_SYSROOT_MANIFEST:?AA_SYSROOT_MANIFEST must be set}"
test "${AA_SYSROOT_REQUIRE_OBSERVED:?AA_SYSROOT_REQUIRE_OBSERVED must be set}" = "OFF"
cmake --preset jetson-aarch64
cmake --build --preset jetson-aarch64
cmake --build --preset jetson-aarch64 --target aa_ipc_control aa_ipc_dbus
python3 -B tests/dbus/assert_dbus_coverage.py --cross build/jetson-aarch64
ctest --test-dir build/jetson-aarch64 --no-tests=error --output-on-failure -R '^build_hardening$'
```
