# Working in this repository

Android Auto receiver for NVIDIA Jetson, in C++20 with Python tooling. [README.md](README.md) explains what it is and how to run it.

## Find your way

- **Changing a module, or adding one:** the module map and include boundary in [ARCHITECTURE.md](ARCHITECTURE.md). `include/aa/<module>` is the public side, `src/<module>` the implementation, `tests/` the suites.
- **Writing a client, or touching D-Bus, `video.sock` or `input.sock`:** [docs/INTEGRATION-CONTRACT.md](docs/INTEGRATION-CONTRACT.md). It is about 180 KB, so search its headings and read one section.
- **Finding what's planned or unfinished:** the [v1.0 tracker](https://github.com/zucch1/android-auto-jetson/issues/196). Docs with a "Historical" or "Stale" banner record the past; the code wins.
- **A build or test that fails before your code runs:** the host requirements in [docs/HOST_BUILD.md](docs/HOST_BUILD.md).
- **Building in a new worktree or on the Jetson:** the [gotchas in docs/HOST_BUILD.md](docs/HOST_BUILD.md#worktree-and-jetson-gotchas).
- **About to open a PR:** the [recurring defect classes in docs/CONTRIBUTING.md](docs/CONTRIBUTING.md#pre-pr-checklist-recurring-defect-classes).
- **A CI job that fails:** [docs/ci-local.md](docs/ci-local.md) and [docs/CONTRIBUTING.md](docs/CONTRIBUTING.md).

Example client: `tools/dummy-display/`. Phone-free receiver: `tools/aa-test-receiver/`. Receivers: `tools/wired-receiver/`, `tools/wireless-receiver/`.

## Build and check

Stage GoogleTest once, as in [README step 1](README.md#try-it-without-a-phone); configure stops without it.

```sh
cmake --preset host-dev
cmake --build --preset host-dev --target <target>   # a full build is large, so name what you need
ctest --preset host-dev -R '<regex>'                # tests for what you changed
ctest --preset host-quick                           # after a full build: skips slow tests
ctest --preset host-dev                             # after a full build: required before a PR
```

Replay smoke test with no phone or screen. Build `aa-dummy-display` and `aa-test-receiver` first:

```sh
ctest --preset host-dev -R '^dummy_display_exec_replay$'
```

It has failed once on the first run after a fresh build and then passed every time. Rerun it once before investigating.

These need no build and finish in seconds. Run the ones that match your change:

| Changed | Run |
|---|---|
| D-Bus interface, socket framing, units, `docs/INTEGRATION-CONTRACT.md` | `python3 -B tools/contract/check_integration.py` and `python3 -B -m unittest tests/contract/test_integration_contract.py` |
| `docs/dbus/*Receiver1.xml` | `python3 -B tools/ipc/dbus_contract.py check --xml docs/dbus/org.custom.AndroidAutoReceiver1.xml` |
| `third_party/`, licences, provenance docs | `tools/provenance/check.sh` |
| `deps/` | `python3 -B tools/deps/check_manifest.py --lock deps/manifest.lock` |
| Protobufs or the protobuf audit | `python3 -B tools/protocol/protobuf_audit.py --check` |
| `docs/qualification/` | `python3 -B tools/qualification/check_privacy.py docs/qualification` |

## Things that will catch you out

- **One interface, several files.** A D-Bus change updates the XML, the code and the integration contract together, and raises the contract version. The checker fails on any mismatch.
- **Pinned files.** `third_party/` is hash-pinned; change it through the patches in `deps/patches/`. `docs/capability-gate.json` and `docs/evidence/wire-conformance-matrix.json` are signed or hashed records, so leave them as they are.
- **Include boundary.** Qt, GStreamer, BlueZ, NetworkManager, AASDK, protobuf and OpenSSL headers belong in `*_adapter` directories under `src/`. The `architecture_boundary` test enforces it.
- **Paths.** Use a short checkout path and `TMPDIR` (45 bytes at most), because tests create Unix sockets below them. The helper tests also need every parent directory to be closed to group and world writes, which rules out `/tmp`.
- **Audio tests open the user's default sound output.** On a machine someone is using, give them a private PipeWire session.
- **Private bus.** Run replay tools under `dbus-run-session`, so they can't meet a real receiver on the user's session bus.
- **Tool output.** The receivers and test display print one JSON object per line on stdout. Match on the `event` field. A usage error exits with status 2.

## Ask a person first

- Starting a real receiver or `aa-system-helper`, running `tools/deploy/`, or running a live script in `tools/perf/` or `tools/wired-qa/`. These take over a phone, the Wi-Fi, Bluetooth or a Jetson.
- Merging, or changing repository rules.

Subagents and delegates never do any of these themselves. Hand the step back to whoever gave you the task.

## Conventions

- Branch from `main` as `aa/<topic>`, one topic per pull request. Merges are squash-only.
- State what you ran and where. A pass on a host or in CI is evidence about the host only; call something qualified only when a recorded run on a real Jetson and phone shows it.
- Keep credentials, phone identifiers, network names and raw phone captures out of commits, logs and issues.
