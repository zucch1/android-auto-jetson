# android-auto-jetson

Public Android Auto receiver targeting NVIDIA Jetson.

**Status: Active implementation with host-tested pipelines and synthetic ARM64 cross-builds.** The repository contains an unprivileged receiver daemon, a privileged system helper, a dummy display consumer, core protocol/transport/media libraries, and host test suites.

## Implementation and qualification status

To prevent confusion between host tests, cross-compilation, and device qualification:

- **Implemented**: Unprivileged wired and wireless receivers (`aa-wired-receiver`, `aa-wireless-receiver`), privileged helper daemon (`aa-system-helper`), dummy test display (`aa-dummy-display`), multi-codec (H.264 default, plus H.265/HEVC, VP9, AV1) hardware/software consumer decode pipeline with optional Jetson GPU zero-copy presentation, audio pipeline (defaulting to `pulsesink` via `pipewire-pulse`), versioned D-Bus control service (`org.custom.AndroidAutoReceiver1`), approve-once phone trust store (`aa_trust`), and pseudonymizing diagnostics.
- **Host-tested**: Native unit, integration, and recovery test suites pass under host simulation and synthetic fixtures (`ctest --preset host-dev`).
- **Cross-built against fixture**: Public CI cross-compiles for AArch64 against a synthetic fixture sysroot (the fixture cross-build job in `.github/workflows/ci.yml`, `AA_SYSROOT_REQUIRE_OBSERVED=OFF`). This is explicitly **fixture-not-target**, not target qualification. Observed-sysroot cross-compilation acceptance is relayed via `tools/ci/arm64-cross-relay.sh` for exact head commits.
- **Live target demonstration** — Wireless projection ran on a Galaxy A26 over Wi-Fi on Jetson L4T R39.2.2. The [November 30, 2026 run](https://github.com/zucch1/android-auto-jetson/issues/186#issuecomment-7276853530) completed 30 minutes and failed only the audio latency criterion in effect at the time (271.7 ms against a 200 ms limit; on 2026-12-12 [#417](https://github.com/zucch1/android-auto-jetson/issues/417) set a dedicated wireless audio gate of 300 ms / zero lost audio / pro-rata underruns and [#433](https://github.com/zucch1/android-auto-jetson/issues/433) landed adaptive playout, pending fresh live qualification). The two-hour soak was not run in that session. The video load was light (188 kbit/s at 1280x720 30 fps, [#274](https://github.com/zucch1/android-auto-jetson/issues/274)), so the run does not show performance at a realistic bit rate.
- **Qualification** — The [capability report](docs/capability-gate.md) records the owner-approved reduced scope for wireless AP startup and client association. The [live runbooks](docs/qualification/) define target acceptance, including physical-phone USB/AOA QA. Wireless performance and soak ([#186](https://github.com/zucch1/android-auto-jetson/issues/186)), the [wireless qualification evidence package](docs/qualification/wireless.md) ([#187](https://github.com/zucch1/android-auto-jetson/issues/187)), and installed-system qualification ([#191](https://github.com/zucch1/android-auto-jetson/issues/191)) remain open.
- **Wireless TCP admission** — The receiver rejects connections outside a trusted handoff's AP activation. The [binding](docs/wireless-handoff.md#tcp-endpoint-binding) proves possession of that activation's PSK. A device the phone shares the PSK with can also connect.
- **Target development dependency bindings** — Toolchain runtime packages are bound (`deps/manifest.json` status `bound-task5-observed`). Required development components (`protobuf`, `Boost`, `OpenSSL`, `libusb`, `GStreamer`, `Qt6`) remain `unbound-no-target-observations`.

## Implemented architecture

- **`aa-wired-receiver`**: Unprivileged receiver daemon running in user session. Owns the USB/AOA transport, AASDK protocol translation, session state machine, media routing, and the user-session D-Bus control service (`org.custom.AndroidAutoReceiver`).
- **`aa-wireless-receiver`**: Unprivileged wireless receiver in the user session. Owns the TCP link on the receiver's AP, which carries AAP framing with TLS encapsulated inside it (not a TLS socket), asks `aa-system-helper` for the AP and Bluetooth handoff, and serves the same D-Bus control service.
- **`aa-system-helper`**: Privileged daemon managing NetworkManager AP, BlueZ Android Auto RFCOMM profile bootstrap, one-use grants, and caller UID/PID verification.
- **`aa-dummy-display`**: Qt6 test display consuming encoded video access units (H.264 default, plus H.265/HEVC, VP9, and AV1) over a bounded `AF_UNIX` `SOCK_SEQPACKET` socket, with GStreamer hardware/software decode or Jetson V4L2/EGL GPU zero-copy presentation and a 5 ms precise timer pump (`tools/dummy-display/pump_timer.hpp`) for A/V synchronization.
- **Audio pipeline**: Multi-role audio sink (`aareceiver-audio`) supporting `pulsesink` (default and only supported real-time route, via `pipewire-pulse`; `pipewiresink` is refused at startup on PipeWire 1.0.5 / Ubuntu noble), with A/V sync gating.
- **D-Bus control contract**: Versioned interface `org.custom.AndroidAutoReceiver1` (54 methods, 8 signals, 1 read-only property, contract `1.22.0`) with peer credential verification, pairing gates, [navigation focus](docs/INTEGRATION-CONTRACT.md#navigation-focus), [screen visibility](docs/INTEGRATION-CONTRACT.md#screen-visibility), [GNSS sharing](docs/INTEGRATION-CONTRACT.md#gnss-sharing), [resource grants](docs/INTEGRATION-CONTRACT.md#resource-grants), [live content margins](docs/INTEGRATION-CONTRACT.md#content-margins), a [consumer display description](docs/INTEGRATION-CONTRACT.md#display-description), [live day/night](docs/INTEGRATION-CONTRACT.md#daynight) and [apply now](docs/INTEGRATION-CONTRACT.md#apply-now) for saved settings.
- **Trust store**: Persistent identity allowlist (`aa_trust`) with atomic file persistence and fail-closed admission; wired identifiers represent physical-access trust rather than cryptographic proof and are spoofable (`include/aa/trust/Store.hpp:5-23`).
- **Diagnostics**: Structured JSON event telemetry with salted identifier pseudonymization (`id-<hex>`).

## How to build and test

### Prerequisites

- CMake >= 3.20, Ninja, Python >= 3.12, C++20 compiler (GCC or Clang).
- System development packages: `libprotobuf-dev`, `protobuf-compiler`, `libboost-system-dev`, `libboost-log-dev`, `libssl-dev`, `libusb-1.0-0-dev`, `libgstreamer1.0-dev`, `libgstreamer-plugins-base1.0-dev`, `gstreamer1.0-tools`, `gstreamer1.0-plugins-good`, `gstreamer1.0-plugins-bad`, `gstreamer1.0-pipewire`, `pipewire-bin`, `wireplumber`, `pipewire-pulse`, `pulseaudio-utils`, `dbus-daemon`, `qt6-base-dev`, `qt6-declarative-dev`, `libegl-dev`, `xvfb`, `xauth`, `valgrind`, `pkg-config`, `binutils`, `g++-aarch64-linux-gnu`, `ccache`, `lintian` (matching the host shard action, `.github/actions/host-build-test-shard/action.yml`).
- Pre-staged locked GoogleTest v1.15.2 archive (configure never downloads dependencies).
- Audio runtime: Audio pipeline route tests require an active user-session PipeWire audio runtime with default sink resolution and PulseAudio compatibility (see the audio runtime step in `.github/actions/host-build-test-shard/action.yml`).

### Host build

```sh
set -euo pipefail
export AA_GOOGLETEST_ARCHIVE="${AA_GOOGLETEST_ARCHIVE:-.local/dependencies/googletest-v1.15.2.tar.gz}"

# Verify dependency manifest integrity
python3 -B tools/deps/check_manifest.py --lock deps/manifest.lock --archive "$AA_GOOGLETEST_ARCHIVE"

# Configure, build and test host preset (AA_GOOGLETEST_ARCHIVE is optional if staged at .local/dependencies/)
cmake --preset host-dev
cmake --build --preset host-dev
ctest --preset host-dev --output-on-failure
```

See [Building the Debian package](docs/debian-package.md) for ARM64 packaging and inspection.

### Reference display video paths

Use `aa-dummy-display --video-path=software|nvdec_cpu|gpu_upload|automatic` to select a
presentation path. `gpu_upload` uses the NVIDIA decoder and decode worker with three
8-bit I420 plane uploads to the Qt Quick OpenGL RHI. `automatic` retains CPU presentation
and chooses the decoder with the existing policy. The legacy `--decoder-backend` flag
works as before when `--video-path` is absent. An incompatible combination is a usage
error. `gpu_blit` is reserved and refused.

`gpu_zero_copy` ([docs/gpu-video.md](docs/gpu-video.md)) samples the Jetson decoder's own
buffers through V4L2 and EGL dma-buf import. It is never chosen automatically. It exists
only in builds configured with `-DAA_ENABLE_GPU_V4L2=ON`, needs EGL on X11, and refuses
any platform or layout without an owner-approved allowlist entry. The shipped allowlist
holds 8 approved entries for one exact Orin Nano L4T R39.2.2 platform
([docs/gpu-video.md](docs/gpu-video.md), section 3). For hardware testing only, `--gpu-qualification-allowlist=FILE` uses an operator's provisional entries.

### Reproducing public CI checks locally

The public CI workflow ([`.github/workflows/ci.yml`](.github/workflows/ci.yml), which is the authority for active CI job names and steps) executes independent checks, including the following:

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
step in [`.github/workflows/ci.yml`](.github/workflows/ci.yml): the local scratch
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
steps in [`.github/workflows/ci.yml`](.github/workflows/ci.yml). Fixture results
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

## Documentation directory

- [ARCHITECTURE.md](ARCHITECTURE.md) - System processes, module architecture, threading model, include boundaries, and contract budgets.
- [docs/CONTRIBUTING.md](docs/CONTRIBUTING.md) - Contribution workflow, worktree ownership, and CI job definitions.
- [docs/DEPENDENCIES.md](docs/DEPENDENCIES.md) - Pinned dependencies, manifest locking, GoogleTest staging, and target binding status.
- [docs/HOST_BUILD.md](docs/HOST_BUILD.md) - Host building instructions, presets, and development toolchain requirements.
- [docs/SYSROOT.md](docs/SYSROOT.md) - Jetson sysroot manifest format, offline materialization CLI, and provenance rules.
- [SECURITY.md](SECURITY.md) - Security policy, vulnerability reporting, and secrets management.
- [docs/dbus/README.md](docs/dbus/README.md) - Session D-Bus interface contract (`org.custom.AndroidAutoReceiver1`).
- [docs/INTEGRATION-CONTRACT.md](docs/INTEGRATION-CONTRACT.md) - Versioned contract for the infotainment consumer (D-Bus methods, sockets, audio, packaging).
- [docs/installation-modes.md](docs/installation-modes.md) and [docs/resource-handoff.md](docs/resource-handoff.md) - Standalone vs. managed installation modes and the managed resource-handoff design (historical design; normative wire contract is `docs/INTEGRATION-CONTRACT.md`).
- [docs/system-helper.md](docs/system-helper.md) - Composed privileged helper architecture (NetworkManager AP and BlueZ).
- [docs/wired-enrolment.md](docs/wired-enrolment.md) and [docs/enrolment-ordering.md](docs/enrolment-ordering.md) - Wired phone enrolment flow and wireless bond/trust-store ordering.
- [docs/networkmanager-ap.md](docs/networkmanager-ap.md) - Dedicated NetworkManager AP configuration and regulatory policy.
- [docs/task36-bluez.md](docs/task36-bluez.md) - BlueZ RFCOMM pairing and service record configuration.
- [docs/wireless-handoff.md](docs/wireless-handoff.md) - Wireless bootstrap, TCP handoff, and admission limits.
- [docs/tls-credentials.md](docs/tls-credentials.md) - TLS posture, head-unit credentials, and approved-phone validation.
- [docs/video-pipeline.md](docs/video-pipeline.md), [docs/gpu-video.md](docs/gpu-video.md), and [docs/audio-quantum.md](docs/audio-quantum.md) - Video socket, decode, presentation paths, GPU zero copy, and audio sink policy.
- [docs/aasdk-abi.md](docs/aasdk-abi.md) - Host AASDK ABI qualification and verification tests.
- [docs/debian-package.md](docs/debian-package.md) and [docs/deploy.md](docs/deploy.md) - Debian package build and SSH install, upgrade and rollback.
- [docs/capability-gate.md](docs/capability-gate.md) - Capability gate report (Task-13 snapshot) and qualification status ledger.
- [docs/qualification/](docs/qualification/) - Target live QA runbooks (wired live QA, recovery QA, perf/soak runbook, wireless qualification).

## Governance

- Default branch: `main`. Protected: no force-push, no deletion.
- Pull requests merge **squash-only**; merge commits and rebase merges are disabled at repository level.
- **Zero required approvals** on `main` (checks gate, not reviewers).
- Branch naming convention: `aa/<topic>` for work branches applied on top of `main`.
- Author identity is repository-local: `Newton <59395246+zucch1@users.noreply.github.com>`.

## License

Project-owned code is **GPL-3.0-or-later**; see [LICENSE](LICENSE) for the full GNU General Public License v3 text, and the per-file "or any later version" notices that land with it. Third-party components are licensed as documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md): AASDK carries per-file GPL-3.0-or-later grants (upstream ships no root LICENSE), and the OAA reference subset has unresolved version scope (explicit per-file SPDX headers say GPL-3.0-or-later; the upstream aggregate reads as GPL version 3). No blanket "or any later version" assertion is made for third-party material with unresolved version scope. The receiver combination is distributed under **GPL version 3**, a version permitted by every reading.
