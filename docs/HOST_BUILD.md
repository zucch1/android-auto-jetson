# Host foundation builds

Requires CMake >= 3.20, Ninja, Python >= 3.12, and a C/C++ compiler with C++20 support (GCC or Clang for the warning policy and AddressSanitizer).

## Dependencies

The native host build and tests require system development packages (matching the package-install step of the host shard action, `.github/actions/host-build-test-shard/action.yml`):

- **Build & packaging tools**: `cmake`, `ninja-build`, `pkg-config`, `binutils`, `g++` (or `clang`), `g++-aarch64-linux-gnu`, `ccache`, `lintian`.
- **Protobuf**: `libprotobuf-dev`, `protobuf-compiler` (versions must match; tested with 3.21.12).
- **Boost**: `libboost-system-dev`, `libboost-log-dev` (tested with 1.83.0).
- **Security & USB**: `libssl-dev` (OpenSSL 3.0), `libusb-1.0-0-dev`.
- **GStreamer**: `libgstreamer1.0-dev`, `libgstreamer-plugins-base1.0-dev`, `gstreamer1.0-tools`, `gstreamer1.0-plugins-good`, `gstreamer1.0-plugins-bad`, `gstreamer1.0-pipewire`.
- **Audio & IPC**: `pipewire-bin`, `wireplumber`, `pipewire-pulse`, `pulseaudio-utils`, `dbus-daemon`.
- **Display**: `qt6-base-dev`, `qt6-declarative-dev` (Qt 6.4+), `libegl-dev`.
- **Test tooling**: `valgrind`, `xvfb`, `xauth` (for the private X11 OpenGL tests).

### Audio runtime setup for tests

The audio pipeline route tests open the default output of the user session (`pipewiresink` auto-linked by the session manager and `pulsesink` driving against a Pulse server). Tests require an active user-session audio runtime with PipeWire, WirePlumber, and PipeWire-Pulse daemons, and a resolvable default sink (`@DEFAULT_AUDIO_SINK@`). In headless or container environments without an existing session, start the runtime daemons following the “Start user-session audio runtime for the audio pipeline tests” step in [`.github/actions/host-build-test-shard/action.yml`](../.github/actions/host-build-test-shard/action.yml).

### Dependency staging

Supply the pinned GoogleTest v1.15.2 archive offline. `CMakeLists.txt:7-10` resolves `AA_GOOGLETEST_ARCHIVE` in order:
1. An existing CMake cache value (`-DAA_GOOGLETEST_ARCHIVE=...` or from a gitignored `CMakeUserPresets.json`),
2. The environment variable `$AA_GOOGLETEST_ARCHIVE`,
3. The default location `${CMAKE_SOURCE_DIR}/.local/dependencies/googletest-v1.15.2.tar.gz` (gitignored).

The archive hashlock and original-source provenance checks always run before staging. Nothing is downloaded.

## Building and testing presets

For each of `host-dev`, `host-release`, and `host-asan`, run the commands below,
substituting that preset name for `host-dev` throughout:

```sh
set -euo pipefail

# Configure host preset (archive override is optional if pre-staged at default location)
cmake --preset host-dev

# Or pass an explicit archive location override:
# cmake --preset host-dev -DAA_GOOGLETEST_ARCHIVE=/path/to/googletest-v1.15.2.tar.gz

cmake --build --preset host-dev
ctest --preset host-dev --output-on-failure
```

Build presets use Ninja's default parallelism (uncapped). On memory-constrained
hosts such as an 8 GB Jetson, cap parallelism with `--parallel 2` or use the
`host-release-low-mem` build preset (`cmake --build --preset host-release-low-mem`).

`ccache` is auto-detected at configure time (`AA_USE_CCACHE=ON` by default). If
`ccache` is not installed, configure proceeds normally without a compiler
launcher. Pass `-DAA_USE_CCACHE=OFF` to disable it.

The `host-dev`, `host-release`, and `host-asan` test presets run up to 8 tests
in parallel (`RUN_SERIAL` is still honoured for timing-sensitive suites). For a
fast local edit-test loop, run the `host-quick` test preset, which excludes
tests labeled `slow` (soak, `RUN_SERIAL`, and >~15 s integration tests):

```sh
ctest --preset host-quick
```

The full `host-dev` suite stays the pre-merge and CI gate.

Each preset has a separate ignored `build/<preset>/` directory and exports `compile_commands.json`. The host build compiles the full receiver suite and test targets:

