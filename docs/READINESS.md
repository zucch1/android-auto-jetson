# v1.0 Readiness Report and Limitation Register

- **Status:** `NOT READY`
- **Release outcome:** `blocker`
- **Wired manifest:** `docs/qualification/wired.json`
- **Wireless manifest:** `docs/qualification/wireless.json`
- **Qualification directory:** `docs/qualification`

This report aggregates the v1.0 qualification state, security and packaging
readiness, integration handoff, reduced-scope sign-offs, out-of-scope
boundaries, known limitations, and follow-ups for `android-auto-jetson`.
Current scope and remaining work are governed by the
[v1.0 readiness tracker (#196)](https://github.com/zucch1/android-auto-jetson/issues/196),
which supersedes the archived original plan where they differ. Readiness
tracking and final verification live in
[#195](https://github.com/zucch1/android-auto-jetson/issues/195).

Host and CI test passes are evidence about the host build only. Nothing in this
report is called qualified unless a recorded run on a real Jetson and approved
phone shows it.

Run the checker:

```sh
python3 -B tools/readiness/check.py docs/READINESS.md
```

**What the checker can't tell:** it runs offline and checks form, not truth. It
prints every sign-off link and evidence file so a person can open and confirm
each one before release.

- **Sign-offs and owner decisions** link to a comment on an issue in this
  repository (`.../issues/<N>#issuecomment-<ID>`).
- **Evidence** for qualification, live rollback, `FULL-PASS` and `F1`–`F4` is a
  file under `docs/qualification/` or `docs/evidence/` with a `result: PASS`
  line, which runbooks don't have. Every linked file there must pass. `F1`–`F4`
  files also record each `command: ...` and `exit_code: ...`, all 0.
- **The capability, wired and wireless sections** each start with a status line
  that must say `COMPLETE`.

## Capability gate

- **Status:** `PENDING`: awaits the live qualification below.

The Task 13 continuation gate is preserved as a historical point-in-time
snapshot in [docs/capability-gate.md](capability-gate.md) and its signed
companion [docs/capability-gate.json](capability-gate.json), verified by
[tools/gates/check_capability.py](../tools/gates/check_capability.py) (exits 2
for `owner-signed-reduced-scope` continuation on L4T R39.2.1):

- **Interim (`probe-pass-provisional`):** dependencies, target identity,
  AASDK C++20 ABI, TLS posture, host IPC benchmark, and USB AOA2 enumeration
  probe. None of these constitute full projection qualification.
- **Owner-signed reduced scope (Task 13):**
  - `decode`: NVIDIA hardware decode at 720p30 passed throughput/drop/CPU gates,
    with p95 latency (36.09 ms vs 33 ms) and software-fallback qualification
    withdrawn by owner sign-off (2026-10-06).
  - `wireless`: regulatory domain and UNII-1 AP startup demonstrated on
    channel 44; fixed channel 36 was re-scoped (2026-10-11) and later addressed
    by the operator Wi-Fi driver rebuild
    ([docs/jetson-wifi-driver.md](jetson-wifi-driver.md)); session reconnect
    remained unmeasured at Task 13.

Final-release resolution of the capability gate awaits live wireless and
installed-system qualification tracked in
[#196](https://github.com/zucch1/android-auto-jetson/issues/196).

## Wired evidence

- **Status:** `COMPLETE`
- **Evidence:** [docs/qualification/wired.json](qualification/wired.json),
  explained in [docs/qualification/wired.md](qualification/wired.md), for commit
  `9d3b552f` with the Galaxy A26 at 1080p60
  ([#188](https://github.com/zucch1/android-auto-jetson/issues/188)).
- **Checker:** [tools/qualification/check_wired.py](../tools/qualification/check_wired.py)
  and [tools/qualification/check_privacy.py](../tools/qualification/check_privacy.py).
- **Runbooks and tooling:**
  [docs/qualification/wired-live-qa.md](qualification/wired-live-qa.md),
  [docs/qualification/wired-recovery-qa.md](qualification/wired-recovery-qa.md),
  [docs/qualification/wired-perf-runbook.md](qualification/wired-perf-runbook.md).
  Moving-map soak tooling is merged
  ([#152](https://github.com/zucch1/android-auto-jetson/issues/152)).
- **Still open, outside this evidence:** Jetson SSD stalls
  ([#90](https://github.com/zucch1/android-auto-jetson/issues/90)); the two-hour
  soak kept its logs in RAM to avoid them. The Jetson sound-server stall
  ([#154](https://github.com/zucch1/android-auto-jetson/issues/154)) did not
  occur in the soaks.

## Wireless evidence

- **Status:** `PENDING` — only the enrolment record is missing. Three fields in
  [docs/qualification/wireless.json](qualification/wireless.json) are null, so
  [tools/qualification/check_wireless.py](../tools/qualification/check_wireless.py)
  still exits 1.
- **Passed on 2026-12-24** with the A26 at 1080p60 and GPU zero-copy, on a
  release build of `8db69a23`: the 30-minute run, the 2-hour soak, recovery from
  a receiver restart, and five of five reconnects after a Wi-Fi drop.
- **Documentation:** [docs/qualification/wireless.md](qualification/wireless.md)
  and [docs/qualification/wireless-recovery-qa.md](qualification/wireless-recovery-qa.md).
- **Open blockers**
  ([#187](https://github.com/zucch1/android-auto-jetson/issues/187)):
  - A fresh pairing of the A26 with the numbers compared on both screens. It
    needs the owner.
  - The owner's agreement on when the 15 s reconnect limit starts counting. The
    recorded runs pass either way.

## Target qualification

Host and CI tests cover protocol, IPC, trust, helper authorization, packaging,
and replay logic, but do not qualify live hardware. Every item below requires
recorded Jetson and phone evidence under `docs/qualification/` or
`docs/evidence/` (or an owner-signed reduced-scope comment link) per
[#196](https://github.com/zucch1/android-auto-jetson/issues/196):

| ID | Area | Status | Evidence |
| --- | --- | --- | --- |
| `installed-jetson-e2e` | Installed Jetson E2E & service supervision | `PENDING` | Installed `.deb` on target lags `main`; log-retention sudo setup and post-package soak equivalence remain open in [#191](https://github.com/zucch1/android-auto-jetson/issues/191) and [docs/deploy.md](deploy.md) |
| `gpu-zero-copy` | GPU zero-copy decode comparison matrix | `PENDING` | Hardware decode and GPU zero-copy paths are built; synthetic and live comparison runs (PRs 9–10) remain open in [#85](https://github.com/zucch1/android-auto-jetson/issues/85) and [docs/gpu-video.md](gpu-video.md) |
| `video-profile-1080p60` | Shipped video profile (1080p60) | `OWNER-SIGNED-REDUCED-SCOPE` | 1080p60 passed 30-minute and 2-hour runs on the A26 over Wi-Fi ([docs/qualification/wireless.md](qualification/wireless.md)) and over USB ([docs/qualification/wired.md](qualification/wired.md)). Withdrawn claim: 1440p60 is not qualified for v1.0 ([owner sign-off, 2026-12-26](https://github.com/zucch1/android-auto-jetson/issues/79#issuecomment-8090235163)) |
| `managed-mode` | Managed mode (infotainment lends hardware) | `PENDING` | Rows 2–7 and 9 merged with host tests only; live phone checks (including [#455](https://github.com/zucch1/android-auto-jetson/issues/455)), row 8 (audio), and row 10 (production enablement) remain open in [#269](https://github.com/zucch1/android-auto-jetson/issues/269) and [docs/resource-handoff.md](resource-handoff.md) |
| `audio-handoff` | Audio handoff to infotainment | `PENDING` | Test-only prototypes merged; production audio wiring and bench capture remain open in [#235](https://github.com/zucch1/android-auto-jetson/issues/235) and [docs/installation-modes.md](installation-modes.md) |
| `navigation-focus` | Navigation focus dual-route guidance | `PENDING` | D-Bus and protocol landed; dual-route guidance muting depends on `#235` in [#430](https://github.com/zucch1/android-auto-jetson/issues/430) |

## Security review

Threat model, TLS posture, credential handling, trust store, helper
caller-identity authorization, diagnostics redaction, and provenance pinning
are documented in [SECURITY.md](../SECURITY.md),
[docs/tls-credentials.md](tls-credentials.md),
[PROVENANCE.md](../PROVENANCE.md), and
[third_party/compat-credentials/README.md](../third_party/compat-credentials/README.md).
Owner decisions recorded on 2026-12-22 keep current CI trust rules (M5) and do
not rewrite Git history for the removed pre-2026-10-10 head-unit key (M6).

| ID | Item | Status | Evidence |
| --- | --- | --- | --- |
| `threat-model` | Threat model, TLS hardening, secret scanner, provenance | `COMPLETE` | [SECURITY.md](../SECURITY.md), [PROVENANCE.md](../PROVENANCE.md), [#193](https://github.com/zucch1/android-auto-jetson/issues/193), [#89](https://github.com/zucch1/android-auto-jetson/issues/89) |
| `historical-key-counsel` | Counsel question on historical head-unit key in Git history | `OPEN` | Pre-tag requirement tracked in [#194](https://github.com/zucch1/android-auto-jetson/issues/194) and [docs/release.md](release.md) |
| `local-key-cleanup` | Cleanup of old local copies of removed head-unit credential | `OPEN` | Pre-tag requirement tracked in [#194](https://github.com/zucch1/android-auto-jetson/issues/194) and [docs/release.md](release.md) |

## Package rollback

Reproducible ARM64 `.deb` assembly, SSH install/upgrade/rollback tooling, and
manual SemVer release preparation are merged and host-tested in
[docs/debian-package.md](debian-package.md), [docs/deploy.md](deploy.md),
[docs/release.md](release.md),
[tools/packaging/build-deb.py](../tools/packaging/build-deb.py), and
[tools/deploy/aa-deploy.sh](../tools/deploy/aa-deploy.sh).

| ID | Item | Status | Evidence |
| --- | --- | --- | --- |
| `deb-package-build` | Debian package build and host staging tests | `COMPLETE` | [docs/debian-package.md](debian-package.md), [#189](https://github.com/zucch1/android-auto-jetson/issues/189) |
| `deploy-rollback-tooling` | SSH deploy and rollback tooling (host-tested) | `COMPLETE` | [docs/deploy.md](deploy.md), [#190](https://github.com/zucch1/android-auto-jetson/issues/190) |
| `live-jetson-rollback` | Live Jetson install, upgrade, and 60 s rollback qualification | `PENDING` | Target package refresh, live rollback timing, and log-retention sudo step tracked in [#191](https://github.com/zucch1/android-auto-jetson/issues/191) |

## Integration handoff

The versioned infotainment integration contract, D-Bus XML interfaces, AF_UNIX
video/input framing ABI, consumer control API, managed-mode resource handoff,
and runnable scripted phone for consumer end-to-end testing are published and
checked by [tools/contract/check_integration.py](../tools/contract/check_integration.py):

- [docs/INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md)
  ([#192](https://github.com/zucch1/android-auto-jetson/issues/192),
  [#221](https://github.com/zucch1/android-auto-jetson/issues/221))
- [docs/dbus/org.custom.AndroidAutoReceiver1.xml](dbus/org.custom.AndroidAutoReceiver1.xml)
  and [docs/dbus/org.custom.AndroidAutoSystemHelper1.xml](dbus/org.custom.AndroidAutoSystemHelper1.xml)
- [docs/resource-handoff.md](resource-handoff.md) and
  [docs/scripted-phone.md](scripted-phone.md)
  ([#454](https://github.com/zucch1/android-auto-jetson/issues/454))

The external `infotainment-plan` repository is not modified by this project.
Production UI, autostart, and settings integration remain outside this
repository under a separate authorized plan.

## Reduced-scope todos and owner sign-offs

The original plan's todos 30, 31, 32, 34–38, and 49 were never formally closed
with complete live hardware receipts. Each row below names the withdrawn claims
requiring explicit owner sign-off (`SIGNED (owner, YYYY-MM-DD)` plus a GitHub
`#issuecomment-<id>` link in this repository) unless superseded by a recorded
full-pass hardware qualification (`FULL-PASS` plus a non-empty evidence file
under `docs/qualification/` or `docs/evidence/`).

| Todo | Scope summary | Withdrawn claims | Owner sign-off | Evidence |
| --- | --- | --- | --- | --- |
| `30` | Wired end-to-end projection | Standalone Task 30 live-projection receipt on current `main` (superseded by `#188` / `#191` qualification) | `PENDING` | [docs/qualification/wired-live-qa.md](qualification/wired-live-qa.md), [#188](https://github.com/zucch1/android-auto-jetson/issues/188) |
| `31` | Wired reconnect and recovery matrix | Full Phase-B live recovery matrix including second-device unknown-phone and ADB phone-side stimulation receipts | `PENDING` | [docs/qualification/wired-recovery-qa.md](qualification/wired-recovery-qa.md), [#188](https://github.com/zucch1/android-auto-jetson/issues/188) |
| `32` | Wired performance and 2-hour soak | Standalone 2-hour wired soak pass prior to Jetson NVMe and sound-server stall fixes (`#90`, `#154`) | `PENDING` | [docs/qualification/wired-perf-runbook.md](qualification/wired-perf-runbook.md), [#188](https://github.com/zucch1/android-auto-jetson/issues/188) |
| `34` | Reference privileged system helper | Installed-Jetson `/proc/<pid>/exe` digest binding and live receiver-loss AP cleanup timing receipt (host private-bus tests only) | `PENDING` | [docs/system-helper.md](system-helper.md), [#191](https://github.com/zucch1/android-auto-jetson/issues/191) |
| `35` | Dedicated NetworkManager AP profile | Live `nmcli`/`iw` configured-channel AP startup, firewall isolation, and PSK-rotation revocation receipt on current `main` | `PENDING` | [docs/networkmanager-ap.md](networkmanager-ap.md), [#187](https://github.com/zucch1/android-auto-jetson/issues/187) |
| `36` | BlueZ custom profile and pairing agent | Full live BlueZ pairing and unsolicited-request rejection receipt on current `main` (minimal HFP presence remains an operator/infotainment prerequisite) | `PENDING` | [docs/task36-bluez.md](task36-bluez.md), [#187](https://github.com/zucch1/android-auto-jetson/issues/187) |
| `37` | Wireless Wi-Fi handoff and projection | Standalone Task 37 live wireless projection receipt without external HFP setup (consolidated into `#186` / `#187`) | `PENDING` | [docs/wireless-handoff.md](wireless-handoff.md), [#187](https://github.com/zucch1/android-auto-jetson/issues/187) |
| `38` | Wireless reconnect and recovery matrix | Full real-phone Task 38 recovery matrix including blocked scenarios B01–B03 (host recovery matrix only) | `PENDING` | [docs/qualification/wireless-recovery-qa.md](qualification/wireless-recovery-qa.md), [#187](https://github.com/zucch1/android-auto-jetson/issues/187) |
| `49` | Private deployment observer guard and bounded install | Historical private-guard bounded install transaction (blocked before target staging; superseded by Debian package and SSH deploy in `#189` / `#190`) | `SIGNED (owner, 2026-12-23)` | [owner sign-off](https://github.com/zucch1/android-auto-jetson/issues/195#issuecomment-7984924769), [docs/deploy.md](deploy.md), [#190](https://github.com/zucch1/android-auto-jetson/issues/190) |

## Out-of-scope items (not claimed)

Every out-of-scope boundary from the original plan and
[#196](https://github.com/zucch1/android-auto-jetson/issues/196) is explicitly
**not claimed** by v1.0:

- **No modification of `infotainment-plan` and no production UI, autostart, or
  settings integration.** Production UI, autostart, and settings work belong to
  a separate authorized plan outside this repository.
- **No claim of Google certification, official Android Auto SDK status, or
  production road approval.** The protocol implementation is
  reverse-engineered and carries compatibility risk across phone updates.
- **No claim of physical microphone, voice/hotword, HFP/HSP call control, SCO
  voice audio, or physical touch/HMI qualification.** Minimal HFP/HSP presence
  is used solely to satisfy the phone's wireless RFCOMM handoff prerequisite
  and grants no call, voice, or HFP qualification claim.
- **No phone-hosted hotspot or Wi-Fi Direct / P2P wireless transport.** Only
  receiver-hosted 5 GHz WPA2 AP mode is in scope.
- **No fabricated vehicle sensor values, production display ownership,
  vehicle/power/telemetry/map authority, Binder dependency, or high-rate
  audio/video over D-Bus.**
- **No BSP, kernel, or device-tree update inside the Debian application
  package.** The RTL8822CE Wi-Fi driver rebuild stays an explicit operator step
  ([docs/jetson-wifi-driver.md](jetson-wifi-driver.md)).
- **No claim of physical HDMI audio audibility or physical A/V sync.**
  Recorded audio and A/V sync measurements use software endpoints.
- **No cryptographic proof against a spoofed wired USB identifier.** Wired
  phone trust is bounded by physical port access and USB/AOA identity; real
  phones use labeled TLS encryption-only compatibility mode
  ([SECURITY.md](../SECURITY.md)).

## Known limitations

- **Software-endpoint A/V and audio measurements:** A/V sync and audio latency
  gates measure software endpoints, not physical display scanout or speaker
  audibility ([docs/qualification/wireless.md](qualification/wireless.md),
  [#58](https://github.com/zucch1/android-auto-jetson/issues/58)).
- **TLS compatibility mode and wired identity boundary:** Live phone projection
  uses TLS 1.2 encryption-only compatibility mode paired with transport-bound
  approved-phone admission; spoofed USB identifiers remain a physical-access
  limitation ([SECURITY.md](../SECURITY.md)).
- **Hardware decode latency and software fallback (Task 13):** Task 9 hardware
  decode measured p95 36.09 ms against the original 33 ms probe target, and
  software fallback (`openh264dec`) was not qualified
  ([docs/capability-gate.md](capability-gate.md)).
- **Operator Wi-Fi driver rebuild for channel 36:** Stock Jetson RTL8822CE
  drivers relocate channel 36 to 44; fixed channel 36 requires the documented
  operator driver rebuild ([docs/jetson-wifi-driver.md](jetson-wifi-driver.md)).
- **1440p60 is not qualified:** The one 10-minute drive test at 1440p60 with
  H.265 over Wi-Fi failed on two short A/V spikes, each a very large picture
  that arrived late. The profile stays selectable
  ([#79](https://github.com/zucch1/android-auto-jetson/issues/79#issuecomment-8090235163)).
- **External HFP prerequisite for wireless handoff:** Wireless admission
  requires an active Bluetooth HFP link owned by infotainment or an explicit
  operator test helper ([docs/qualification/wireless-recovery-qa.md](qualification/wireless-recovery-qa.md)).
- **Target environment stalls:** Wired audio write stalls
  ([#154](https://github.com/zucch1/android-auto-jetson/issues/154)) and Jetson
  NVMe I/O stalls
  ([#90](https://github.com/zucch1/android-auto-jetson/issues/90)) remain open.
  The wired two-hour soak passed with its logs in RAM.
- **Historical head-unit credential in Git history:** Pre-2026-10-10 Git
  history retains a removed public compatibility key; counsel review and local
  copy cleanup remain open before tagging
  ([#194](https://github.com/zucch1/android-auto-jetson/issues/194),
  [third_party/compat-credentials/README.md](../third_party/compat-credentials/README.md)).
- **Native-only receiver builds:** `jetson-aarch64` cross-builds verify the
  sysroot subset; full receiver binaries and `.deb` packages are built natively
  on ARM64 ([docs/debian-package.md](debian-package.md)).

## Follow-ups

The following items are outside v1.0, in v1.0 without a row in the tables
above, or still waiting for an owner scope decision, per
[#196](https://github.com/zucch1/android-auto-jetson/issues/196). None are
claimed complete for v1.0:

- **Not on the v1.0 path:**
  - Audio quantum tuning ([#80](https://github.com/zucch1/android-auto-jetson/issues/80),
    [docs/audio-quantum.md](audio-quantum.md))
  - Screen description follow-up ([#86](https://github.com/zucch1/android-auto-jetson/issues/86))
  - 1440p60 qualification ([#79](https://github.com/zucch1/android-auto-jetson/issues/79))
  - Sync on the real speakers and screen ([#58](https://github.com/zucch1/android-auto-jetson/issues/58#issuecomment-8108017357); owner, 2026-12-26)
  - Open post-v1.0 follow-up ([#61](https://github.com/zucch1/android-auto-jetson/issues/61))
- **In v1.0 without a row above:** car sensors to Android Auto
  ([#431](https://github.com/zucch1/android-auto-jetson/issues/431)). The owner
  [put them in scope on 2026-12-14](https://github.com/zucch1/android-auto-jetson/issues/431#issuecomment-7695942243);
  only research is done.
- **Unsettled milestone item (owner decides before v1.0 freeze):** keeping
  in-flight wired audio through a stall
  ([#232](https://github.com/zucch1/android-auto-jetson/issues/232)).

## Final verification wave (F1-F4)

All four verification gates run after all v1.0 evidence and reduced-scope
sign-offs are in place. All four must reach `APPROVED` and link to a non-empty
evidence file under `docs/evidence/` or `docs/qualification/` recording the
executed commands and exit codes.

| Gate | Scope | Status | Evidence |
| --- | --- | --- | --- |
| `F1` | Plan compliance audit (all requirements evidenced, guardrails intact, reduced-scope sign-offs verified) | `PENDING` | [#195](https://github.com/zucch1/android-auto-jetson/issues/195) |
| `F2` | Code quality review (C++20 boundaries, AASDK isolation, IPC/helper privileges, tests, pinned deps) | `PENDING` | [#195](https://github.com/zucch1/android-auto-jetson/issues/195) |
| `F3` | Agent-executed real-device QA on installed Jetson release (wired/wireless projection, recovery, soaks, rollback) | `PENDING` | [#191](https://github.com/zucch1/android-auto-jetson/issues/191), [#195](https://github.com/zucch1/android-auto-jetson/issues/195) |
| `F4` | Scope fidelity (every out-of-scope guardrail verified, withdrawn claims omitted from compliance claims) | `PENDING` | [#195](https://github.com/zucch1/android-auto-jetson/issues/195) |

## Evidence index

| Artifact / Area | State | Location / Tracker |
| --- | --- | --- |
| v1.0 readiness tracker | Open | [#196](https://github.com/zucch1/android-auto-jetson/issues/196) |
| Capability gate (Task 13 snapshot) | Continuation (`owner-signed-reduced-scope`) | [docs/capability-gate.md](capability-gate.md), [docs/capability-gate.json](capability-gate.json) |
| Protocol provenance and notices | Verified (host/CI) | [PROVENANCE.md](../PROVENANCE.md), [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) |
| Protobuf and wire conformance audits | Verified (host/CI) | [docs/evidence/protobuf-audit-report.md](evidence/protobuf-audit-report.md), [docs/evidence/wire-conformance-matrix.md](evidence/wire-conformance-matrix.md) |
| Wired qualification runbooks and package | Complete (`#188`) | [docs/qualification/wired.md](qualification/wired.md), [docs/qualification/wired-live-qa.md](qualification/wired-live-qa.md), [docs/qualification/wired-recovery-qa.md](qualification/wired-recovery-qa.md), [docs/qualification/wired-perf-runbook.md](qualification/wired-perf-runbook.md), [#188](https://github.com/zucch1/android-auto-jetson/issues/188) |
| Wireless qualification package and recovery | Pending (`#186`, `#187`) | [docs/qualification/wireless.md](qualification/wireless.md), [docs/qualification/wireless.json](qualification/wireless.json), [docs/qualification/wireless-recovery-qa.md](qualification/wireless-recovery-qa.md), [#186](https://github.com/zucch1/android-auto-jetson/issues/186), [#187](https://github.com/zucch1/android-auto-jetson/issues/187) |
| GPU video and higher profiles | Pending (`#85`); 1440p60 after v1.0 (`#79`) | [docs/gpu-video.md](gpu-video.md), [docs/video-pipeline.md](video-pipeline.md), [#85](https://github.com/zucch1/android-auto-jetson/issues/85), [#79](https://github.com/zucch1/android-auto-jetson/issues/79) |
| Managed mode, audio, and nav handoff | Pending (`#269`, `#235`, `#430`) | [docs/resource-handoff.md](resource-handoff.md), [docs/installation-modes.md](installation-modes.md), [#269](https://github.com/zucch1/android-auto-jetson/issues/269), [#235](https://github.com/zucch1/android-auto-jetson/issues/235), [#430](https://github.com/zucch1/android-auto-jetson/issues/430) |
| Security policy and TLS credentials | Open pre-tag items (`#194`) | [SECURITY.md](../SECURITY.md), [docs/tls-credentials.md](tls-credentials.md), [third_party/compat-credentials/README.md](../third_party/compat-credentials/README.md), [#194](https://github.com/zucch1/android-auto-jetson/issues/194) |
| Packaging, deploy, rollback, and release | Pending live Jetson qual (`#191`) | [docs/debian-package.md](debian-package.md), [docs/deploy.md](deploy.md), [docs/release.md](release.md), [#191](https://github.com/zucch1/android-auto-jetson/issues/191) |
| Infotainment integration contract | Published (`#192`, `#221`) | [docs/INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md), [docs/dbus/org.custom.AndroidAutoReceiver1.xml](dbus/org.custom.AndroidAutoReceiver1.xml), [docs/dbus/org.custom.AndroidAutoSystemHelper1.xml](dbus/org.custom.AndroidAutoSystemHelper1.xml) |
| Readiness report and F1–F4 verification | Pending (`#195`) | [docs/READINESS.md](READINESS.md), [tools/readiness/check.py](../tools/readiness/check.py), [#195](https://github.com/zucch1/android-auto-jetson/issues/195) |