- GoogleTest / GoogleMock staged dependency targets
- AASDK ABI compatibility and consumer verification (`aa_aasdk_abi`)
- Core runtime (`aa_core`)
- Protocol adapter (`aa_protocol_adapter`)
- Transport library (`aa_transport`, `aa_transport_usb`, `aa_transport_tls`)
- Session state machine and lifecycle (`aa_session`)
- Channel services and capability negotiators (`aa_channels`)
- Multi-role audio pipeline (`aareceiver-audio`)
- Consumer video decode pipeline (`aareceiver-consumer`)
- Display library and test application (`aareceiver-display`, `aa-dummy-display`)
- Input and sensor services (`aa_input`, `aa_input_service`)
- D-Bus control contract and bus adapter (`aa_ipc_control`, `aa_ipc_dbus`)
- Approved-phone trust store (`aa_trust`)
- Privileged system helper (`aa_system_helper`, `aa-system-helper`)
- Wired projection receiver and enrolment tool (`aa_wired`, `aa-wired-receiver`, `aa-wired-enrol`)
- Wireless handoff, link orchestration and receiver (`aa_wireless`, `aa-wireless-receiver`)
- Structured diagnostics and privacy logging (`aa_diagnostics`)
- Deterministic session replay (`aa_replay`)
- Performance and probe tools (`aa-ipc-bench`, `aa-decode-probe`, `aa-usb-aoa-probe`)
- Unit, integration, target-safety, and recovery test suites

ASAN (`host-asan`) adds compile and link instrumentation only to project-owned code; vendor standards are untouched.

## Targeted test execution

Run specific test suites with CTest regex filters:

```sh
# Architecture include boundary verification
ctest --preset host-dev -R architecture_boundary --output-on-failure

# AASDK ABI qualification suite
ctest --preset host-dev -R aasdk_abi --output-on-failure

# Wired end-to-end integration tests
ctest --preset host-dev -R wired_e2e --output-on-failure

# Target safety test suite
ctest --preset host-dev -R target_safety --output-on-failure

# Wireless E2E and system helper suites (shared helper tests carry both labels)
ctest --preset host-dev -L wireless_e2e --output-on-failure
ctest --preset host-dev -L system_helper --output-on-failure
```

Some host suites need host setup that the helper itself enforces. Each need has its own preflight test, and only the suites that need it require it as a CTest fixture (the lists are in `cmake/HostTestScheduling.cmake`):

- `helper_env_preflight_build` covers the helper, composed-wireless and wireless recovery suites. Every directory from `/` down to the build directory must be a real directory, not a symlink. It must be owned by root or by you, and must not be group- or world-writable. A sticky directory such as `/tmp` counts as world-writable. These are the helper's own rules: `Identity.cpp`, `nm/Files.cpp` and `ManagedPeers`. For a checkout made under umask 002, run `chmod go-w` on the checkout root, `build/` and `build/<preset>`. Under a shared directory such as `/tmp`, move the checkout instead. The build directory path must also be at most 86 bytes.
- `helper_env_preflight_tmpdir` covers `dummy_display_exec_*` and the helper retirement suites. TMPDIR, as spelled, must be at most 45 bytes, because those suites bind Unix sockets up to 62 bytes below it and a socket path may use at most 107 bytes.
- `helper_env_preflight_xdg-runtime` covers `audio_pipeline_mic`, `audio_pipeline_route`, `audio_pipeline_sink` and the `dummy_display_exec` replay suites. If `XDG_RUNTIME_DIR` is set, it must be a directory you own with mode exactly 0700.

CTest adds a required preflight even under `-R`, `-L` or `-I` filters. When one fails, it prints the unmet need and the fix, and its dependent suites are reported as `Not Run`. Without it, the same problem surfaces only as obscure errors, such as the helper's "invalid provisioned identity policy" or a fixture daemon that exits at startup.

## Worktree and Jetson gotchas

- **A new worktree has no GoogleTest archive.** `.local/` is gitignored, so worktrees don't inherit it. Pass `-DAA_GOOGLETEST_ARCHIVE=/path/to/googletest-v1.15.2.tar.gz` or export `AA_GOOGLETEST_ARCHIVE`, pointing at a copy that is already staged.
- **Measure with `host-release`.** Debug `host-dev` builds fail the 50 ms A/V gate on good code. See [the perf runbook](qualification/wired-perf-runbook.md#build).
- **Unpack `git archive` with `tar -x -m`.** Without `-m`, files get the commit's time. Over an existing checkout that can be older than the objects, so Ninja keeps stale ones and the binaries mix old and new code. After header changes, also delete the build directory and rebuild.
- **Use `wpctl` on the Jetson.** `pactl` is not installed there.
- **`git worktree remove --force` fails with `Permission denied`.** Tests leave read-only fixtures behind. Run `chmod -R u+w <worktree>` first.

## Static analysis and linting

Run format and tidy checks on project-owned sources:

```sh
set -euo pipefail
clang-format --dry-run --Werror tests/host/smoke.cpp
clang-tidy -p build/host-dev tests/host/smoke.cpp
clangd --check=tests/host/smoke.cpp --compile-commands-dir=build/host-dev
```

`.clangd` directs editor diagnostics to the development compilation database.
