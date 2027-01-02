<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Android Auto Infotainment Integration Contract

- **Contract version:** `1.27.0`
- **Receiver D-Bus contract:** `org.custom.AndroidAutoReceiver1` (`1.32.0`)
- **System helper D-Bus contract:** `org.custom.AndroidAutoSystemHelper1` (`1.10.0`)
- **Video socket ABI:** `AF_UNIX` `SOCK_SEQPACKET`, protocol version `1` (data header v1 / v2 profile-bearing)
- **Input socket ABI:** `AF_UNIX` `SOCK_SEQPACKET`, protocol version `1`

Document version `1.27.0` covers receiver `1.32.0` and helper `1.10.0`, including the draft [audio handoff](#audio-handoff-draft) (#235), [managed Bluetooth keep-profile](#managed-bluetooth) (#535), [approving a phone on a slow disk](#approving-a-phone-on-a-slow-disk) (#90), [driving limits](#driving-limits) (#431), [saving on a slow disk](#saving-on-a-slow-disk) (#392), the [controlled restart in managed mode](#controlled-restart-in-managed-mode) (#495), [automatic GPU video](#automatic-video) (#186), the 1080p60 offer for [`nvdec_cpu`](#1080p60-with-nvdec_cpu) (#483), [touch scaling in the receiver](#display-geometry-and-input-mapping) (#486), [managed wired approval](#managed-wired-approval) (#455), [managed sleep](#managed-sleep), [token-bound managed input admission](#managed-screen-gate-and-two-consumers) (#441) and [managed Bluetooth](#managed-bluetooth) (#269).

This document is the versioned integration boundary between `zucch1/android-auto-jetson` (Android Auto receiver, AA) and `zucch1/infotainment` (Mazda6 head unit, on the Jetson at `~/Desktop/infotainment`). `tools/contract/check_integration.py` enforces agreement between this document and the in-tree source for the contract SemVer and section structure, receiver and system-helper D-Bus XML and C++ identity constants (`Contract.hpp`, `BusService.hpp`), custom receiver error names and max D-Bus message size, AF_UNIX video/input framing constants, the documented field offsets in the video-frame, input and limits encoders plus the video-frame decoder's timestamp read, and socket paths; for the helper's `aa-system-helper.service` it enforces the single-valued `[Service]`/`[Unit]`/`[Install]` directives it names (service user/group, `ExecStart`, `StateDirectory`, `LimitCORE`, `NoNewPrivileges`, `Requires=`/`After=dbus.service`, `WantedBy=multi-user.target`) and the **effective** `UnsetEnvironment=` list (a later empty assignment resets it); for `aa-receiver.service` it checks the documented session and restart directives in Section 5; for `org.custom.AndroidAutoSystemHelper.conf` it enforces the **effective** policy — evaluated in document order, last matching rule wins — as default-deny for reference plus a root-only `own` allow, and fails closed on any policy shape it does not model; and it requires every in-tree backticked file path to exist. It does not verify every decoder field offset or the ordering of decoder reads (the encode/decode round trip is covered by the video codec and input socket unit tests under tests/, not by this checker), wildcard D-Bus rules or top-level directives other than `<policy>` such as `<include>`/`<includedir>` (both rejected as unsupported), the unit hardening directives outside the checks above, D-Bus policy rules outside that modelled shape or bus-name scope, or any behavioural prose, runtime sequence, or external `zucch1/infotainment` checklist item — those are reviewed manually.

---

## 1. Ownership and Scope Boundaries

Android Auto is a separate subproject of the head unit. It arrives when ready, and nothing in infotainment waits for it or depends on it at boot.

### Infotainment owns

- **Screen and app host:** Display ownership and window/surface composition (Weston `ivi-shell` or Qt Wayland Compositor, still undecided; see `zucch1/infotainment#9`).
- **Audio sources, volume, focus, and output routing:** Master volume, PipeWire/WirePlumber routing to vehicle outputs, and system-wide audio focus arbitration.
- **Bluetooth HFP link:** The Hands-Free Profile (`0000111e`, WirePlumber on RFCOMM channel 7). AA never pages, connects, disconnects, cancels pairing, or removes Bluetooth devices.
- **All user-facing prompts:** Wired and wireless enrolment yes/no dialogs and Bluetooth numeric-comparison confirmation. Infotainment's UI is the single registered D-Bus consumer; AA ships only minimal reference consumers (`tools/dummy-display/main.cpp`, `tools/wired-enrol/main.cpp`) for tests and owner bring-up.

### Android Auto owns

- **Session D-Bus control contract:** `org.custom.AndroidAutoReceiver1` (`docs/dbus/org.custom.AndroidAutoReceiver1.xml`).
- **AF_UNIX video and input framing ABI:** `include/aa/ipc/VideoSocket.hpp`, `include/aa/ipc/VideoChannel.hpp`, `include/aa/ipc/InputSocket.hpp`, `include/aa/ipc/InputChannel.hpp`.
- **Consumer decode helper:** `libaareceiver-consumer` (`include/aa/consumer/Decode.hpp`).
- **Privileged system helper and replacement API:** `aa-system-helper` (`docs/dbus/org.custom.AndroidAutoSystemHelper1.xml`, `docs/system-helper.md`).
- **Autostart of its own units:** System and user units shipped by AA packaging.
- **Privacy and redaction rules:** Enforced across logs, D-Bus events, trust stores, and evidence exports (`tools/qualification/check_privacy.py`).

No claim of Google certification, official SDK status, road approval, microphone/voice/HFP-call qualification, or physical touch/HMI qualification is made.

---

## 2. Session D-Bus Control Contract

Control and status only. Audio, video, and every other high-rate stream stay off D-Bus.

| Field | Value |
| --- | --- |
| Bus | Session D-Bus (`DBUS_SESSION_BUS_ADDRESS`) |
| Service name | `org.custom.AndroidAutoReceiver` |
| Object path | `/org/custom/AndroidAutoReceiver` |
| Interface | `org.custom.AndroidAutoReceiver1` |
| Contract SemVer | `1.32.0` |
| Authority XML | `docs/dbus/org.custom.AndroidAutoReceiver1.xml` |
| Schema validator | `tools/ipc/dbus_contract.py` (`tools/ipc/dbus_contract_schema.py`) |
| Max message bytes | `65536` (`64 KiB`, `kMaxMessageBytes` in `src/ipc/dbus_adapter/BusWire.hpp`) |

### Authorization and Single-Consumer Rule

- Exactly one registered session consumer may hold projection control at a time (`include/aa/ipc/Control.hpp`, `include/aa/ipc/PeerCredentials.hpp`).
- **Calls available before registration:** `GetState`, `GetCapabilities`, `GetExtendedCapabilities` (`1.8.0`), `Ping`, `org.freedesktop.DBus.Properties` reads (`Get` / `GetAll` for `ContractSemVer`), and `org.freedesktop.DBus.Introspectable.Introspect` do not require a registered consumer (`src/ipc/dbus_adapter/ControlDispatcher.cpp`). `RegisterConsumer` is the one call that *creates* the registration: a caller that runs as the session UID and currently owns the `consumer_name` it supplies may register even while no consumer is active (`ControlService::register_consumer`; it rejects a second registration with `Error.ConsumerRejected`). Every other method requires the caller to be the active registered consumer.
- The caller must run as the active session Unix UID (`GetConnectionUnixUser`) and currently own `consumer_name` (`GetNameOwner`). Unknown callers, wrong UIDs, unowned names, and forged replies (including forged replies followed by a timeout) fail closed with `Error.PeerUnauthorized`. For `RegisterConsumer` (and UID lookup during `admit()`), a failed session-bus identity lookup fails closed (never registering or admitting the caller), emits `DiagnosticEvent("warning", "peer_lookup_failed", 0)`, and reports `org.freedesktop.DBus.Error.Failed` so consumers can distinguish a retryable lookup failure from an authorization refusal. For an already-registered consumer, a failed owner lookup during `require_consumer()` tears down the registration (`consumer_owner_lost`) and returns `Error.ConsumerRejected`, so the consumer must register again.
- The session bus socket is authenticated via `SO_PEERCRED` (caller UID or root) before any D-Bus byte is sent; when `DBUS_SESSION_BUS_ADDRESS` carries `guid=`, the server GUID must match (`docs/system-helper.md`).
- Owner-loss reconciliation (`ControlService::refresh_consumer_owner`) runs at least once per second; loss of `consumer_name` stops projection, closes pending pairing requests, and tears down consumer authority.
- Messages larger than `65536` bytes are drained and dropped without a reply, emitting `DiagnosticEvent` (`dbus_message_dropped`, rate-limited to once per 10 s after the first drop).

### Versioning Rules

- The **major** version is encoded in the interface name (`org.custom.AndroidAutoReceiver1`, `kContractMajor = 1` in `include/aa/ipc/Contract.hpp`). Any unsupported major (e.g., `org.custom.AndroidAutoReceiver2`) fails closed with `org.custom.AndroidAutoReceiver1.Error.UnsupportedContractMajor`.
- The **minor** version grows for backwards-compatible additions (methods, signals, typed errors, capability keys). `1.1.0` added `GetPairingCandidate`, `Error.NotWiredCandidate`, and `Error.NotDurable`. `1.2.0` added `ListPhones`, `GetPairingOutcome`, `PairingCompleted`, and capability keys `phones.list` / `pairing.outcomes`. Consumers can use the `ContractSemVer` property or `GetCapabilities` to detect those additions. `1.3.0` adds `SetProjectionMode` and `SetTransportEnabled`. Use their respective keys in `GetCapabilities` because standalone receivers may implement only the original projection controls. Release note for `1.3.0`: on the packaged supervisor, which starts in `pairing_only`, a `1.2.0` consumer's `StartProjection` now returns `Error.IllegalTransition` until `SetProjectionMode("projection_ready")`. It used to succeed without starting media, because pairing-only never projected. `1.4.0` adds video preferences and status on the packaged supervisor. Look for `video.settings`. `1.5.0` adds content margins. Look for `display.live_margins`. `1.6.0` (#335) adds the optional `reason` key to `GetContentMarginsStatus` (`offer_unchecked`, see [Content margins](#content-margins)). Release note for `1.6.0`: `SetContentMargins` returns `org.freedesktop.DBus.Error.InvalidArgs` for panes below a quarter of the stream width or a third of its height. `1.5.0` accepted any pane with one drawable pixel. Method, signature and error type are unchanged. `1.7.0` (#347) adds the `available` key to `ListVideoOptions` profile rows, a saved-profile row with `available=false` when the receiver's flags no longer offer the saved profile, and the `video_profile_unavailable` `DiagnosticEvent` (see [Video preferences](#video-preferences)). Release note for `1.7.0`: the packaged supervisor no longer attempts phone sessions while the saved profile is unavailable, and `profile.status` reads `profile_unavailable` from the first refused attempt of the projection request. `1.8.0` (#221, #86) adds `GetDisplayDescription` and `SetDisplayDescription` on the packaged supervisor. Look for `display.description` in the new `GetExtendedCapabilities`. It also adds the optional `width_margin` and `height_margin` keys and the `offer_refused` reason to `GetContentMarginsStatus`, and the `screen_offer_refused` `DiagnosticEvent`. Release note for `1.8.0`: `GetCapabilities` is frozen at its `1.6.0` keys (at most 16 entries, which `1.4.0`–`1.7.0` clients enforce), and every key added from `1.8.0` on is only in `GetExtendedCapabilities`. A consumer that never calls `SetDisplayDescription` sees the same advertised screen as before. The supervisor accepts the same `--screen-*` operator flags as the wired receiver; without them it advertises the old default (`density` 160 and nothing else). `SetContentMargins` now also counts stream margins against the pane floor, which only matters when an operator or consumer has set them. `1.9.0` (#221, #343) adds `SetDayNight` and `GetDayNight`. Look for `display.day_night` in `GetExtendedCapabilities`. Release note for `1.9.0`: the receiver no longer sends `ui_theme` in a live `UpdateUiConfig`, because it stalls the phone's video (#343). Day and night now go through the night-mode sensor (see [Day/night](#daynight)), live and at every session start. A consumer that never calls `SetDayNight` gets day, as before. No `1.8.0` method sent a theme, so no existing call changes. The operator's `--screen-theme` flag still sets `ui_theme` in service discovery at session start; it is deprecated in favour of `SetDayNight`. `1.10.0` (#221) adds `ApplySettingsNow` and `GetApplyStatus` on the packaged supervisor. Look for `settings.apply_now` in `GetExtendedCapabilities` (see [Apply now](#apply-now)). It also adds the `settings_applied`, `settings_apply_partial` and `settings_apply_failed` `DiagnosticEvent`s and a new `apply_class` key: on each `ListVideoOptions` row, `apply_class.path` and `apply_class.profile` in `GetVideoSettings`, and `apply_class` with `apply_class.*` field keys in `GetDisplayDescription`. Release note for `1.10.0`: `apply_class` says how `ApplySettingsNow` applies a setting: `live`, `live_gap` or `reconnect`. The existing `takes_effect` keys keep their `next_session` value, because without `ApplySettingsNow` nothing changes: every setter still applies at the next phone session (the video path at the next `StartProjection`). Method signatures are unchanged. `1.11.0` (#221) adds `GetRuntimeSettings`, `SetRuntimeSetting` and `ResetRuntimeSetting` on the packaged supervisor. Look for `settings.runtime` in `GetExtendedCapabilities` (see [Runtime settings](#runtime-settings)). Release note for `1.11.0`: a consumer that never calls `SetRuntimeSetting` gets exactly the operator flags as before, and the wired worker is launched with the same arguments as before. `ApplySettingsNow` now also restarts the session for a changed non-live runtime setting of the running transport. Apply-now note (#361, same version): the `worker_backlog` reason is gone, and `link_reset` now means the replaced wired link does not advertise the batch's latest insets (a new link advertises them otherwise). `1.12.0` adds `SetScreenVisible` for [screen visibility](#screen-visibility). `1.13.0` adds `SetLocationProvider` and `PushLocation` for optional [GNSS sharing](#gnss-sharing). Feature-detect `sensor.location` with `GetExtendedCapabilities`. `1.14.0` adds `SetNavigationFocus` and `GetNavigationFocus` for [navigation focus](#navigation-focus) under the extended key `navigation.focus`.

Receiver `1.15.0` adds `resources.mode=standalone` to `GetExtendedCapabilities` only. Helper `1.7.0` checks the installation before opening any backend. Neither interface adds a method. A managed test start verifies the installed set and exits before D-Bus. See [installation modes](installation-modes.md).

Receiver `1.16.0` (#269, row 3) adds the [resource grant core](#resource-grants) (`GetResources`, `GrantResource`, `RefuseResource`, `RevokeResource`, `GetGrant`, `ReleaseAll`, `ResumeGrants`, signal `ResourceChanged`, errors `Error.StaleIncarnation` and `Error.StaleState`, and extended keys `resources.control`, `resources.incarnation`, `resources.wifi`, `resources.bluetooth`, `resources.audio`, `resources.screen`). Standalone receivers keep reporting `resources.mode=standalone` and refuse every grant method with `Error.IllegalTransition`; production managed mode stays off until row 10. `1.17.0` (#269, row 4) adds `StartSession`, `ListAttachedPhones`, signal `PhonesChanged`, and `resources.start_session` for [managed session selection](#managed-session-selection). `1.18.0` (#269, row 5) adds `ConfirmScreenRetired` and `resources.screen_gate` for [managed screen gate and two consumers](#managed-screen-gate-and-two-consumers). `1.19.0` (#269, row 6, with helper `1.8.0` `GetBaselineV1`) wires the [managed Wi-Fi](#managed-wi-fi) backend. `1.20.0` (#269, row 7, with helper `1.9.0` `GetBluetoothBaselineV1` and adoption RPCs) adds `AdoptBondedPhone` and `LookupPhone` for [managed Bluetooth](#managed-bluetooth). `1.21.0` (#441) adds `screen.open_token` and `kInputKindBind` (`3`) on `input.sock`. `1.22.0` (#269, row 9) adds `resources.sleep` and transport-retirement barriers for [managed sleep](#managed-sleep).
Receiver `1.23.0` (#455) adds [managed wired approval](#managed-wired-approval): in managed mode the receiver emits `PairingRequest` itself when a never-approved USB phone is refused, and the consumer answers with the existing `GetPairingCandidate`, `ConfirmPhonePairing` and `CancelPhonePairing`. No method, signal, error or capability key is added.
Receiver `1.24.0` (#486) scales touch to the phone's picture size. Release note for `1.24.0`: `input.sock` keeps its 1280x720 space and framing, and a consumer that follows [Display geometry and input mapping](#display-geometry-and-input-mapping) changes nothing. A consumer that sent stream pixels itself to make taps land at another size must stop doing so when `ContractSemVer` is `1.24.0` or later, or its touches are scaled twice. Nothing changes in a 1280x720 stream. No D-Bus member is added.
Receiver `1.25.0` (#186) adds `ReportVideoSupport` and the extended capability `video.support`. A display that reports zero-copy support gets the GPU path and a 1080p60 offer from the `automatic` choices. See [automatic video](#automatic-video). Without a report nothing changes.

Receiver `1.26.0` (#483) lets `ReportVideoSupport` take `nvdec_cpu`, under the extended capability `video.support.nvdec_cpu`. A display that reports it and has that path chosen explicitly gets the 1080p60 offer from the `automatic` profile. See [1080p60 with `nvdec_cpu`](#1080p60-with-nvdec_cpu). Method signatures are unchanged, and without the new report nothing changes.

Receiver `1.27.0` (#495) carries out the [controlled restart in managed mode](#controlled-restart-in-managed-mode). Earlier versions accepted it there and kept the old phone session running. No method, signal, error or capability key is added, and standalone is unchanged.

Receiver `1.28.0` (#392) answers a settings setter within about 250 ms when the disk stalls, instead of holding the call and every other call until the disk recovers. The getters gain a `save` key, and `settings_save_failed` reports a save that fails after the reply. See [Saving on a slow disk](#saving-on-a-slow-disk). Release note for `1.28.0`: a successful reply no longer always means the change is on disk. Read `save` when that matters. Method signatures are unchanged.

Receiver `1.29.0` (#431) keeps Android Auto's typing and screens unlocked while the car moves, and adds the runtime setting `driving_limits` to turn the phone's own limits back on. See [Driving limits](#driving-limits). Release note for `1.29.0`: `speed_mm_s` in `PushLocation` no longer reaches the phone unless `driving_limits` is `on`, and `GetRuntimeSettings` has a row whose `transport` is `both`. No D-Bus member is added.

Receiver `1.30.0` (#90) answers a wired `ConfirmPhonePairing` within about 250 ms when the disk stalls, with the new `Error.ApprovalPending`, instead of holding the call and every other call until the disk recovers. See [Approving a phone on a slow disk](#approving-a-phone-on-a-slow-disk). Release note for `1.30.0`: a consumer must not treat this error as a refusal. Wait for the pairing outcome. No D-Bus member is added.

Receiver `1.31.0` (#535, with helper `1.10.0`) keeps the Android Auto Bluetooth RFCOMM profile registered in managed mode after its first grant and refuses connections per connection while no `bluetooth` grant is live, instead of calling `UnregisterProfile` on revoke, session end, receiver end or registration loss (avoiding the kernel 6.8 `rfcomm` deadlock when a phone connects as the listening socket closes). Release note for `1.31.0`: a `bluetooth` release is proven when helper `1.10.0` confirms `GetBluetoothBaselineV1` = `3` (`refusing`: no connection held and refusing), after `Execute(12)` (`retire_bluetooth`); an older `1.9.0` helper (`1`, `clean`) is never mistaken for release proof, and after a helper restart the first check reports `unproven` before a later check accepts the returning helper's `refusing` baseline. Infotainment relies on the resource state, not on the profile being unregistered. No receiver D-Bus member is added; standalone is unchanged.

Receiver `1.32.0` (#235, #269) adds the control side of the [audio handoff](#audio-handoff-draft): `OpenAudio`, `ConfirmAudioRetired`, `ReplyAudioFocus`, `SetAudioFocus` and the signals `AudioFocusRequested` and `AudioStateChanged`. It is a **draft that no installed receiver offers**. Release note for `1.32.0`: use these members only if `GetExtendedCapabilities` has `audio.handoff.draft` with exactly the revision you were built for. Without that key they fail `Error.IllegalTransition` and nothing else changes.
- The **patch** version fixes behavior or wording without changing wire shape.

### Receiver Methods

| Method | In | Out | Notes |
| --- | --- | --- | --- |
| `RegisterConsumer` | `s` | `t` | Registers caller owning `consumer_name` as the exclusive session consumer; returns `consumer_id`. |
| `UnregisterConsumer` | `` | `` | Drops caller's registration and stops projection first. |
| `StartProjection` | `` | `` | Opens projection control for the registered consumer. On the supervisor, requires projection-ready and at least one enabled transport. |
| `SetScreenVisible` | `b` | `` | Since `1.12.0`. Hide or show the picture and input without ending projection. See [Screen visibility](#screen-visibility). |
| `StopProjection` | `` | `` | Closes projection control and retires the wired or wireless projection (see Section 7). |
| `RequestAddPhone` | `` | `t` | Issues a one-time `request_id` (`PairingGate::kMaxPending = 8`, `kIssuedBudget = 64` per gate lifetime) and emits `PairingRequest`. Wireless: also prepares and binds a peer, which is refused unless the helper observes one unambiguous device (enrolment sequence, step 1). A phone that is already approved is refused at once. |
| `ConfirmPhonePairing` | `t` | `` | Wireless: opens the 60 s comparison window and emits `PairingOpened`. Wired: commits candidate after `GetPairingCandidate` (`Error.NotDurable` if directory `fsync` fails, `Error.ApprovalPending` since `1.30.0` while a [slow disk](#approving-a-phone-on-a-slow-disk) is still saving). |
| `CancelPhonePairing` | `t` | `` | Cancels pending request or closes open pairing window without persisting approval. |
| `ForgetPhone` | `t` | `` | Forgets paired `phone_id`. Wireless: also rotates shared AP credentials and demotes the bond to `revoked-bonds` without removing the BlueZ pairing; on the wired control service (no helper backend) it is a local-store revocation only. See partial-outcome semantics below. |
| `GetState` | `` | `st` | Available before registration. Returns `projection_state` (`"stopped"` or `"projecting"`) and active `consumer_id` (`0` if none). |
| `GetCapabilities` | `` | `a{ss}` | Available before registration. Base capability map: `contract.interface`, `contract.semver`, `consumer.exclusive`, `pairing.one_time_request_ids`, `pairing.outcomes`, `phones.list`, `display.viewport`, `diagnostics.events`. See the runtime capability keys below. Frozen at the `1.6.0` keys, at most 16 entries, so that `1.4.0`–`1.7.0` clients can still read it. Keys added from `1.8.0` on are only in `GetExtendedCapabilities`. |
| `SetDisplayViewport` | `uuu` | `` | Validates and stores consumer-reported `width` (`1..8192`), `height` (`1..8192`), `dpi` (`1..2000`). Does not negotiate stream or input geometry (see Section 3). |
| `Ping` | `` | `t` | Available before registration. Liveness probe returning receiver monotonic clock in nanoseconds. |
| `GetPairingComparison` | `t` | `a{ss}` | Consumer-only retrieval during an **open** wireless enrolment window (after `ConfirmPhonePairing` / `PairingOpened`): `challenge_id`, `comparison` (6 digits), `address`, `adapter`. Never broadcast. |
| `RespondPairingComparison` | `ttb` | `` | Explicit human accept/reject for `request_id` and `challenge_id`. One-use. Acknowledges the answer; bond verification and durable approval can complete afterwards. |
| `GetPairingCandidate` | `t` | `a{ss}` | Consumer-only wired candidate description (`1.1.0`, `docs/wired-enrolment.md`): `transport` (`"wired"`), `label` (per-process pseudonym, no persistent `phone_id`), `strength`. Fails `Error.NotWiredCandidate` on wireless requests. |
| `RequestIdrRecovery` | `` | `` | Requests a fresh video IDR keyframe from the phone while projecting. Accepted only when the request will reach the phone: the phone session's video is projecting (#204). That includes a wireless session still negotiating whose video has already started, so startup recovery can be asked for before `active`. A session that is `active` (or `degraded`) without projecting video is refused with `IllegalTransition`. In projection mode a running wired session accepts it too. |
| `ListPhones` | `` | `aa{ss}` | Consumer-only redacted list of approved phones (`1.2.0`, `phones.list`). Each entry contains `phone_id` (decimal `uint64` for `ForgetPhone`), `label` (per-process pseudonym, never raw addresses/serials/ports), `transport` (`"wired"`, `"wireless"`, `"opaque"`), and `strength` (`last_seen` omitted under store schema v3). |
| `GetPairingOutcome` | `t` | `s` | Consumer-only outcome query for `request_id` (`1.2.0`, `pairing.outcomes`), reporting whether the approval/retraction was durable. Outcome records are in-memory, scoped to the issuing registration, and live only for the receiver's lifetime (bounded to 64 entries; lost on restart). Returns `"pending"`, `"approved"`, `"approved_commit_failed"`, `"not_durable"`, `"retracted"`, `"retraction_failed"`, `"rejected"`, `"cancelled"`, `"expired"`, or `"failed"`. Fails `Error.MalformedRequest` on zero/unknown `request_id` and `Error.PeerUnauthorized` on a `request_id` issued to a different registration. |
| `SetProjectionMode` | `s` | `` | Sets `pairing_only` or `projection_ready`. Entering pairing-only stops projection. Projection-ready validates the provisioned HU credential and opens the media listeners. |
| `SetTransportEnabled` | `sb` | `` | Sets `wired` or `wireless` independently. Disabling the current transport, or disabling both while waiting, stops projection. |
| `ListVideoOptions` | `` | `aa{ss}` | Lists path and profile options with recommendations. |
| `GetVideoSettings` | `` | `a{ss}` | Reads saved choices, the session plan and observed results. |
| `SetVideoPath` | `s` | `` | Saves a path for the next projection start. |
| `SetVideoProfile` | `s` | `` | Saves a profile for the next phone session. |
| `ReportVideoPath` | `tssb` | `` | Reports the running path or a refusal. The Boolean marks a display command-line override. |
| `ReportVideoSupport` | `ss` | `` | `1.25.0` (#186). Reports before projection whether this display can run `gpu_zero_copy` or, since `1.26.0` (#483), `nvdec_cpu`. Arguments are the path and a cause; an empty cause means usable. See [automatic video](#automatic-video). |
| `SetContentMargins` | `uuuuuu` | `s` | Stores margins given as stream width, height, top, bottom, left and right. Returns the initial outcome. |
| `GetContentMarginsStatus` | `` | `a{ss}` | Reads the last outcome and the current stream geometry. |
| `GetDisplayDescription` | `` | `a{ss}` | Reads the saved request, the operator defaults, the plan for the next session and what the current session advertised. |
| `SetDisplayDescription` | `a{ss}` | `` | Replaces the consumer's screen description fields. Applies at the next phone session. |
| `SetNavigationFocus` | `s` | `` | `1.14.0`. Choose `phone` or `head_unit` for spoken guidance. |
| `GetNavigationFocus` | `` | `a{ss}` | `1.14.0`. Read [navigation focus](#navigation-focus) policy and latest phone intent. |
| `StartSession` | `tst` | `` | `1.17.0` (#269). Select an approved phone by receiver incarnation, transport and phone ID. Zero clears selection. |
| `ListAttachedPhones` | `` | `aa{ss}` | `1.17.0` (#269). Return currently observed approved phones. Each row contains only `phone_id` (decimal) and `transport`. |
| `ConfirmScreenRetired` | `ttt` | `` | `1.18.0` (#269, §4.4). Confirm decoder and GPU retirement for `(incarnation, number, attachment)` before the next video attachment opens the managed screen gate. |
| `AdoptBondedPhone` | `ss` | `t` | `1.20.0` (#269, §4.2). Managed, active consumer only. Adopt an infotainment-paired `(address, adapter)` bond under a live `bluetooth` grant; returns `phone_id`. |
| `LookupPhone` | `ss` | `t` | `1.20.0` (#269, §4.2). Managed, active consumer only. Return the approved `phone_id` for exact uppercase `(address, adapter)`, or `0` if not approved. |
| `GetResources` | `` | `a{ss}` | `1.16.0` (#269). Read per-resource grant state, `want_id`, remaining deadline, and raised barrier generation tied to `incarnation` and `registration`. |
| `GrantResource` | `tstta{ss}` | `t` | `1.16.0` (#269). Conditionally grant `(incarnation, resource, want_id, replaces, terms)` and return the strictly increasing per-resource grant number. |
| `RefuseResource` | `tsts` | `` | `1.16.0` (#269). Refuse a pending `want_id` with a closed-set refusal reason (`busy`, `user_declined`, `not_now`, `sleeping`, `policy`). |
| `RevokeResource` | `tstus` | `a{ss}` | `1.16.0` (#269). Acknowledge revocation of `(incarnation, resource, number, deadline_ms, reason)` immediately, shorten-only on retries, and return current status (`revoking`, `released`, or `unproven`). |
| `GetGrant` | `tst` | `a{ss}` | `1.16.0` (#269). Query active, closing, pending-replacement, or retired (last 64 per registration) grant state and reason. |
| `ReleaseAll` | `tus` | `a{ss}` | `1.16.0` (#269). Revoke all live grants, raise or retain the barrier generation, shorten deadlines if smaller, and return aggregate status (`released`, `revoking`, or `unproven`). |
| `ResumeGrants` | `tt` | `` | `1.16.0` (#269). Lower the raised barrier for exact `(incarnation, barrier)` generation (idempotent if already lowered for that generation). |
| `OpenAudio` | `tttuu` | `huu` | `1.32.0` (#235), [draft](#audio-handoff-draft). `(incarnation, grant, session, version, max_payload)`. Returns one connected `AF_UNIX` `SOCK_SEQPACKET` endpoint for this grant and phone session, the wire version and the payload limit. The only member that passes a file descriptor. |
| `ConfirmAudioRetired` | `ttts` | `` | `1.32.0` (#235), draft. `(incarnation, grant, session, proof)`: infotainment's output is quiet. `proof` is `drained` or `cancelled`. Repeating it does nothing. |
| `ReplyAudioFocus` | `tttttu` | `` | `1.32.0` (#235), draft. `(incarnation, registration, session, grant, request, state)`. Answer one `AudioFocusRequested` with an AAP focus state, 1–7. |
| `SetAudioFocus` | `tttu` | `` | `1.32.0` (#235), draft. `(incarnation, grant, session, state)`. Change the phone's audio focus without a request. |
| `SetLocationProvider` | `b` | `` | `1.13.0`. Declare a GNSS source before projection or withdraw sharing and clear the fix. |
| `PushLocation` | `a{ss}` | `` | `1.13.0`. Submit one [GNSS fix](#gnss-sharing) or clear the fix with an empty map. |
| `SetDayNight` | `s` | `` | `1.9.0`. Sets `day` or `night` through the night-mode sensor. Applies live and at every session start. |
| `GetDayNight` | `` | `a{ss}` | `1.9.0`. Reads `mode`, `takes_effect` (`live`) and `source` (`default` or `consumer`). |
| `GetExtendedCapabilities` | `` | `a{ss}` | `1.8.0`. Available before registration. Every capability key: the `GetCapabilities` keys plus those added from `1.8.0` on. At most 64 entries and 16 KiB. Call it when `contract.semver` is `1.8.0` or later; older receivers return `org.freedesktop.DBus.Error.UnknownMethod`. |
| `ApplySettingsNow` | `` | `s` | `1.10.0`. Applies the saved video and display settings to the running projection. Returns `next_session`, `nothing_to_apply` or `applying`. Fails `Error.ConsumerRejected` while no consumer is registered and `Error.PeerUnauthorized` when another caller holds the registration. |
| `GetApplyStatus` | `` | `a{ss}` | `1.10.0`. Reads the outcome of the last `ApplySettingsNow`. Fails `Error.ConsumerRejected` while no consumer is registered and `Error.PeerUnauthorized` when another caller holds the registration. |
| `GetRuntimeSettings` | `` | `aa{ss}` | `1.11.0`. One row per runtime setting: type, bounds, value, default, source and when a change takes effect. |
| `SetRuntimeSetting` | `ss` | `` | `1.11.0`. Validates and saves one setting by name. Live settings apply at once. |
| `ResetRuntimeSetting` | `s` | `` | `1.11.0`. Returns one setting to the operator default. |

### Runtime Capability Keys

Keys marked *extended* are only in `GetExtendedCapabilities`.

| Key | Value |
| --- | --- |
| `projection.mode` | `true` when `SetProjectionMode` is supported. |
| `projection.mode.current` | `pairing_only` or `projection_ready`. |
| `transport.control` | `true` when `SetTransportEnabled` is supported. |
| `transport.wired.enabled` | `true` or `false`. |
| `transport.wireless.enabled` | `true` or `false`. |
| `video.settings` | `true` when the video preference and status methods are available. |
| `video.support` | *Extended.* `true` when `ReportVideoSupport` is available (`1.25.0`). |
| `video.support.nvdec_cpu` | *Extended.* `true` when `ReportVideoSupport` also accepts `nvdec_cpu` (`1.26.0`). |
| `display.live_margins` | `true` when the content margin methods are available. |
| `display.live_margins.wired` | `next_session` on the packaged supervisor. Its wired worker applies margins at launch. |
| `display.description` | *Extended.* `true` when the display description methods are available. |
| `navigation.focus` | *Extended.* `true` supports navigation focus on wired and wireless. |
| `resources.mode` | *Extended.* `standalone` (since `1.15.0`; default) or `managed` (row-2 test admission only until row 10). |
| `resources.start_session` | *Extended.* `true` when managed session selection and attachment reporting are available (`1.17.0`). |
| `resources.sleep` | *Extended.* `true` when the managed sleep barrier includes transport retirement (`1.22.0`). |
| `resources.screen_gate` | *Extended.* `true` when the managed screen gate, serialized video attachments and `ConfirmScreenRetired` are available (`1.18.0`). |
| `resources.control` | *Extended.* `true` when the managed resource grant core is active (`1.16.0`). |
| `resources.incarnation` | *Extended.* Random non-zero 64-bit decimal receiver incarnation for managed grant calls (G1). |
| `resources.wifi` | *Extended.* `true` when the `wifi` resource slot is exposed in managed mode. |
| `resources.bluetooth` | *Extended.* `true` when the `bluetooth` resource slot is exposed in managed mode. |
| `resources.audio` | *Extended.* `true` when the `audio` resource slot is exposed in managed mode. |
| `audio.handoff.draft` | *Extended.* Draft revision of the [audio handoff](#audio-handoff-draft), `2`. Match it exactly. Absent on every installed receiver. |
| `audio.handoff.video` | *Extended.* Beside the draft key. `idle`: video does not follow the sound's schedule yet. |
| `resources.screen` | *Extended.* `true` when the `screen` resource slot is exposed in managed mode. |
| `sensor.location` | *Extended.* `true` supports `SetLocationProvider` and `PushLocation` on wired and wireless. Does not reveal sharing state. |
| `display.day_night` | *Extended.* `true` when `SetDayNight` and `GetDayNight` are available (packaged supervisor and standalone wired receiver with the bus). |
| `display.description.experimental_geometry` | *Extended.* `true` when the operator allows stream margins and non-square pixels (`--screen-experimental-geometry`), otherwise `false`. |
| `settings.apply_now` | *Extended.* `true` when `ApplySettingsNow` and `GetApplyStatus` are available (`1.10.0`, packaged supervisor). |
| `display.screen_visible` | *Extended.* Requested visibility (`true` or `false`). Presence indicates support for `SetScreenVisible` on both transports (`1.12.0`). |
| `settings.runtime` | *Extended.* `true` when `GetRuntimeSettings`, `SetRuntimeSetting` and `ResetRuntimeSetting` are available (`1.11.0`, packaged supervisor). |

- The packaged supervisor starts in `pairing_only` with both transports enabled. Settings last until the process restarts. The transport flags apply to projection. Each setter is idempotent. An unsupported setting or unready `StartProjection` returns `Error.IllegalTransition`. Unknown mode and transport strings return `org.freedesktop.DBus.Error.InvalidArgs`.
- Projection-ready permits `StartProjection`. While projection is requested, the supervisor arbitrates between the enabled transports:
  - Wired goes first when an approved wired phone is attached. Serial-backed wired phones remain eligible on any USB port and go through the existing full wired admission check. A phone already in accessory mode is also found on another port when its accessory identity is unique among the approved phones.
  - Otherwise wireless runs and admits the approved wireless phone the system helper observes: the one approved phone with a Bluetooth link (`Device1.Connected`). Unrelated paired devices, revoked bonds and approved phones out of range neither block nor win (#244). With two approved phones connected at once the helper refuses rather than guess; `--phone-id` names the phone (`PollNamedPeerV1`, helper `1.6.0`), which then wins. The unnamed rule is for standalone use; its exact table, including the case with no approved phone connected, is in `docs/system-helper.md`, "Peer selection".
  - A wired worker that exits within 30 s counts as a failed attempt for its phone and backs off (1 s, doubling up to 30 s). After three failed attempts in a row the phone is parked so it no longer holds wireless back. It gets new attempts after it has been unplugged for 3 s, on the next `StartProjection`, or on a periodic 30 s re-probe whenever no wireless session or bootstrap is live (a live wireless session is never preempted). While wireless cannot run, wired continues retrying with exponential backoff up to 30 s.
  - A failed wireless run backs off the same way. Wired keeps its turn during that backoff.
  - While wireless waits with no phone session or bootstrap in progress, the supervisor keeps scanning USB. A newly attached approved wired phone ends the wait and takes over. A live wireless session is never preempted.
  - When no candidate is available, the supervisor waits while projection is requested.
- A transport failure does not stop the requested projection: the state stays `projecting` and the supervisor keeps arbitrating. The receiver itself stops projection only when the consumer switches to `pairing_only`, disables the active transport (or both transports), unregisters, or loses its name. Each of these emits `StateChanged(stopped)`, and projection needs a new `StartProjection` afterwards.
- One transport owns media at a time. Enabling a second transport leaves the active session in place. A successful setter records the policy. `SetProjectionMode` and `SetTransportEnabled` emit no signal of their own: re-read `GetCapabilities` after a change. Observe `StateChanged` to release display resources when projection stops.
- The user unit owns one registered consumer and one pair of video/input socket paths. It runs wireless projection in-process and supervises a wired worker (`tools/wireless-receiver/WiredWorker.hpp`, `tools/wireless-receiver/ManagedVideo.hpp`). The supervisor is the sole acceptor and owner of the negotiated consumer video connection on `video.sock` for the lifetime of an active projection request (`StartProjection` through stop or registration change). Both the managed wired child (via `SCM_RIGHTS` handoff over its inherited control socket) and the in-process wireless projection borrow that connection without `SHUT_WR` ownership and share monotonic access-unit `frame` IDs and fragment `sequence` numbers across wired retries and wired↔wireless transport handoffs, so the consumer stays on its original video connection and receives a fresh IDR without `transport_malformed_frame`. The supervisor monitors the held connection for peer disconnect and accepts replacement connections under the same active projection request; in-request replacement closes only the previous negotiated socket (retiring its borrowed connection cleanly without failing the active phone session) and does not drain the listener backlog. Before acknowledging a new `StartProjection` — and at projection stop or registration teardown (`StopProjection`, `UnregisterConsumer`, owner loss, `SetProjectionMode("pairing_only")`, disabling the active/both transports, or when a different consumer registration starts projecting) — the supervisor closes any prior consumer connection with `shutdown(SHUT_WR)` (clean EOF), cancels any pending handshake, and performs a bounded nonblocking drain of connections already queued in the listener's kernel accept queue without sending `AAL1`. Displays must connect to `video.sock` **after** receiving a successful `StartProjection` reply so they are not closed by that pre-start drain. If the pre-start drain cannot confirm an empty queue (for example under descriptor exhaustion or time-budget expiry), `StartProjection` fails with `org.freedesktop.DBus.Error.Failed`, emits `DiagnosticEvent("error", "projection_start_failed", consumer_id)`, and leaves projection `stopped`. On the managed supervisor, sealed shared counter state is prepared before the server sends its `AAL1` record; if consumer handshake or shared-state setup fails, the new socket is closed before `AAL1` completion, any existing installed producer is preserved, and the receiver reports `DiagnosticEvent("error", "video_consumer_setup_failed", consumer_id)`. The wired worker inherits the input listener and exits on stop, owner loss, or revocation of its selected phone. A wireless media failure (for example an audio sink fault) ends only that wireless run: the supervisor keeps its bus name, the registration, the mode, the transport settings, and the consumer's video connection while projection remains requested. Projection restarts require a current registration.
- The standalone `--phone-id` wireless receiver and standalone wired receiver keep their existing startup configuration and omit the projection mode and transport control keys. Older consumers can keep using their existing method signatures. The reference display offers runtime controls on F7 (mode), F8 (wired), and F9 (wireless) where advertised.

### Screen visibility

Since `1.12.0` (#424), the registered consumer can call `SetScreenVisible(false)` before `StartProjection` to start without a video client, or during projection to leave the screen. The choice survives transport retries until changed or the registration ends. Without a call the original startup and focus behaviour applies. The reply accepts the choice. `GetExtendedCapabilities` reports that choice, not phone acknowledgement or decoder readiness. `GetState` stays `projecting` and no projection state signal fires for a visibility change.

- On hide, stop sending input and decoding immediately. Discard any frames already delivered to your socket or decoder. The receiver retires queued pictures and input, cancels pending keyframe recovery, requests native video focus and answers phone focus requests with native. `RequestIdrRecovery` while hidden returns `IllegalTransition`. Music, calls and voice guidance continue on the same session.
- Keep the video socket or attach after starting projection. On `SetScreenVisible(true)` with a video consumer attached, the receiver requests projected focus and a keyframe. Resume decoding at the first new IDR. Keep using normal bounded recovery if needed.
- Use `StopProjection` to end the phone session. A hide does not release the registration or change transport policy.

### Video preferences

The active registered consumer can list, read, set and report video settings. The packaged supervisor saves the path and profile in a separate file in its state directory. Both start at `automatic`. Successful setters persist across receiver restarts and leave the current session running. A write failure before replacement keeps the old choice. If replacement succeeds and directory sync fails, the new choice is visible and the reply is `Error.NotDurable`. Re-read to see the saved value. On a stalled disk the reply can come before the write ends, see [Saving on a slow disk](#saving-on-a-slow-disk). There is no change signal.

- **Path.** `automatic`, `gpu_zero_copy` (hardware direct), `nvdec_cpu` (hardware decode with a copy to system memory), or `software` (CPU). The plan is fixed at the next successful `StartProjection`. The reference display applies it before opening a decoder. `automatic` plans `gpu_zero_copy` when the display reported it usable, and `software` otherwise ([automatic video](#automatic-video)). The hardware routes can also be requested explicitly and need display support. A selected route that cannot run reports a cause. The UI can offer the recommendation and let the user change the saved choice.
- **Profile.** `automatic` or one configured `WxH@FPS:CODEC` token. The receiver takes the choice when it prepares the next phone session. A wired link recovery inside the same worker keeps that session's offer. Explicit selection offers exactly one index. Automatic offers 1080p60 H.264 first when the automatic path is `gpu_zero_copy`, or `nvdec_cpu` is chosen and the display reported it usable ([automatic video](#automatic-video)), then the 720p30 and 480p30 H.264 baseline, highest fitting the reported viewport first. If neither fits it offers the smallest baseline. Without a viewport it offers 720p30 first. AAP lets the phone select an advertised index. It supplies no full phone profile list. A selection proves acceptance for that phone session. Other options remain unknown, and a timeout records the absence of a selection. This contract has no panel refresh rate. The 1080p60 automatic offer is an owner decision, not a qualification. No live 1080p60 qualification run is recorded.
- **Flags.** The supervisor's `--video-profiles` and `--exact-video-profiles` define the selectable list and preserve operator offer order in automatic mode. An explicit API profile must be in that list and narrows the offer. A saved profile removed by a later flag change stays saved and is never replaced: only `automatic` falls back. While projection is requested the packaged supervisor starts no phone session on either transport. At the first refused attempt of each projection request it sets `profile.status` to `profile_unavailable` with the saved value in `session.profile`, and emits `DiagnosticEvent("error", "video_profile_unavailable", consumer_id)` once. It resumes as soon as `SetVideoProfile` saves an offered profile. Standalone receivers keep their CLI behavior. The display's explicit `--video-path`, `--decoder-backend`, `--decoder` and `--presentation` override its API path for that process. Its own `--video-profiles` describes local pipeline setup and legacy initial caps. It does not choose what the receiver offers.

`ListVideoOptions` entries have `kind` (`path` or `profile`), `value`, `takes_effect` (`next_session`), `apply_class` (since `1.10.0`: `live_gap` for path rows and `reconnect` for profile rows, see [Apply now](#apply-now)), `recommended` and a displayable `reason`. Concrete options include `qualified` for the current baseline. Profiles include `phone` (`accepted` or `unknown`). Since `1.7.0`, profile rows include `available`. It is `false` only on the row for a saved profile that the receiver's flags no longer offer. That row stays listed so a UI can show the saved choice and replace it, and `SetVideoProfile` refuses its value. With operator profile flags the `automatic` row's reason says the operator's list sets the order. Hardware availability depends on the display, codec and runtime. Recommendations use the viewport size, the observed phone selection and the baseline limits. They never write a setting.

`GetVideoSettings` returns these strings:

| Keys | Meaning |
| --- | --- |
| `requested.path`, `requested.profile` | Saved values. |
| `projection`, `projection.path`, `planned.path` | Decimal projection token (`0` when stopped), the path choice used at start, and the resolved route. When stopped the planned route previews the next start. |
| `effective.path`, `path.cause`, `path.override` | Path reported by the display, last failure or fallback cause, and whether the display CLI took precedence. An empty effective path means no running path has been reported. Since `1.26.0` a projection on `nvdec_cpu` keeps in `path.cause` why the path lost its 1080p60 offer, also while it runs at a baseline profile. |
| `session.profile`, `offered.profile`, `effective.profile` | Choice for the phone session, first offered index and observed phone selection. Empty values mean there is no observation for that field. |
| `profile.status`, `profile.cause` | `idle`, `profile_unavailable`, `awaiting_phone`, `selection_timeout` or `selected`. The cause is `phone_selected_alternate` when the phone selects a later index. |
| `recommended.path`, `preferred.profile`, `profile.operator_list` | The route `automatic` resolves to now, the first profile of the automatic offer in panel order and whether receiver profile flags set the automatic list. Use option rows for recommendations informed by the current phone selection. |
| `save` | Since `1.28.0`: whether the saved values are on disk, see [Saving on a slow disk](#saving-on-a-slow-disk). |
| `automatic.cause` | Since `1.25.0`: why `automatic` does not use `gpu_zero_copy`. Empty when it does, or when the display has reported nothing. |
| `apply_class.path`, `apply_class.profile` | Since `1.10.0`: `live_gap` and `reconnect`, how `ApplySettingsNow` applies each choice. |

`ReportVideoPath` takes the active projection token, the effective route (empty for failure), a cause token and the override flag. Cause tokens are empty on success, or `not_built`, `runtime_missing`, `layout_unqualified`, `codec_unsupported`, `colour_unsupported`, `crop_unsupported`, `decode_failed`, `restart_required`, `import_failed` or `hardware_unavailable`. The receiver rejects stale tokens and route mismatches without an operator override. A display may fall back only when its own path choice is automatic. See [automatic video](#automatic-video) for that fallback. The legacy automatic CLI backend can select software when hardware is unavailable and reports that cause.

Invalid option tokens and out-of-list profiles return `org.freedesktop.DBus.Error.InvalidArgs`. The reference display reads the plan when it opens a decoder and offers F10 for path and F12 for profile. While it is projecting without a decoder it reads `GetVideoSettings` every 2 s and, on `profile_unavailable`, shows the saved profile, the recommended profile and the F12 hint.

#### Saving on a slow disk

Since `1.28.0` (#392) this holds for every setter that saves a file (for approving a phone, see [below](#approving-a-phone-on-a-slow-disk)): `SetVideoPath`, `SetVideoProfile`, `SetDisplayDescription`, `SetDayNight`, `SetRuntimeSetting` and `ResetRuntimeSetting`. Detect it with `ContractSemVer >= 1.28.0`.

- **Normal disk.** The reply gives the result of the write: success means the change is on disk, `org.freedesktop.DBus.Error.Failed` means nothing changed, and `Error.NotDurable` is as above.
- **Stalled disk.** When the write takes longer than 250 ms the setter returns success. The change is in force and the receiver finishes the write in the background. Other calls are served meanwhile. Further setters for the same file return at once, and the newest value is written last.
- **Shutdown.** The receiver finishes these writes before it exits. A power loss or a kill before that loses them, and the file keeps its older complete content.

The matching getter reports the state in `save`:

| `save` | Meaning |
| --- | --- |
| `saved` | The values are on disk, or nothing has been set since the receiver started. |
| `pending` | The last change is in force but still being written. |
| `failed` | The write failed after the setter had returned success. The values stay in force until the receiver exits, but the file holds older ones. |
| `not_durable` | The values were written, but the directory sync failed, so a power loss can undo them. |

When a write ends as `failed` or `not_durable` after its setter returned success, the receiver emits `DiagnosticEvent("error", "settings_save_failed", consumer_id)` once. Read `save` in the getters to find which settings are affected. The receiver does not retry: set any value of that group again to write the whole file again. A standalone wired receiver saves no day/night mode and leaves `save` out of `GetDayNight`.

#### Approving a phone on a slow disk

Since `1.30.0` (#90) this holds for an approval over USB (`ConfirmPhonePairing`) and over Wi-Fi (the accepted comparison). Detect it with `ContractSemVer >= 1.30.0`.

- **Normal disk.** Nothing changes. The write takes less than 250 ms, and the call and the outcome give its result.
- **Stalled disk, USB.** `ConfirmPhonePairing` returns `Error.ApprovalPending`. The yes counts and cannot be given or withdrawn again. Show "Saving" and wait for `PairingCompleted(request_id, outcome)`, or poll `GetPairingOutcome(request_id)`, which says `"pending"` until the write has ended. Only `"approved"` means the approval is saved. `"not_durable"` and `"failed"` mean what they mean without a stall.
- **Stalled disk, Wi-Fi.** The outcome stays `"pending"`. The Bluetooth bond is committed after the write has ended.
- **Not durable, Wi-Fi.** The receiver withdraws the approval itself, whoever is still registered, so the phone is neither approved nor offered to the helper. The outcome is `"retracted"`, `"not_durable"` or `"retraction_failed"`. A USB approval that is not durable is kept, with the outcome `"not_durable"`.
- **Meanwhile** the phone is not approved: `ListPhones` leaves it out and it cannot start a session. Other calls are served. A call that would change the list of approved phones, such as `ForgetPhone` or another approval, fails with `Error.QueueFull` and changes nothing. **A `ForgetPhone` that was refused this way has not revoked the phone:** repeat it when the approval has ended. A `ForgetPhone` whose write had begun before the approval counts: the approval never brings that phone back.
- **Consumer gone.** The approval goes on, and what was saved stays. `PairingCompleted` still reports the outcome, but the next registration cannot query the request. Read `ListPhones`.
- **Shutdown and crash.** A stop waits up to 45 s for the write, serves the bus meanwhile, and stays one more second after reporting the outcome. If the write takes longer still, the receiver exits and the result is unknown. Give the service a stop timeout above 60 s (the systemd default of 90 s is enough). After such an exit, a kill or a power loss the receiver starts from the complete old or the complete new file, so the phone may or may not be approved. Read `ListPhones`. A phone that was forgotten before stays forgotten. The next start syncs the file's directory before it offers any Wi-Fi phone to the helper; if that sync fails, no Wi-Fi phone is offered until a later save succeeds or the receiver restarts.

#### Automatic video

Since `1.25.0` the `automatic` choices use the GPU path with 1080p60 where the display can run it. This is the owner's decision of 2026-12-11 (#186). The gates that have not been run are listed in [docs/gpu-video.md](gpu-video.md), section 10.

The phone receives its offer long before a display opens a decoder. The registered display therefore calls `ReportVideoSupport("gpu_zero_copy", cause)` after each registration and before `StartProjection`. An empty cause says the display can run every profile below. Otherwise send a `ReportVideoPath` cause token, for example `not_built`, `runtime_missing` or `layout_unqualified`. Other paths and tokens return `InvalidArgs`, except `nvdec_cpu` [since `1.26.0`](#1080p60-with-nvdec_cpu). Each path keeps its own report. A report ends with the registration and applies from the next `StartProjection` or path switch. A display started with a command-line path sends no report.

| Saved path | Saved profile | Display report | Path | Offer, on USB and Wi-Fi |
| --- | --- | --- | --- | --- |
| `automatic` | `automatic` | usable | `gpu_zero_copy` | 1080p60, 720p30, 480p30 (all H.264) |
| `automatic` | `automatic` | none, or a cause | `software` | 720p30, 480p30 |
| `automatic` | explicit | usable | `gpu_zero_copy` | the explicit profile |
| `nvdec_cpu` | `automatic` | `nvdec_cpu` usable (`1.26.0`) | `nvdec_cpu` | 1080p60, 720p30, 480p30 (all H.264) |
| any other explicit case | `automatic` | any | the explicit path | 720p30, 480p30 |

- **Viewport.** Profiles larger than the viewport from `SetDisplayViewport` are left out as before. The 1080p60 offer needs a viewport of at least 1920x1080, or none.
- **Operator flags.** With receiver profile flags, `automatic` offers the operator's list unchanged.
- **Option rows.** 1080p60 is not a selectable profile unless the operator lists it. When the automatic offer starts with it, the `automatic` profile row is the recommended one and `preferred.profile` reads `1920x1080@60:h264`.
- **Fallback.** When the planned route is an automatic `gpu_zero_copy` and the display cannot open it, the display calls `ReportVideoPath` with an empty path and the cause. The receiver then plans `software`, keeps the cause in `path.cause` and `automatic.cause`, and replaces a phone session that was offered 1080p60 with a baseline one through one controlled session restart. The display reads the plan again, calls `RequestIdrRecovery` and opens software at the next keyframe. It must not open software for a stream above 720p30 H.264 while `session.profile` is `automatic` and `profile.operator_list` is `false`: wait for the replacement session. An explicit profile keeps its offer, so software receives that profile. A decoder that fails before its first picture counts as one that cannot open, even if the display already reported `gpu_zero_copy` running: the display keeps the projection and sends the empty path. A fault after a picture was shown ends the projection in the reference display.
- **No retry loop.** After a fallback `automatic` stays on software, across registrations, until `SetVideoPath` succeeds or the receiver restarts.
- **Explicit choices** never fall back to another path. When one cannot open, the reference display reports the cause and keeps the projection, with audio and no picture, until another path is applied or projection restarts. `nvdec_cpu` can lose its 1080p60 offer, as described below.
- **Apply now.** A switch between any two paths, for example between `automatic` and another path or, since `1.26.0`, between `nvdec_cpu` and `software`, changes the offer as well as the route when 1080p60 is involved. `ApplySettingsNow` then restarts the phone session (`reconnect` cost) along with the path switch.

##### 1080p60 with `nvdec_cpu`

Since `1.26.0` (#483) a display that decodes in hardware but cannot draw with zero copy can get the 1080p60 offer too. `automatic` as a path does not change: it stays zero copy or software, and never plans `nvdec_cpu`.

- **Detect it** with `video.support.nvdec_cpu` = `true` in `GetExtendedCapabilities`. `video.support` alone is not enough: a `1.25.0` receiver has it and answers `InvalidArgs` for `nvdec_cpu`. That answer changes nothing, and the offer stays at 720p30.
- **Report it** with `ReportVideoSupport("nvdec_cpu", "")` after each registration and before `StartProjection`, in addition to any `gpu_zero_copy` report. An empty cause promises that this display decodes, copies and draws 1080p60, 720p30 and 480p30 H.264 on that path at full rate. The receiver cannot check that, and a display that cannot keep up gets a stream it cannot show. A decoder that merely opens is not enough evidence. Otherwise send a cause, or nothing.
- **Choose it** with `SetVideoPath("nvdec_cpu")` and leave the profile on `automatic`. The report alone does not select the path. The viewport and operator-list rules above apply.
- **When it fails to open**, the consumer must do this:
  1. Call `ReportVideoPath` with an empty path and the cause, without the override flag. The receiver replaces a phone session that was offered 1080p60 with a baseline one, through one controlled restart. `planned.path` stays `nvdec_cpu`.
  2. Do not open software. The path is explicit, and the running stream may still be 1080p60. Open no decoder until the stream's caps are at most 720p30 H.264.
  3. On that stream open `nvdec_cpu` once more and report the result. If it fails again, report the cause and show it. The receiver does not restart the session again. If the first failure was part of an `ApplySettingsNow` switch and replaced the phone session, `path` stays `switching` in `GetApplyStatus` until this second report, which decides the outcome. Software needs the user's choice (`SetVideoPath`, then `ApplySettingsNow`), which also moves the phone off a 1080p60 offer. As with `automatic`, software then waits until the stream is at most 720p30 H.264.
- **When it fails later**, the same applies. If the fault ended the projection before the path report arrived, call `ReportVideoSupport("nvdec_cpu", cause)` before the next `StartProjection`.
- **No retry loop.** After a failure `nvdec_cpu` keeps the baseline offer, across registrations and whatever the display reports, until `SetVideoPath` succeeds or the receiver restarts. Saving `nvdec_cpu` again and calling `ApplySettingsNow` offers 1080p60 again. When the decoder is already running, only the phone session restarts, and the path is not reported again as `switching`.
- **`automatic.cause`** covers `gpu_zero_copy` only. While `nvdec_cpu` projects without 1080p60 after a failure, the reason is in `path.cause`.

The reference display never reports `nvdec_cpu`. It has no quick probe that shows it can keep up. The offer, the one restart after a failed open and choosing the path again were checked live with an A26 over USB and Wi-Fi on 2026-12-24, with the reference display made to report for the test. Measure your own display before it reports this path: the reference display narrowly missed one A/V limit in a 30-minute run at 1080p60 (#493).

### Content margins

Call `SetContentMargins(width, height, top, bottom, left, right)` on resize release. All six arguments are unsigned stream pixels. Use the selected stream size during projection, or any configured stream size before projection. The pane must keep at least a quarter of the stream width and a third of its height, in the exact edges sent live for the stream in use, after the same-link scaling the receiver applies if the phone later selects another stream of the active offer (no new margin packet is sent then), and, after scaling, in every stream size the receiver can offer at a later session start. Smaller panes crashed phone apps on the A26 bench, and a 10 px wide pane aborted the phone's compositor and restarted its system. A phone can have its own layout minimum. Unsupported sizes, stale active sizes, out-of-range edges and panes below that floor return `org.freedesktop.DBus.Error.InvalidArgs`. The receiver checks a request against every stream list it can really offer: the configured order for standalone wired and wireless, and every list the packaged supervisor's video policy can produce (any viewport, any profile setting). The standalone wired receiver's startup options (`--screen-margins-*`, `--screen-width-margin`, `--screen-height-margin` with `--screen-experimental-geometry`) must meet the same floor, or it exits at startup.

Both methods require the active registered consumer. An accepted request stores the margins for this receiver process, including across projection stops and changes of registration. At session start, the receiver scales them to the offered profiles using round-half-up per axis and advertises them in the screen description. Standalone wired and both wireless modes can also send a margin-only update on the video channel. Resolution, frame rate and density stay fixed. Live insets are unverified. Live theme changes stalled video in bench testing, so theme continues to use the night-mode sensor.

| Outcome | Meaning |
| --- | --- |
| `idle` | No accepted request yet. Returned by the status query only. |
| `next_session` | Stored for the next session. There is no running video selection to update. |
| `restart_required` | Stored for the next session. The packaged wired worker only reads margins when launched. A link that has already missed a reply also returns this outcome for subsequent setters. Since `1.8.0`, it also follows a second service discovery on the same wireless link that kept the link's earlier margins. A session start that advertises the stored request turns it back into `next_session`. |
| `pending` | Queued for the active video channel. Poll the status query until it completes. A second setter while pending returns `Error.IllegalTransition`. |
| `applied_live` | The phone echoed the requested margins in its reply within 750 ms. |
| `not_acknowledged` | A matching reply was unavailable within 750 ms, the send failed, or the session ended. The preference is still stored. After an unacknowledged send, that link accepts further settings for the next session only. A late reply cannot confirm a newer request. |

`GetContentMarginsStatus` returns `outcome` for the latest accepted request. When a stream is selected it also returns decimal `width`, `height`, `top`, `bottom`, `left` and `right` for its last confirmed or session-start geometry. Use those fields to crop and map touch. Since `1.6.0`, `reason` is present with value `offer_unchecked` when the last session start offered a stream list the receiver had not declared, so it ran on its baseline geometry without the stored request. The request stays stored and `outcome` is unchanged. The key clears when a later session start advertises the request or a new request is accepted. Since `1.8.0`, `reason` is `offer_refused` when the last session start was refused because even the screen it would have advertised left a pane below the floor in its offer. The receiver then sends no service discovery, or does not launch the wired worker, and emits `DiagnosticEvent("warning", "screen_offer_refused", consumer_id)`. `offer_refused` takes precedence over `offer_unchecked`, and clears at the next session start that is not refused, an accepted request or a new display description. Refreshing the receiver's own baseline when a phone connects does not clear it. Ignore unknown `reason` values. Since `1.8.0`, `width_margin` and `height_margin` are present when the session's display description has stream margins, in pixels of the selected stream. The phone centres its content between them. Crop half of each margin from each side (the smaller half on the left and top) in addition to `top`, `bottom`, `left` and `right`, and map touch relative to what is left. A video stop and start within the same phone link performs no new discovery, so the receiver carries forward the last echoed margins and scales them if the selected size changes. After `not_acknowledged`, the phone's actual layout is unknown. The consumer can explicitly stop and start projection to apply the stored margins at session start. The receiver does not reconnect on behalf of the setter.

The reference display uses Alt+1, Alt+2 and Alt+3 for full, half and third width.

The standalone wired receiver omits `display.live_margins` when it runs the test-only spike, stream margins (`--screen-width-margin`, `--screen-height-margin`) or non-square pixels. It never offers `display.description`.

### Display description

The active registered consumer can set the screen description the packaged supervisor advertises to the phone at each phone session (#86). Call `SetDisplayDescription(fields)` with string keys and canonical decimal values (no sign, no leading zero):

| Key | Values |
| --- | --- |
| `density` | Android density bucket `120`, `160`, `240`, `320`, `480` or `640`, or `automatic`. Automatic picks the nearest bucket (ties go to the lower one) to the effective `real_density`, or else to the `dpi` from `SetDisplayViewport` at the session start. Without either it keeps the operator density. |
| `real_density` | Physical panel density in dpi, `40..1000`. |
| `pixel_aspect_ratio_e4` | Pixel aspect ratio times 10000, `5000..20000`. `10000` means square pixels. |
| `width_margin`, `height_margin` | Stream margins the phone leaves outside its content. |
| `content_insets.top`, `.bottom`, `.left`, `.right` | Content insets. Give all four or none. |
| `stable_content_insets.top`, `.bottom`, `.left`, `.right` | Stable content insets. Give all four or none. |
| `width`, `height` | The stream size the pixel keys are given in: one of the configured profiles. Required with a pixel key and refused without one. |

How consumer values and operator flags combine:

- The supervisor's `--screen-*` flags (same fields and rules as `aa-wired-receiver`, in the pixels of the reference profile: the first entry of `--video-profiles` that phones are offered, after refused entries such as H.264 at 1440p are dropped (if none survive, the appended 1280x720@30:h264 fallback); without that flag, the first profile of the default ranking. Startup refuses pixel-valued `--screen-*` flags when the first written entry is dropped. `GetDisplayDescription` reports the reference as `reference.width` and `reference.height`; clients should use those values rather than parse `--video-profiles` themselves) define the default. Without flags the default is `density` 160 and nothing else.
- Each key the consumer sends replaces that one operator field. A key the consumer leaves out keeps the operator value. Each call replaces the whole consumer request, so an empty map returns every field to the operator value.
- Pixel values are scaled from the given stream size to the reference profile, then to each profile a session offers, rounding half up per axis.
- `ui_theme`, `decoder_additional_depth` and ui margins are not part of this method. Day and night use `SetDayNight` and the night-mode sensor (see [Day/night](#daynight), #343). Margins stay with `SetContentMargins`, and they are applied on top of the description.

Validation fails closed with `org.freedesktop.DBus.Error.InvalidArgs`, leaving the saved request unchanged:

- unknown keys, malformed values or out-of-range values, partial inset groups, and stream sizes the receiver does not offer;
- the operator rules (`invalid_screen_field`) for every offered profile;
- the content-margin pane floor (a quarter of the width and a third of the height) for every offer the receiver can send, together with any stored `SetContentMargins` request. A stored margin request is also checked against a new description, and the reverse;
- nonzero `width_margin` or `height_margin` and `pixel_aspect_ratio_e4` other than `10000`, unless `display.description.experimental_geometry` is `true`. The reference display crops stream margins as described under [Content margins](#content-margins), on its raster and GPU paths alike, and maps touch to the same pane. Neither that cropping nor the touch mapping through stream margins has been verified on a phone, and non-square pixels are not corrected.

The supervisor saves the request in `display-description` in its state directory, with the same write and `Error.NotDurable` rules as video preferences. It keeps the request across restarts. A saved request that the current flags no longer allow (for example after an operator removes a profile or the experimental flag) is kept and reported as `not_applicable`, and the operator default is advertised. A malformed file is ignored. Every field takes effect at the next phone session, or now with [`ApplySettingsNow`](#apply-now). Otherwise a running session keeps the description it advertised. A second service discovery on the same wireless link advertises exactly what the first one did, description and content margins together. A margin request it does not carry reports `restart_required` and waits for the next link. The wired worker gets it at launch, as `--screen-*` arguments. Live margin updates are unchanged. There is no change signal.

`GetDisplayDescription` returns these string keys:

| Keys | Meaning |
| --- | --- |
| `reference.width`, `reference.height` | The reference profile: the first offered entry of `--video-profiles`, after refused entries are dropped; if none survive, the appended 1280x720@30:h264 fallback (or the first profile of the default ranking). It can differ from the first written entry, so clients should read these fields. It does not change between sessions. `default.*` and `planned.*` pixel values are in its pixels. |
| `takes_effect` | `next_session`. |
| `apply_class`, `apply_class.*` | Since `1.10.0`, how `ApplySettingsNow` applies the description: `apply_class` is `reconnect` (a new phone session), and `apply_class.density`, `.real_density`, `.pixel_aspect_ratio_e4`, `.width_margin`, `.height_margin`, `.content_insets` and `.stable_content_insets` give each field's class: `live` for the two insets, `reconnect` for the rest. |
| `experimental_geometry` | Same as the capability key. |
| `save` | Since `1.28.0`: whether the saved request is on disk, see [Saving on a slow disk](#saving-on-a-slow-disk). |
| `request.status` | `none`, `active` or `not_applicable`. |
| `reason` | `offer_refused` when the last session start was refused, as in `GetContentMarginsStatus`. Absent otherwise. |
| `requested.*` | The saved request exactly as accepted (present only when one is saved). |
| `default.*` | The operator description. |
| `planned.*` | The description the next session starts from, with `density` resolved for the current viewport. |
| `advertised.width`, `advertised.height`, `advertised.*` | What the current session advertised, in the pixels of that session's first offered stream, which can differ from the reference profile (another offer order, or an offer the receiver did not declare). Absent between sessions. |

The `*` fields are `density`, `real_density`, `pixel_aspect_ratio_e4`, `width_margin`, `height_margin` and the eight inset keys. A field the description does not send is absent. The receiver logs a `screen_description` event with the numbers it advertised at each session start, and no identifiers. The reference display has a test-only `description key=value ...` command on `--test-only-control-stdin`.

### Resource grants

Receiver `1.17.0`–`1.22.0` build on the grant model with [managed session selection](#managed-session-selection) (`1.17.0`), [managed screen gate and two consumers](#managed-screen-gate-and-two-consumers) (`1.18.0`, plus `screen.open_token` / `kInputKindBind` in `1.21.0`), [managed Wi-Fi](#managed-wi-fi) (`1.19.0`), [managed Bluetooth](#managed-bluetooth) (`1.20.0`), and [managed sleep](#managed-sleep) (`1.22.0`), and [managed wired approval](#managed-wired-approval) (`1.23.0`).

Since `1.16.0` (#269, `docs/resource-handoff.md` §2, row 3), `ResourceModePolicy` (`include/aa/ipc/ResourceGrants.hpp`) is filled from the row-2 installation mode source (`include/aa/config/InstallationMode.hpp`, `tools/mode/mode.py`). Production builds stay in `standalone`, where `GetExtendedCapabilities` reports `resources.mode=standalone`, every grant method fails with `Error.IllegalTransition`, and standalone behaviour is unchanged. Managed mode requires row-2 test admission (exercised with `tools/test-grantor/main.cpp`) until row 10, and refuses legacy `SetProjectionMode("projection_ready")` / `StartProjection` with `Error.IllegalTransition`.

- **Identity and fencing (G1–G2):** Each managed receiver draws a random non-zero 64-bit `resources.incarnation`. Every grant call carries `incarnation`; a mismatch fails `Error.StaleIncarnation` without changing state. Grant numbers are strictly increasing per resource (`wifi`, `bluetooth`, `audio`, `screen`). Revocation closes admission at once; in-flight backend operations stay fenced by `(incarnation, registration, resource, grant, operation)` and late completions change no state and trigger cleanup hooks.
- **Proof and startup baseline (G3–G4):** Every resource begins `unproven` at managed startup until its proof owner reports a clean baseline, and a barrier is raised at generation `1`. No new grant is accepted while a resource is `revoking` or `unproven` (`Error.StaleState`).
- **Acknowledgment versus completion and monotonic deadlines (G5–G6):** `RevokeResource` and `ReleaseAll` acknowledge acceptance immediately without blocking on asynchronous backend cleanup and return a status map tied to `incarnation` and `registration`:
  - `RevokeResource` returns `incarnation`, `registration`, `resource`, `grant`, `state` (`revoking`, `released`, or `unproven`), `reason`, and `deadline_ms_left`. Completion arrives asynchronously via `ResourceChanged` and `GetResources` / `GetGrant` once proof lands (or `unproven` with `deadline_missed` when the monotonic deadline expires).
  - `ReleaseAll` returns `incarnation`, `registration`, `barrier`, `outcome` (`released`, `revoking`, or `unproven`), `revoking` (comma-separated), `unproven` (comma-separated), and `deadline_ms_left`.
  - Wire `deadline_ms` is converted at first acceptance into a fixed absolute monotonic deadline. Retries (including exact duplicates) can only shorten the deadline and never extend it; a retry on a grant already `revoking`, `unproven`, or `released` (for the same registration) returns its current status without extending anything.
  - `ResumeGrants(incarnation, barrier)` lowers the barrier for the exact current generation, is a no-op if already lowered for that generation, and fails `Error.StaleState` for any other generation.
- **Conditional grants and replacement in progress (G7):** `GrantResource` requires exact `(want_id, replaces)` matching (0 when absent) and fails `Error.StaleState` otherwise. Replacing an active/acquiring hold puts the old hold into `revoking` with a pending replacement (`<r>.pending_grant` in `GetResources`, `state=pending_replacement` in `GetGrant`); the new grant's terms take effect only after the old hold is proven released. Explicit revocation, `ReleaseAll`, deadline expiry, or registration end cancels a pending replacement.
- **Outcomes, owner loss, and same-connection re-registration (G8):** Owner loss or `UnregisterConsumer` retires all live grants with `registration_ended` and raises a fresh barrier generation. Re-registering — even from the same D-Bus connection — creates a new `registration` (`consumer_id`): retries naming an earlier registration's grant fail `Error.PeerUnauthorized`, unknown or zero grant numbers fail `Error.MalformedRequest`, and stale barriers fail `Error.StaleState`. The last 64 retired grants per registration remain queryable via `GetGrant`.
- **Signals:** `ResourceChanged(incarnation, registration, resource, number, state, reason)` carries only closed-set state/reason tokens and numeric ids (no identifiers).

#### Audio handoff (draft)

Since `1.32.0` (#235, #269) the control side of Android Auto's separate media, guidance and system sound is defined.
[audio-handoff.md](audio-handoff.md) is the whole description, wire records included, until the freeze moves it in here.

- **Availability:** only where `GetExtendedCapabilities` has `audio.handoff.draft`. No installed receiver has it. It is
  matched exactly, and any incompatible change raises it. [aa-scripted-phone](scripted-phone.md#managed-sound) in managed
  mode offers it, to build and test against, and so does the uninstalled `aa-qa-receiver`.
  Clients must connect with file descriptor passing.
- **Grant:** there an `audio` grant takes exactly `capacity_ms` (2000–10000) and `idle_hold_ms` (0–300). Everywhere else
  its terms stay free.
- **Use:** `OpenAudio` returns the socket for `audiod`. `audiod` must ATTACH within 2 s. Retirement needs the receiver's own
  proof and, once attached, `ConfirmAudioRetired`. While the endpoint of an ended registration waits, `GetResources`
  names it in `audio.retiring_grant` and `audio.retiring_session`, and the next registration may confirm and read it.
- **Status:** `GetResources` adds `audio.session`, `audio.stream_state`, `audio.retiring_grant`,
  `audio.retiring_session` and `audio.ungranted.<role>`. `GetGrant` adds the frame counts per role and per stream.
- **Draft `2`** (2027-01-02): the receiver acknowledges every delivery from the phone at once. Sound beyond
  `capacity_ms` is dropped and counted in the new `<role>.overflow` of `GetGrant`, its stream ends with the new END
  reason 6, and a new stream follows once half the capacity is free. `<role>.withheld_ms` and `<role>.phone_loss` are
  gone. A revoke, a gain without a grant and a gain nobody answers within 2 s now tell the phone `loss transient` (5)
  instead of `loss` (3), so its music comes back by itself after the next grant and a gain.

This is not the [speaker timeline](#speaker-timeline-experimental-version-2) fixture below, whose keys are
`audio.experimental.*`.

#### Managed sleep

Receiver `1.22.0` (#269, row 9) advertises `resources.sleep=true` in
`GetExtendedCapabilities` in managed mode. Infotainment owns the sleep decision.
The receiver takes no inhibitor.

1. Call `ReleaseAll(incarnation, deadline_ms, "sleep")`. Save the returned
   barrier generation. This clears the selected phone, fences starts and retries
   on both transports and revokes every grant. Repeating the call keeps the
   generation and can only shorten the deadline. A managed wired worker requires
   a fresh start after link loss. Both transports attempt a bounded goodbye
   when the link can still send safely.
2. Check `outcome` and both pending lists. Poll `GetResources` for the same
   incarnation, registration and nonzero barrier, using `barrier.outcome`,
   `barrier.revoking` and `barrier.unproven`. The lists can include `transport`
   until the wired worker stops or the wireless runtime returns. Transport
   completion alone proves nothing about the four resources. Continue servicing
   retirement requests, including `ConfirmScreenRetired`. A resource without
   baseline proof stays unproven even if it never received a grant.
3. Sleep only on `released` for that barrier. Otherwise wait for proof, recover
   the unavailable backend or abort sleep. On wake or abort, call
   `ResumeGrants(incarnation, barrier)`. This restores admission only. Pending
   proof still blocks re-grant, and a new session needs a fresh `StartSession`.
   After receiver restart, register again and read the new incarnation and raised
   startup barrier. Never replay an old resume against a new incarnation.
   The receiver proves only its own side of `screen`: retire any decoder and GPU
   work left from the old incarnation before granting `screen` in the new one.
   `screen` stays `unproven` while a worker of the old receiver is still alive;
   the receiver logs `screen_baseline_blocked` once and `screen_baseline_cleared`
   when that ends.

The test grantor supports `release-all <deadline_ms> sleep`, `resources` and
`resume <barrier>`. The separate experimental audio fixture does not supply
production baseline proof. Keep managed production startup disabled.

#### Managed Wi-Fi

Receiver `1.19.0` with helper `1.8.0` implements the `wifi` backend for the
managed grant core (#269, row 6). Check the receiver version and the extended
`resources.wifi` key together. The packaged managed startup check still exits
before opening hardware. Standalone keeps its existing AP lifetime.

- Wait for a clean baseline. Suppress station autoconnect before granting Wi-Fi.
  Only a named wireless start with live Wi-Fi and Bluetooth grants may acquire.
  The AP becomes active before bootstrap can release credentials. No SSID,
  password or station identity crosses the consumer interface.
- Revoke closes admission immediately. The receiver attempts an encrypted
  ByeBye on a usable link, allowing 150 ms for the write and up to 100 ms for
  peer activity. It closes the transport regardless of the response, executes
  `release_ap`, invalidates the acquisition source and polls `GetBaselineV1`.
  A busy acquisition or ordinary session end returns to `granted` only after
  proof. A new start always bootstraps with fresh activation credentials.
- A release reply is only acceptance. Keep the uplink off during cleanup,
  including `unproven` after deadline expiry, quarantine or lost helper proof.
  Wait for proven release of the grant and check for a replacement before
  restoring station service. Association, address, route and DNS are separate
  infotainment checks. A clean AP baseline proves none of them.

#### Managed Bluetooth

Receiver `1.20.0` with helper `1.9.0` introduced the `bluetooth` backend for
the managed grant core (#269, row 7); receiver `1.31.0` with helper `1.10.0`
(#535) updates managed profile retirement to keep the AA profile registered
and refuse per connection instead of unregistering it. Check the receiver
version and the extended `resources.bluetooth` key together. Standalone keeps
its existing agent, quiet path, unnamed observation and pairing window
unchanged.

- **Ownership and prohibitions:** Infotainment owns the Bluetooth adapter,
  pairing agent, HFP (`0000111e`) and Bluetooth media. In managed mode the
  helper registers no `org.bluez.Agent1`, never changes `Discoverable` or
  `Pairable`, starts without requesting the AA profile, never re-registers the
  profile on BlueZ owner restart, refuses `PollPeerV1` and AA pairing windows,
  and never calls `Connect`, `ConnectProfile`, `Disconnect`,
  `DisconnectProfile`, `CancelPairing` or `RemoveDevice` (`#136`, `#160`).
- **Grant, keep-profile and proof (`1.31.0` / helper `1.10.0`, `#535`):** The
  receiver registers the AA RFCOMM profile on the first live `bluetooth` grant
  (and again only if BlueZ drops it via `Profile1.Release` or owner restart)
  after confirming `GetBluetoothBaselineV1` = `3` (`refusing`), and observes
  only the phone named in `StartSession` via `PollNamedPeerV1` (other bonded
  devices are untouched). Revoking `bluetooth`, ending a session, ending the
  receiver or losing registration never calls `UnregisterProfile` in managed
  mode: the helper calls `Execute(12)` (`retire_bluetooth`) / `cleanup()`,
  closes any active RFCOMM connection and bootstrap window, and refuses every
  subsequent `Profile1.NewConnection` slowly per connection (taking the socket
  silently without sending credentials, reading session data, starting a
  session or reporting presence, and closing it after 5 s — or earlier if the
  phone hangs up, immediately when `StartSession` makes a phone welcome, or once
  a helper stop has unregistered the profile; bounded to 4 held connections total and 1 per device,
  returning `org.bluez.Error.Rejected` beyond that) without closing the
  listening socket. Release proof requires `GetBluetoothBaselineV1` = `3`
  (`refusing`: no active session connection, window, bootstrap or adoption
  held, and refusing; held refused connections do not delay proof) from the
  same helper incarnation fenced to the retirement; an older `1.9.0` helper
  (`1`, `clean`) is never mistaken for release proof, and after a helper
  restart the first check reports `unproven` (`helper_unavailable`) before a
  later check accepts the returning helper's `refusing` baseline. Stopping
  `aa-system-helper` can take up to about 6 s longer while a Bluetooth device
  is linked: it unregisters the profile only when no phone can be connecting
  (#544, `docs/system-helper.md`). Its bus name is gone and the hotspot retires
  during that time, so allow the unit's full `TimeoutStopSec=15` for a stop or
  restart. Remaining kernel 6.8 `rfcomm` gaps: a crash of `aa-system-helper`, a
  stop that reaches that limit, stopping or restarting `bluetoothd`, and removal
  of the Bluetooth adapter still close the listening socket.
- **Letting the phone in:** BlueZ asks infotainment's default agent before it
  accepts the phone's connection to the AA service. That agent must answer
  `AuthorizeService` for UUID `4de17a00-52cb-11e6-bdf4-0800200c9a66` on an
  adopted phone, or infotainment sets `Device1.Trusted` on it. Without either,
  BlueZ rejects every connection and each wireless attempt expires in
  `phone_handoff`.
- **Adoption and lookup:** After infotainment's own user prompt, the active
  consumer calls `AdoptBondedPhone(address, adapter)` (exact uppercase MACs,
  live `bluetooth` grant required). The 4-step transaction (`prepared`,
  `provisional` in `provisional-adoptions`, `stored` with `adoption_marker` in
  `approved-phones.json`, `committed` into `managed-bonds`) falls back to "not
  adopted" on any crash or abort before `committed`, keeping `revoked-bonds`
  intact. `LookupPhone(address, adapter)` returns the approved `phone_id` (or
  `0` if not approved) without exposing raw addresses in signals or logs.
  Standalone refuses both calls with `Error.IllegalTransition`.

#### Managed session selection

In managed mode the active registered consumer alone calls `StartSession` and
`ListAttachedPhones`. Feature-detect `resources.start_session` with
`GetExtendedCapabilities`. Standalone refuses both calls with `Error.IllegalTransition`
and retains its existing start and takeover behaviour.

1. Subscribe to the empty `PhonesChanged` signal and read `ListAttachedPhones`.
   Refresh after each change. Observations are redacted, deduplicated and separate
   from the approval cache in `ListPhones`. A USB attachment or observed Bluetooth
   peer never selects a phone, switches transports or interrupts a wireless wait.
2. Lower the barrier and call `StartSession(incarnation, transport, phone_id)`
   with `wired` or `wireless`. Wireless requires live `wifi` and `bluetooth` grants.
   A stale incarnation returns `Error.StaleIncarnation`. A raised barrier or
   missing grant returns `Error.StaleState`. An unknown transport, unapproved
   phone or transport mismatch returns `Error.MalformedRequest`. Rejection
   preserves the previous selection.
3. Success acknowledges a request, including a wait for the named phone.
   `projecting` indicates that request, without promising an established link.
   Each new request replaces the previous one. Pass phone ID `0` with either
   transport to clear it and wait without choosing a fallback. `StopProjection`,
   forgetting the selected phone, registration loss, `ReleaseAll` or loss of a
   required grant also fences pending work. A late completion cannot retire a
   newer request. After a run ends a fresh start is required, except after a
   [controlled restart](#controlled-restart-in-managed-mode).
4. On either transport, connect to `video.sock` and `input.sock` after requesting
   the session. The supervisor (`tools/wireless-receiver/Supervisor.hpp`) opens
   both listeners before launching the transport, including while waiting for
   an absent USB phone. The reply can precede the bind, so retry connection
   while the request is current. If either listener fails to open, or the
   head-unit credential can't be loaded, the receiver closes any partial listener
   and emits `StateChanged(stopped)`. The cause is only in the receiver's log. A
   fresh `StartSession` is needed. When the request ends or is replaced, the listeners
   close as the old transport unwinds. Reconnect for the new request. A controlled
   restart keeps the listeners. Revoking only the screen leaves them available.

Rows 3–7 and 9 have landed for host/test verification (managed screen gate, Wi-Fi, Bluetooth, and sleep retirement); production audio (row 8) and production managed startup enablement (row 10) remain disabled.

#### Controlled restart in managed mode

Since `1.27.0` (#495) the receiver can replace the phone session of a managed
selection by itself: for `reconnect` changes in [`ApplySettingsNow`](#apply-now)
and after a display loses its 1080p60 offer ([automatic video](#automatic-video),
[`nvdec_cpu`](#1080p60-with-nvdec_cpu)). Detect it with `ContractSemVer >= 1.27.0`.

1. The running phone session ends, wired or wireless, and the same selection
   starts again with the current plan. Do not call `StartSession` again. No
   `StateChanged` is emitted, and the `projection` token in `GetVideoSettings`
   stays the same, so a failed open still counts for that projection.
2. The old session is retired like at any other session end. `video.sock` closes
   if a video connection was activated in that session, even if the screen was
   hidden since, and always after a wireless session: the UI reconnects. If `screen.retiring_attachment` is nonzero, retire the old decoder
   and call `ConfirmScreenRetired` for it. The new session starts without waiting
   for that, with the gate closed. Input needs the new `screen.open_token`.
3. A wireless restart waits for the Wi-Fi and Bluetooth cleanup proofs before
   the new session acquires either. The grants stay live.
4. `RevokeResource` or loss of a required grant, `ReleaseAll`, a new or cleared
   selection, `StopProjection`, forgetting the phone and registration loss win
   over the restart at any point.
5. The new session gets one start, under the same rules as after `StartSession`,
   including the wait for a phone that is not attached. If it cannot start or
   ends, the receiver emits `StateChanged(stopped)` and a fresh `StartSession` is
   required. The same holds when the old session ended by itself or failed while
   stopping.

#### Managed wired approval

Since `1.23.0` (#455) a never-approved USB phone reaches the registered consumer
in managed mode, so infotainment can ask its owner ("Use Android Auto with this
phone?") before any projection. The receiver asks; the consumer never calls
`RequestAddPhone`, which managed mode refuses with `Error.IllegalTransition`.
Feature-detect with `ContractSemVer >= 1.23.0` and `resources.mode=managed`.

1. **Probe.** While a consumer is registered, the supervisor gives each attached
   USB device that matches no approved phone one enrolment probe, one at a time.
   The probe runs the supervised wired worker in a probe-only mode: it switches
   the device to accessory mode, lets the trust store decide, returns the phone
   to phone mode (#539) and exits. It starts
   no session, sends no picture or sound and opens no listener. Hubs and devices
   without a USB serial are never probed. A device that is not an AOA phone is
   not probed again until it is unplugged.
2. **Prompt.** When admission refuses the phone, the receiver opens a one-time
   request bound to that refused identity on the consumer's behalf and emits
   `PairingRequest(request_id)`. `ListAttachedPhones` does not list the phone yet;
   nothing is selected or started.
3. **Answer.** Call `GetPairingCandidate(request_id)` and show its `label`
   (per-process pseudonym; no serial, port or AOA string). A yes is
   `ConfirmPhonePairing(request_id)`, a no is `CancelPhonePairing(request_id)`.
   The rules of the [wired enrolment sequence](#wired-enrolment-sequence-docswired-enrolmentmd)
   apply unchanged: confirm before `GetPairingCandidate` is refused and spends the
   id, the request expires after 60 s, the id is one-time and bound to this
   registration, and a foreign caller is refused. These requests never involve
   the Bluetooth helper.
4. **Result.** A durable yes emits `PairingOpened` and
   `PairingCompleted(request_id, "approved")`. On the next USB scan the phone
   appears in `ListAttachedPhones` with its approved `phone_id` (`PhonesChanged`),
   which `StartSession(incarnation, "wired", phone_id)` accepts. Approval never
   starts a session by itself. If the store's directory sync fails,
   `ConfirmPhonePairing` returns `Error.NotDurable` (or, since `1.30.0`, has already
   returned [`Error.ApprovalPending`](#approving-a-phone-on-a-slow-disk)) and the outcome is
   `"not_durable"`: never report that as an approval. A wired approval whose
   save is not confirmed authorizes nothing: `ListPhones` and
   `ListAttachedPhones` leave it out and `StartSession` refuses it with
   `Error.MalformedRequest`. The receiver retries the directory sync about once
   a second; once one succeeds the phone counts as saved and appears with
   `PhonesChanged`. The outcome stays `"not_durable"`. The same gate covers wired
   records loaded after a receiver restart: the receiver syncs the directory
   once at startup, before it takes its bus name, and keeps them out until a
   sync succeeds.
5. **One prompt per attachment.** A no, an expiry, a refused early confirm or a
   not-durable result all settle the attachment: the receiver does not ask again
   until the phone has been absent from its port for about 3 s (unplugged). The
   probe's own re-enumeration does not count. Unplugging a phone with a pending
   prompt closes it (`PairingClosed`, outcome `"cancelled"`). A request closed
   because the registration ended is not an answer: the next registered consumer
   is asked again.
6. **Barrier.** Nothing is probed between `ReleaseAll` (or registration loss)
   and `ResumeGrants`. A probe already running is stopped and reaped, and until
   then `ReleaseAll` and `GetResources` list `transport` as still revoking, so
   the release is not reported complete while it holds the USB device. Unless
   its prompt is already open, its attachment is probed again after `ResumeGrants`. A prompt already open stays
   open, because it holds no device: a yes writes the approval, which
   `StartSession` cannot use before `ResumeGrants`. No new prompt opens while the
   barrier is raised.
7. **A worker that is slow to exit.** The kernel can delay the exit of a stopped
   USB worker or probe, for example during a USB reset. The receiver keeps
   answering meanwhile. In managed mode `transport` stays listed as above, a
   `screen` hold the worker had stays `revoking` or `unproven`, and
   `ListAttachedPhones` keeps its last answer. No new probe starts. After a
   projection worker, any `StartSession` stays queued; after a probe, only a
   wired one does. Everything resumes once the worker is gone.
8. **Wireless goes undisturbed (#539).** A probe makes the phone open a car
   session over USB, which lasts until the phone leaves accessory mode; the phone
   drops a Wi-Fi session that starts before then. So:
   - No probe starts from `StartSession` for `wireless` until that session has
     ended, nor for 5 s after that or after `ResumeGrants`. A phone plugged in
     meanwhile is probed, and its `PairingRequest` sent, afterwards. Holding the
     `wifi` and `bluetooth` grants without a session delays nothing.
   - A probe that is already running finishes first. `StartSession` still returns
     at once and the attempt starts when the phone is back in phone mode. Android
     can ignore the return for about 10 s after the switch, so this usually takes
     up to 15 s and at most 30 s.
   - An unknown phone found in accessory mode, where `ReleaseAll` or a receiver
     restart cut a probe short, is first returned to phone mode, within 18 s. A
     wireless attempt waits for that too. The phone is then probed as above,
     unless it already was asked about.
   - The `PairingRequest` does not wait for the return. After a quick yes the
     phone appears in `ListAttachedPhones`, and a `wired` `StartSession` begins,
     once the probe has ended.

Limits: the receiver's per-run pairing id budget (`PairingGate::kIssuedBudget`,
64) bounds prompts until the receiver restarts; the probe switches an unknown
phone to accessory mode before the owner answers, which the phone may show; and
an unconfirmed record stays in the store file, where only the durability gate
above keeps it from authorizing anything. Production managed startup remains
disabled until row 10.

#### Managed screen gate and two consumers

In managed mode, control (`infotainmentd`) and screen/video (`infotainment-ui`)
are separate processes (`docs/resource-handoff.md` §3.2, §4.4). Feature-detect
`resources.screen_gate` with `GetExtendedCapabilities` (`1.18.0`). Standalone
refuses `ConfirmScreenRetired` with `Error.IllegalTransition` and keeps its
existing single-consumer and `SetScreenVisible` behaviour unchanged.

1. A managed session starts with the screen gate closed and no video consumer on
   either transport. The supervised wired child receives explicit pause/resume
   over the handoff channel and negotiates without waiting for a video client.
2. The gate opens only while the `screen` grant is `active`, `SetScreenVisible`
   is not `false`, and a video consumer is attached with no unretired prior
   attachment. While closed, no video unit or input is forwarded, queued units
   and input are dropped and counted, native focus is sent, phone requests for
   projected focus are answered with native, and IDR toggle escalation does not
   run (a failed restore while closed does not end the session).
3. Video attachments are serialized with strictly increasing generations,
   reported in `GetResources` as `screen.attachment`, `screen.retiring_attachment`
   and `screen.gate` (`open` or `closed`). After an active attachment ends (EOF,
   UI crash, replacement by a new socket while disconnected but alive, or
   `screen` revoke), the next attachment stays inactive with the gate closed
   while the AAP session and audio continue, until the receiver closes its gate
   and `infotainmentd` calls `ConfirmScreenRetired(incarnation, number, attachment)`.
4. `RevokeResource("screen", ...)` closes the gate and removes video use at once
   without ending the AAP session or audio; `screen` remains `revoking` (or
   `unproven` after the deadline) until both receiver gate-close proof and
   `ConfirmScreenRetired` arrive. `ConfirmScreenRetired` fails
   `Error.StaleIncarnation` on a mismatched incarnation, `Error.MalformedRequest`
   for a zero grant `number`, zero `attachment`, or unknown grant `number`,
   `Error.PeerUnauthorized` for another registration's grant, and
   `Error.StaleState` when `(number, attachment)` is not the currently retiring
   attachment (including any nonzero `attachment` that is not retiring).
5. Since `1.21.0` (#441), managed `input.sock` admission is bound to the
   current open period by a random token, on both transports (including the
   inherited wired listener). Each time the effective gate opens the receiver
   draws a fresh non-zero 64-bit value from the OS CSPRNG and reports it in
   `GetResources` as decimal `screen.open_token`; every gate close destroys it
   (`0` while closed). It is independent of the attachment and of the receiver
   incarnation, so nothing can be bound before an open, and a token kept across
   hide/show, replacement or receiver restart never matches again.
   - `infotainmentd` reads `screen.open_token` after its `SetScreenVisible(true)`
     reply and after `ResourceChanged` reports `screen` `active`, and hands it to
     the UI, which calls `InputSender::attach(path, uid, open_token)`. If the
     gate is `closed`, read again after the next such event.
   - The sender then binds it in a `kInputKindBind` (`3`) first record on every
     connection. The receiver closes a connection whose first record is missing
     (within 200 ms), malformed, not a bind, or carries any other token, and
     forwards nothing from it. Every gate close also closes the admitted
     connection, so the UI attaches again with the new token after each open.
   - If the CSPRNG fails, `screen.gate` is `open` with `screen.open_token` `0`:
     video shows but all input stays refused until the next open, and
     `DiagnosticEvent("error", "screen_open_token_unavailable", 0)` is emitted.
   - The token is a secret between the receiver and its consumer. Do not log it.
   - Standalone `input.sock` is unchanged and has no `kInputKindBind` record.

### Navigation focus

Since `1.14.0` (#430), check `navigation.focus=true` in `GetExtendedCapabilities`.
Only the registered consumer can call either method. Infotainment decides
whether Android Auto's navigation may run. This control leaves media, calls,
audio focus, screen visibility and route selection alone.

**Live behaviour (A26, 2026-12-14):** taking focus from the phone does not
just silence Android Auto. Maps stops speaking and removes its route line,
and giving focus back does not reliably resume it: the user had to tap Start
again. So `head_unit` means "Android Auto's navigation stops", not "it keeps
routing silently". To silence Android Auto's directions while its route keeps
running, leave focus with the phone and mute Android Auto's guidance audio
instead, which is infotainment's audio role (see #235).

- Call `SetNavigationFocus("head_unit")` when local guidance starts, including
  before `StartProjection` if it is already running. Call
  `SetNavigationFocus("phone")` to grant Android Auto guidance. Other values
  return `org.freedesktop.DBus.Error.InvalidArgs`. Success records the policy.
  Delivery to the phone is asynchronous.
- Read `GetNavigationFocus()` after registration and poll during projection.
  The string map contains `holder` (the chosen policy), `phone_request`
  (`none`, `request` or `release`) and `sequence` (a decimal observation
  counter scoped to the receiver process). Act on a new sequence, including
  repeated requests. Polling returns the latest observation and can coalesce
  intermediate changes. A policy change alone never creates a phone request.
- For last-started guidance, grant the phone on a new request and silence
  local cues. A later local start takes focus back. On release, resume local
  guidance if its route is still active. A release always gets a native
  acknowledgement and leaves the policy for the next request unchanged.

The default is `phone`, including standalone and consumers that never set
focus. Retiring a phone link clears `phone_request` to `none` before the receiver
tries to reconnect. Each new link starts with no request. The choice
survives reconnects and projection restarts within the registration. A
head-unit choice is sent after authentication. Unregistering or losing the
consumer name restores `phone` on any surviving link. The usual projection
teardown rules still apply.

On encrypted control channel 0, the phone sends `0x000D` and the receiver
answers with `0x000E`, using the current policy for a request. Changes of
holder also send `0x000E` without waiting for another request. Field 1 is
`NATIVE=1` (release or deny/revoke) or `PROJECTED=2` (request or grant).
An omitted request field keeps the existing projected default. AASDK
`NavFocusNotification` requires field 1, so the receiver always includes it
even though OAA marks it optional (audit D13). The getter reports no phone
acknowledgement. The live result above (#430) shows that revocation ends
Maps' guidance session rather than muting it.

### GNSS sharing

Infotainment owns GNSS and consent. Sharing defaults off. Since `1.13.0`, check
`sensor.location` in `GetExtendedCapabilities`. Only the registered consumer
may call these methods. After registration and before `StartProjection`, call
`SetLocationProvider(true)` if infotainment will share GNSS, even while
waiting for the first fix. This declaration lasts for the registration.

Send real fixes at about 1 Hz with `PushLocation`. An empty map clears the fix
without withdrawing the declaration. `SetLocationProvider(false)`, unregistering
or losing the consumer withdraws sharing and clears the fix. `PushLocation`
without a declaration returns `Error.IllegalTransition`.

A successful clear or withdrawal waits for any location send in progress to
finish. No earlier fix can be sent after the reply, including one held for
the phone's minimum interval. The supervised USB worker must acknowledge the
clear. If acknowledgement fails or times out after one second, the supervisor
stops the worker before replying, with `SIGKILL` if needed. A killed worker
sends nothing more, even while the kernel delays its exit. Bytes already written to the
transport can still arrive later.

The receiver never accesses GNSS hardware or persists fixes. Coordinates
never appear in status, signals, diagnostics or logs.
Treat the private session bus and any traces of method arguments as sensitive.

Each nonempty map replaces the whole fix. Values are base-10 integer strings.

| Key | Units and bounds |
| --- | --- |
| `latitude_e7`, `longitude_e7` | WGS84 degrees × 10⁷, inclusive ±90 and ±180 degrees respectively |
| `accuracy_mm` | Positive uint32 horizontal accuracy in millimetres |
| `monotonic_ms` | Fix acquisition time in milliseconds on the receiver host's Linux CLOCK_BOOTTIME clock, including suspend |
| `speed_mm_s` | Optional nonnegative int32 millimetres per second. Since `1.29.0` it is sent to the phone only with [driving limits](#driving-limits) on |
| `bearing_e6` | Optional degrees clockwise from true north × 10⁶, from 0 to 359999999 |
| `altitude_cm` | Optional signed int32 centimetres above the WGS84 ellipsoid |

Missing required fields, unknown keys, bad values, future times, fixes at
least five seconds old and non-increasing timestamps against the retained fix
return `InvalidArgs`. A rejected call leaves the previous fix unchanged.

At first service discovery on each link, a declared provider enables sensor
type 1 alongside night mode. The advertised list stays fixed for that link.
If first declared after discovery, the sensor becomes available on the next
link. Once the phone subscribes, the receiver sends each latest fresh sample
once, observing the requested minimum period. The timestamp controls freshness
locally. The deprecated AA timestamp field is omitted.

A declared sensor stays silent while fixes are missing or stale. The first
fresh fix after a cold start or loss of GNSS lock can reach the subscribed
phone without reconnecting. Withdrawal stops further updates. To resume on a
link that advertised location, declare the provider again and send a new fix.
Phone behaviour while the advertised sensor is silent is unverified.

**Bench only, never for normal use.** Run the reference display with
`--test-only-fixed-location` (standing still) or `--test-only-moving-location`
(54 km/h north, reporting that speed) before connecting the test phone. It declares
the provider and submits the first synthetic fix after registration, before
`--test-only-autostart` starts projection. It sends a new fix
once per second over D-Bus. Omit
the flag for the control run. Reconnect between runs. The receiver emits
`location_first_batch` once per link after sending the first fix. This
confirms a phone subscription and a successful send, not phone use of the fix.

### Day/night

Since `1.9.0` the active registered consumer chooses the phone's day or night theme with `SetDayNight(mode)`, where `mode` is `day` or `night` (#221). The receiver reports it to the phone with the Android Auto night-mode sensor (sensor type 10, `NightModeData`):

- **While projecting** it sends one night-mode report at once, as soon as the phone has asked for the night-mode sensor in this session. The phone switches its theme without a new session and without picture loss. On the Samsung A26 bench (2026-12-09) video kept 30 fps and Maps switched within about 4 s. The phone sends no reply, so the receiver cannot confirm it.
- **At session start** the stored mode is the first night-mode report, answering the phone's sensor request. A choice made while nothing projects, or before the phone has opened the sensor channel and asked for night mode, is stored and answers that request. The receiver never sends a sensor report on a channel the phone has not opened.
- Pending calls coalesce: the receiver reports only the latest accepted mode, so calls superseded before it reports (for example while a session is busy or before the phone asks) are not reported one by one. A call with the current mode re-arms delivery: unless a newer call supersedes it, the mode is reported again once the phone has asked. Anything other than `day` or `night` returns `org.freedesktop.DBus.Error.InvalidArgs` and changes nothing. A receiver without the capability returns `Error.IllegalTransition`.

There is no `auto` mode: the receiver has no light sensor, clock policy or vehicle signal. The infotainment host owns those (#86 phase 5, #269) and calls `SetDayNight` when its own policy changes. `GetDayNight` returns `mode`, `takes_effect` (always `live`) and `source` (`default` until a consumer sets it, then `consumer`). Since `1.28.0` the packaged supervisor adds `save` ([Saving on a slow disk](#saving-on-a-slow-disk)).

The packaged supervisor saves the mode in `day-night` in its state directory, with the same write and `Error.NotDurable` rules as video preferences (`Error.NotDurable`: the mode is applied, but saving it may not survive a power loss). A malformed file is ignored and the mode is day. Its wired worker receives the mode at launch and each later change over its handoff channel. The standalone wired receiver with the bus keeps the mode for the process only; its `--night-mode` flag sets the default that `GetDayNight` reports (`source` `default`) until a consumer chooses. There is no change signal.

The receiver never sends `ui_theme` in a live `UpdateUiConfig` (0x8009): on the A26 it stopped video (#343). The reference display's Alt+D and Alt+N call `SetDayNight` when `display.day_night` is advertised, and `--test-only-control-stdin` accepts `daynight day|night`. The receiver logs a `day_night` event (with `mode` and `mono_ns`) for each session start and for each value it hands on, not for each call: `session_start`, `forwarded` (the supervisor handed the latest value to its wired worker), `sent` (a report went to the phone) or `stored` (the latest value is kept because the phone has not asked yet, or the send failed, then with `error`). Wired and wireless sessions log the same events.

### Driving limits

Since `1.29.0` (#431) the receiver tells the phone by default that nothing is restricted while driving, over USB and Wi-Fi, in standalone and managed mode:

- Service discovery declares a touchscreen in the pixels of the first offered video profile, with driving status (sensor type 13) beside it. When the phone subscribes, the receiver answers once with status `0`, unrestricted. It never sends another status.
- The fixes from `PushLocation` go to the phone without `speed_mm_s`, also when it is `0`. The receiver never sends a zero in its place. Position, bearing, altitude and accuracy are unchanged.

The runtime setting `driving_limits` (`on` or `off`, default `off`) covers both transports. `on` restores the phone's own limits: driving status is not advertised, and the client's speed is sent. The touchscreen stays. Offer it as a user setting, from its row in `GetRuntimeSettings`, and apply it with [`ApplySettingsNow`](#apply-now). The operator default is `--driving-limits` on either receiver.

Driving status is never advertised without the touchscreen, because Android Auto then crashes on the phone when it opens a keyboard. The receiver refuses to encode such a service list.

Measured on a Samsung A26 over USB on 2026-12-26 with a bench build (Android Auto 18.2, Maps 26.50, synthetic position at 54 km/h):

| | No driving status, with a touchscreen | Driving status `0`, with a touchscreen |
| --- | --- | --- |
| Maps search keyboard | Locked ("Voice only while driving"), even standing still | Usable |
| Long lists, speed sent | "Safety pause" at the 7th swipe | "Safety pause" at the 7th swipe |
| Long lists, moving without speed | "Safety pause" at the 7th swipe | No pause in 24 swipes |

Not measured: Wi-Fi, a real drive, other phones, and touch when the phone picks an offered profile other than the first.

### Apply now

Since `1.10.0` the active registered consumer of the packaged supervisor can apply saved settings to the running projection instead of waiting for the next phone session (#221). Feature-detect `settings.apply_now` with `GetExtendedCapabilities`. The setters are unchanged: `SetVideoPath`, `SetVideoProfile` and `SetDisplayDescription` still only save. Call them for every change the user made, then call `ApplySettingsNow()` once. It applies everything saved that differs from what is running, by class (`apply_class`), measured on a Samsung A26:

| Class | Settings | What `ApplySettingsNow` does | Cost |
| --- | --- | --- | --- |
| `live` | Content insets, stable content insets | Sends one UpdateUiConfig with only the two insets, scaled to the selected stream. The phone merges fields, so content margins stay. The insets are checked on the running stream with its current content margins (screen rules and the pane floor), and again right before sending: if the phone switched streams meanwhile they are not sent and fail. The phone's echo confirms them. One update is in flight at a time; a newer call's insets follow once it is answered, so an answer never confirms a newer request. | None (the A26 echoed in 14–65 ms) |
| `live_gap` | Video path | Changes the path the display plans for this projection (`projection.path` and `planned.path` in `GetVideoSettings`). The display then reopens its decoder at the next keyframe and reports the new route with `ReportVideoPath`. While the switch waits, the display's next `RequestIdrRecovery` makes the receiver force the keyframe with a focus transition, because the A26 ignores a plain IDR request. | A 0.7–1.6 s picture gap. About 4 s when the switch also changes the automatic offer ([automatic video](#automatic-video)) |
| `reconnect` | Density, real density, pixel aspect, stream margins, video profile, a content margin request that reads `restart_required`, and since `1.11.0` a non-live [runtime setting](#runtime-settings) of the running transport that differs from what its session read | All of them share one controlled session restart: the receiver ends the phone session and a new one starts with the saved values while the projection stays requested. The consumer's video connection stays open (in managed mode it closes, see [controlled restart](#controlled-restart-in-managed-mode)); the new stream starts with an IDR, possibly at another profile. Trust and enrolment are unchanged. | About 4 s without picture on a wired A26 (one of seven spike restarts took 10.8 s while the phone re-enumerated). Wireless needs the phone to reconnect and is not measured. |

When live and reconnect changes are both pending, the restart carries the insets too. At most one restart is in flight. A call while one is in flight is absorbed when the new session has not started yet (it reads the saved values anyway); a call after the new session started queues at most one follow-up restart, however many calls arrive (`restart.follow_up`). The reply is one token:

| Reply | Meaning |
| --- | --- |
| `next_session` | Nothing runs that could take the change now (no projection, or no phone session has advertised its screen yet), or the only change waits for the next projection (no part does today, see the rules below). Everything saved applies at the next start. No signal follows. |
| `nothing_to_apply` | The running session already uses every saved value. No signal follows, and `GetApplyStatus` keeps showing the previous batch. |
| `applying` | The call was processed: work started, finished at once (a route the display already runs), or failed at once. `GetApplyStatus` is authoritative, including for an immediate failure or a cancellation. Insets saved while the session has advertised its screen but not yet selected a stream count as work: they go out once a stream runs, or fail with `insets_send_failed` when none starts within 30 s or the phone session ends first. Insets in flight when the phone session ends fail with `insets_not_acknowledged`. When the wired link is replaced, they apply if the new link advertised them and fail with `link_reset` otherwise (see the rules below). They are never sent on a later session or link. |

When the work started by a call ends, the receiver emits `DiagnosticEvent("info", "settings_applied", consumer_id)` if every part applied, `DiagnosticEvent("info", "settings_apply_partial", consumer_id)` if some parts applied and the rest waits for the next projection, and `DiagnosticEvent("warning", "settings_apply_failed", consumer_id)` if a part failed, also for a batch a projection stop cancelled. A batch that a call answered with `applying` always ends with exactly one of these events: if its live work went away (for example insets reverted before they went out) and only a deferral is left, it ends with outcome `next_session` and `DiagnosticEvent("info", "settings_apply_deferred", consumer_id)`. A call that only deferred, in a batch no call answered with `applying`, emits nothing. Subscribe to `DiagnosticEvent` before calling `ApplySettingsNow`: the event can be emitted before the reply arrives. `GetApplyStatus` returns:

| Key | Values |
| --- | --- |
| `outcome` | `idle` (nothing applied yet for this registration), `applying`, `applied`, `partial` (some parts applied live, the rest waits for the next projection), `next_session` (nothing ran live, everything waits for the next projection), `failed` (a part really failed) or `cancelled` (a projection stop cut the batch short). Ignore unknown values. |
| `insets` | `pending`, `applied`, `failed` or `cancelled`. Absent when the last call sent none, or when a session restart in the same batch carried the insets instead. |
| `path` | `switching`, `applied`, `failed`, `next_projection` or `cancelled`. |
| `restart` | `restarting`, `applied`, `failed` or `cancelled`. |
| `restart.follow_up` | `true` while a follow-up restart is queued. |
| `reason` | Why a part failed or waits: the first failed part's reason, otherwise the deferral's; absent when every part applied. Values: `insets_not_acknowledged`, `insets_send_failed`, `insets_invalid`, `link_reset` (the wired link was replaced and the new link does not advertise this batch's latest insets; call again), `path_switch_unsupported`, `path_not_reported` (no report within 20 s), a `ReportVideoPath` cause such as `decode_failed`, `restart_unavailable`, `restart_timeout` (no new session selected a stream within 30 s), `runtime_settings_pending` (runtime settings kept changing after each restart read them) or `profile_unavailable`. Ignore unknown values. |

Values carry no identifiers. Rules:

- Explicit video choices never fall back silently. A path the display cannot open fails with the display's cause and the saved path stays. Every path switches live, `nvdec_cpu` after `gpu_zero_copy` included. Until #354 was fixed (the reference display's zero-copy decoder closed NVIDIA's own buffer descriptors and never freed the buffers, so its next `nvdec_cpu` decoder failed with `decode_failed`), that one switch waited for the next `StartProjection`: `path` read `next_projection` with reason `path_switch_unsupported`, and the batch ended `next_session` or `partial`. Those values and the `settings_apply_partial` and `settings_apply_deferred` events stay in the contract for a part that has to wait for the next projection, but no part does today.
- A projection stop (`StopProjection`, `pairing_only`, disabling the active transport, unregistering) cancels what is in flight and settles the batch as `cancelled`. Saved values stay saved. Unregistering also clears the status, so the next consumer starts at `idle`.
- A path that failed in this projection (the display reported a cause, or reported nothing within 20 s) is tried again by the next `ApplySettingsNow`, as a new attempt. Switching between `automatic` and `software` while the display already runs software settles at once without reopening.
- On wired, a reconnect of the phone link inside the session (#361) advertises the latest insets the receiver planned in that session, or the session-start screen if it planned none, and the `advertised.*` keys of `GetDisplayDescription` follow what the current link advertised. Nothing is sent again on the new link. If the link is replaced while a batch's insets are in flight or applied (for example while its path switch runs), `insets` reads `pending` until the new link has sent its service discovery and runs a stream, then `applied` when what it advertised, on that stream, is the batch's latest planned insets and `failed` with reason `link_reset` otherwise: when the new link sent its service discovery before the latest request reached the wired worker (the worker takes any request it has received just before that discovery), or no new link advertised its screen and ran a stream within 30 s of the first replacement (later replacements do not extend that wait), or the phone session ended first (a later phone session never settles it). A repeat service discovery on the same link advertises the same screen as its first. An `ApplySettingsNow` whose insets equal the ones waiting for the new link joins that wait: it replies `applying` and changes no deadline or state. Only different insets supersede it (they are then sent on the new link, with their own deadline). The `insets` part follows from one comparison: the latest insets, scaled to the stream the phone is running, against what the phone last reported for that stream (its echo for that stream, or the screen the current link advertised; unknown after a link reset until the new link advertises, or after an unanswered request). It reads `applied` whenever they are equal, with no send and whatever it read before (for example `failed` with `link_reset` for insets the user has since replaced); `pending` while a send or the new link's advertisement is awaited; otherwise `failed` with the last reason. Once a batch's insets went out, its `insets` key stays until the batch ends: when the phone switches stream (or stops it) while the batch is still open, an echo for the old stream says nothing about the new one, so `insets` reads `pending` again and the insets are sent again for the running stream (or wait up to 30 s for one), and when that phone session ends first, `insets` reads `failed` with `link_reset`. Insets the batch never sent and that were reverted leave no `insets` key. Behind insets sent and not yet answered, the same insets are checked once more after the answer and sent again only if the phone does not lay them out on its current stream. After a `link_reset`, call `ApplySettingsNow` again: it sends the insets on the new link, or replies `nothing_to_apply` when the new link already has them. Insets are only ever sent on the link they were planned for: the wired worker answers a request that crossed a link reset as not acknowledged without sending it. A controlled restart replaces the link too, but the new session advertises the saved insets: the `insets` key is then absent and never fails this way.
- A batch settles as soon as the receiver sees its last part finished: in its control loop, or inside an `ApplySettingsNow` call (a batch that call finds finished, or a part that finishes or fails at once). On wired, the receiver reads the reports the worker queued (insets answers, link resets) before each control-loop settlement and before it dispatches bus calls.
- Live insets are reconciled with what the phone is known to lay out. A request that went out without a confirmed answer (refused, or no echo within 3 s) leaves the phone's layout unknown, so the next call sends the planned insets even when they equal the advertised ones. A newer call's insets go out after the request in flight is answered, whatever that answer was; `insets` settles from the answer to the latest call's insets. Insets that a later call reverted before they went out leave no `insets` key and do not count as live work for `partial`.
- The restart works on both transports. Live insets and the path switch work on both transports. Only wired has been verified on a phone.
- The reference display applies saved settings with F4 and, test-only, with the `apply`, `apply_status` and `video path|profile VALUE` commands on `--test-only-control-stdin`.

### Runtime settings

Since `1.11.0` the active registered consumer of the packaged supervisor can change the operator flags that are safe at run time (#221). Feature-detect `settings.runtime` with `GetExtendedCapabilities`. The operator's flags stay the defaults; a consumer value replaces one until `ResetRuntimeSetting`. Every setting belongs to one transport, except `driving_limits`, which covers both:

| Name | Type and bounds | Default | `takes_effect` | `apply_class` |
| --- | --- | --- | --- | --- |
| `wireless.diagnostics` | `on` or `off` | `--diagnostics` (`off`) | `live`: redacted diagnostic events start or stop at once | `live` |
| `wireless.idr_recovery` | `auto`, `nudge` or `transition` | `--idr-recovery` (`auto`) | `live`: the next recovery step follows it | `live` |
| `wireless.video_pacing` | `on` or `off` | `--video-pacing` (`on`) | `next_projection` | `reconnect` |
| `wireless.video_delay_ms` | `match` or `0`..`180` | `--video-delay-ms` (`match`) | `next_projection` | `reconnect` |
| `wireless.video_max_unacked` | `1`..`8` | `--video-max-unacked` (`4`) | `next_projection` | `reconnect` |
| `wired.idr_recovery` | `auto`, `nudge` or `transition` | `auto` | `live`: forwarded to the running wired worker | `live` |
| `wired.video_pacing` | `on` or `off` | `off` | `next_session` | `reconnect` |
| `wired.video_delay_ms` | `match` or `0`..`180` | `match` | `next_session` | `reconnect` |
| `driving_limits` | `on` or `off` | `--driving-limits` (`off`) | `next_projection`; over USB already the next phone session | `reconnect` |

`next_session` means the wired worker reads the value when it is launched, once per wired phone session. `next_projection` means the wireless media pipeline reads it when the wireless transport starts projecting (`StartProjection`, a switch from wired, or a controlled restart): a phone that reconnects over Wi-Fi inside the same projection keeps the old value. [`ApplySettingsNow`](#apply-now) applies either kind now with one controlled session restart. This also holds while the wireless transport projects without a phone (waiting, or between reconnects): the run has already read its values, so `ApplySettingsNow` restarts the run, and `restart` reads `applied` once the new run has read them. A restart is `applied` only when the running transport uses every saved runtime value: if a value changed after the replacement run or session read them, the receiver restarts again at once instead of settling. These automatic restarts keep the first restart's 30 s deadline and stop after 3: if a value is still pending then, `restart` reads `failed` with reason `runtime_settings_pending`. Call `ApplySettingsNow` again once the values are settled. The supervisor passes the wired worker none of its own media flags, so the wired defaults are the worker's built-in ones, and the wired worker only gets an argument for a value the consumer chose. `driving_limits` is the exception: the supervisor's `--driving-limits` is the default for both transports.

A fixed video hold above 0 needs an audio playout buffer: `SetRuntimeSetting("wireless.video_delay_ms", N)` with `N` > 0 is refused while the operator runs `--audio-playout-ms 0`. Wired playout is always on. A saved value that the operator's current flags no longer allow stays saved, reads `source` `not_applicable` with the value in `saved`, and the default applies.

`GetRuntimeSettings` returns one `a{ss}` row per setting, in the order of the table above:

| Key | Values |
| --- | --- |
| `name` | The setting's name. Ignore rows with unknown names. |
| `transport` | `wired`, `wireless` or, since `1.29.0`, `both`. |
| `type` | `choice` (one of `choices`), `integer` (`min`..`max`) or `match_or_integer` (`match`, or `min`..`max`). |
| `choices`, `min`, `max` | The allowed values. |
| `value` | The value in effect for the next read: the consumer's applicable value, otherwise the default. |
| `default` | The operator's value. |
| `source` | `default`, `consumer` or `not_applicable`. |
| `saved` | Only with `not_applicable`: the saved value the flags refuse. |
| `takes_effect` | `live`, `next_session` or `next_projection`. |
| `apply_class` | `live` or `reconnect`: what `ApplySettingsNow` does for it. |
| `save` | Since `1.28.0`: whether the choices are on disk, see [Saving on a slow disk](#saving-on-a-slow-disk). One file holds them all, so every row reads the same. |
| `pending` | Only for a non-live setting of the transport that is running a session, or of both: `true` when the session runs with another value (`ApplySettingsNow` would restart it). |

`SetRuntimeSetting(name, value)` returns `org.freedesktop.DBus.Error.InvalidArgs` for an unknown name or a value outside the setting's type and bounds, and changes nothing. A choice is matched exactly (lower case, no spaces). Integers are canonical unsigned decimal: no sign, no leading zero except `0` itself. A saved file with any other spelling is ignored as malformed. The supervisor saves the choices in `runtime-settings` in its state directory with the same write and `Error.NotDurable` rules as video preferences, and keeps them across restarts. A malformed file is ignored. There is no change signal: re-read `GetRuntimeSettings` after a change. The receiver logs a `runtime_settings` line with every value after each accepted change, and `idr_recovery_strategy` / `idr_recovery_forwarded` when a live strategy reaches a session.

Kept off this API on purpose: sockets, store and state paths, bus addresses, phone ids, `--managed-by`, `--port`, `--require-usb-serial`, the Wi-Fi and AP flags (`--ap-channel`, the helper bus), `--pairing-only` (use `SetProjectionMode`), `--duration-ms`, `--reconnect-ms`, `--require-video-consumer`, `--wired-enrolment` and test-only flags. Video path and profile, the screen description and day/night have their own methods. The audio flags (`--audio-playout-ms`, `--audio-catch-up-watermark-ms`, `--audio-max-unacked`, `--audio-sink`) wait for an owner decision: infotainment owns audio, and playout must not lose audio.

The reference display lists the settings with the test-only `runtime` command and changes one with `runtime NAME VALUE` (`runtime NAME default` resets it) on `--test-only-control-stdin`.

### Enrolment Sequences and `ForgetPhone` Semantics

Both enrolment flows keep all user-facing prompts in infotainment. Neither flow auto-approves a phone.

#### Wireless enrolment sequence (`src/ipc/ControlPairing.cpp`, `src/ipc/ControlComparison.cpp`)

1. **Precondition — one unadmitted public BR/EDR device, no approved phone connected:** `RequestAddPhone()` synchronously *prepares and binds* a peer (`BusClient::prepare` -> helper `PollPeerV1`/`BindPeerV1`). The helper observes by the table in `docs/system-helper.md`, "Peer selection"; it refuses ambiguity and more than 16 outstanding observations. The receiver refuses a phone that is already approved at once, with no `PairingRequest`, so a second phone cannot be added while an approved one is connected (a standalone limit). Both refusals surface as `org.freedesktop.DBus.Error.Failed`. The UI must establish this condition *before* requesting: the new phone discoverable and visible, no other unadmitted public-address device (paired or not, revoked included) in BlueZ's inventory, and no approved phone connected. Approved phones that stay bonded but unconnected do not count. A refused request is "candidate set not ready", never a transient error to retry blindly (blind retries spend the one-time ids).
2. **Request:** Registered consumer calls `RequestAddPhone()` -> receives one-time `request_id` and `PairingRequest(request_id)`.
3. **Open enrolment window:** Registered consumer calls explicit `ConfirmPhonePairing(request_id)`, which activates the helper's 60 s pairing window and emits `PairingOpened(request_id)`. `GetPairingComparison` fails closed until this window is open and matches `request_id`.
4. **Wait for comparison:** Poll `GetPairingComparison(request_id)` until the phone's Bluetooth numeric comparison arrives (`challenge_id`, 6-digit `comparison`, `address`, `adapter`).
5. **Present to human:** Display the comparison in infotainment's UI and obtain an explicit accept or reject decision (keep raw `address`/`adapter`/`comparison` out of logs and telemetry).
6. **Respond with both IDs:** Call `RespondPairingComparison(request_id, challenge_id, accept)`. A successful return acknowledges the human answer and can return **before** bond verification (`PairingBondConfirmedV1`, `PairingBondAcknowledgedV1`) and durable approval (`PairingBondCommittedV1`) finish; subsequent reconciliation/commit runs asynchronously in `advance_enrolment()`.
7. **Commit outcomes differ by durability (`advance_enrolment()`, `src/ipc/ControlComparison.cpp`):**
   - **Durable trust write, helper commit fails:** the approval is **kept**, although the receiver still emits `pairing_commit_failed` for the helper step. It ends the pairing window, records outcome `"approved_commit_failed"` (`PairingCompleted` / `GetPairingOutcome`), and schedules bond reconciliation, which brings the helper in line with the stored approval. The phone is approved; do not send the owner through enrolment again.
   - **Trust write committed but not durable:** the receiver emits `pairing_commit_failed` and withdraws the approval in the write itself, before anything is offered to the helper (then tracked revocation -> bond reconciliation). Local retraction durability is tracked separately from helper cleanup:
     - `"retracted"` when the local store removal is confirmed durable (even if helper cleanup legs remain pending and tracked);
     - `"not_durable"` when the removal rename landed in the store but its directory `fsync` failed (crash durability of the removal remains unconfirmed);
     - `"retraction_failed"` when the retracting write could not be written (this run neither trusts the phone nor offers it to the helper, but the record can still be in the file and be back after a restart; the helper source is retired through the tracked cleanup path before dropping the receiver window). Read `ListPhones` after the restart and call `ForgetPhone` if the phone is listed.
   - **Pairing outcome lifetime and registration boundary (`1.2.0+`):** Consumers detect `pairing.outcomes` in `GetCapabilities` (or `ContractSemVer >= 1.2.0`) and learn the final outcome either via the `PairingCompleted(request_id, outcome)` signal or by polling `GetPairingOutcome(request_id)`. The closed set of outcome strings is `"pending"`, `"approved"`, `"approved_commit_failed"`, `"not_durable"`, `"retracted"`, `"retraction_failed"`, `"rejected"`, `"cancelled"`, `"expired"`, and `"failed"`. The outcome reports whether the trust-store change was durable; the outcome record itself lives in memory in the receiver process, belongs to the issuing registration, and lasts only as long as the receiver (a restart loses the record). Querying a `request_id` from a previous/foreign registration returns `Error.PeerUnauthorized`; a zero or unknown `request_id` returns `Error.MalformedRequest`. Once a request reaches a terminal outcome, subsequent window cleanup (`CancelPhonePairing` or window timeout) never overwrites it. Legacy `1.1.0` receivers lack this API and require showing a non-final "pairing finished; confirming" state.

#### Wired enrolment sequence (`docs/wired-enrolment.md`)

This is the standalone flow. In managed mode the receiver opens the request itself; see [managed wired approval](#managed-wired-approval).

1. **Refused candidate:** An unapproved phone connects while `aa-wired-receiver --wired-enrolment` is running (with session bus enabled, not `--no-bus`). Admission refuses it (`transport_unauthorized_peer`) and opens a 120 s candidate window (`wired_enrolment_open`, `WiredEnrolment::kCandidateFreshness`) bound to that refused identity. The window never outlives the receiver run: it is `min(now + 120 s, the receiver's --duration-ms deadline)`, so a short `--duration-ms` truncates the candidate window. A refusal older than the window is stale (`RequestAddPhone` binds nothing).
2. **Request:** Registered consumer calls `RequestAddPhone()` -> receives one-time `request_id` and `PairingRequest(request_id)`. The request itself is fresh for 60 s (`PairingPolicy::kConfirmWindow`): the confirmation must land inside it or the request is spent.
3. **Inspect candidate:** Consumer calls `GetPairingCandidate(request_id)` (`1.1.0+`) -> receives `transport` (`"wired"`), `label` (per-process pseudonym matching `phone_id` in the refusal log, not a persistent `phone_id`), and `strength` (`"serial-backed"`). Confirming before calling `GetPairingCandidate` is refused and closes the request.
4. **Present to human:** Show `label` in infotainment's UI and obtain an explicit yes/no.
5. **Confirm or decline:** Subscribe to `PairingCompleted` *before* calling `ConfirmPhonePairing` on the wired path. Call `ConfirmPhonePairing(request_id)` to approve durably (emits `PairingOpened` and `PairingCompleted(request_id, "approved")`), or `CancelPhonePairing(request_id)` to decline without writing (`"cancelled"`). If directory `fsync` fails after bounded retries, `ConfirmPhonePairing` returns `Error.NotDurable` and closes the request (`"not_durable"`) — never report approval as succeeded. If the disk is slow, it returns `Error.ApprovalPending` since `1.30.0`: the approval is [still being saved](#approving-a-phone-on-a-slow-disk), the receiver keeps running until the write has ended and for one more second, also when the write fails or a stop was requested, and `PairingCompleted` gives the result. A durable confirm *is* the completed enrolment: `WiredEnrolment::pairing_confirmed` sets its completion result while handling the call, and the receiver's enrolment loop then closes the bus and exits (`wired_enrolment_approved`, exit 0). Because the receiver exits immediately after a durable confirm, polling `GetPairingOutcome` afterwards can lose the service even though `PairingCompleted` was already emitted; wired consumers must take the final result from the `ConfirmPhonePairing` reply or the `PairingCompleted` terminal signal. Do **not** call `CancelPhonePairing` after a durable confirm — the receiver can exit before serving it and the approval needs no closing (it stays; if called before exit, it does not overwrite `"approved"`).
6. **Restart the receiver:** Restart `aa-wired-receiver` after approval for a fresh admission check. If the phone is still in accessory mode, the receiver issues a targeted USB reset, repeated up to 5 times at 3 s intervals while the phone stays in accessory mode, and waits for phone mode so it can check the full approved identity on the selected port.

#### Timing limits

- **120 s wired candidate window** (`WiredEnrolment::kCandidateFreshness`): a refusal older than that cannot bind a request.
- **60 s request freshness** (`PairingPolicy::kConfirmWindow`): a one-time `request_id` must be confirmed within 60 s of the request; the same 60 s bounds an open wireless comparison window, and a bound wireless candidate handle is itself only usable for 60 s (`BluezBackend::observe` observation expiry).
- **Duration truncation:** the wired candidate window ends at `min(now + 120 s, receiver --duration-ms deadline)`; a receiver started with a short `--duration-ms` offers a correspondingly shorter window.

#### `ForgetPhone` partial outcomes and approved-phone listing

- **Approved-phone listing (`1.2.0+`):** `org.custom.AndroidAutoReceiver1` (`1.2.0`, capability `phones.list`) provides `ListPhones() -> aa{ss}` for the active registered consumer only. Each entry returns `phone_id` (the decimal `uint64` passed to `ForgetPhone`), `label` (per-process pseudonym `id-<hex>`), `transport` (`"wired"`, `"wireless"`, or `"opaque"`), and `strength` (`"serial-backed"`, `"port-only"`, `"bond-backed"`, `"opaque"`). Trust-store schema v3 records no timestamps, so `last_seen` / `approved_at` is omitted; `aa{ss}` allows adding optional keys in future minor versions. Consumers must still **never** read `approved-phones.json` directly (that violates the ownership and privacy boundary), and `GetPairingCandidate` still exposes no persistent `phone_id`.
- **Partial outcomes and retry scope (`src/ipc/ControlPairing.cpp`, `src/ipc/ControlRevocation.cpp`, `src/ipc/ControlService.cpp`):** `ForgetPhone(phone_id)` removes the phone from the local trust store first and then executes, **on the wireless path only**, the helper AP rotation (`RevokeAP1`) and bond demotion (`RevokePeerV1` / reconciliation).
  - **The background refresh loop finishes pending AP revocations by itself (`#371`).** `ControlService::refresh_consumer_owner` retries pending phone revocation records with bounded pacing and exponential backoff, retrying only the newest pending AP revocation and settling older pending AP legs once it completes (so the helper never rotates the AP again for an older phone). Explicit `ForgetPhone(phone_id)` retries still resume the existing record directly.
  - **Bond reconciliation can settle the bond leg by itself.** A successful `ReconcileBondsV1` cycle marks a pending bond leg complete once the store no longer approves that identity (the helper demoted the bond and keeps it refused, `#136`), so it clears without a `ForgetPhone` retry and emits `phone_revocation_external_complete`.
  - **Transport scope:** the wired receiver starts its control service without a helper confirmation backend (`ControlBusService::Deps` with `confirmation == nullptr`). There is no AP to rotate and no BlueZ bond to demote on that path, so `ForgetPhone` on `aa-wired-receiver` is a local-store revocation only: a pending bond leg reports `helper_unavailable`, and the AP leg is treated as complete without helper work. Treat the AP/bond description in this section as wireless-only.
  - **Reporting:** local revocation can land before the helper legs complete, and `ForgetPhone` can return `org.freedesktop.DBus.Error.Failed` with message `"revocation pending"` when the helper accepted AP rotation but shutdown outlived its 250 ms confirmation budget (distinct from `"system helper unavailable"` when the helper is unreachable, or the non-durable store error). Never announce a completed forget from the method's return alone; `phone_revocation_ap_pending` / `phone_revocation_bond_pending` / `phone_revocation_external_complete` are the tracked states.

### Receiver Signals

| Signal | Signature | Notes |
| --- | --- | --- |
| `PairingRequest` | `t` | One-time `request_id` awaiting `ConfirmPhonePairing`. Since `1.23.0` also emitted unrequested in managed mode for a refused never-approved USB phone ([managed wired approval](#managed-wired-approval)). |
| `PairingOpened` | `t` | Pairing window opened (or wired approval committed) for `request_id`. |
| `PairingClosed` | `t` | Pending request or open window closed for `request_id`. |
| `PairingCompleted` | `ts` | Terminal outcome for `request_id` (`1.2.0`, `pairing.outcomes`): `"approved"`, `"approved_commit_failed"`, `"not_durable"`, `"retracted"`, `"retraction_failed"`, `"rejected"`, `"cancelled"`, `"expired"`, or `"failed"`. Never carries identifiers or secrets. |
| `StateChanged` | `st` | Mirrors `GetState`: `projection_state`, `consumer_id`. |
| `DiagnosticEvent` | `sst` | Low-rate structured diagnostic: `severity` (`"info"`, `"warning"`, `"error"`), `event`, numeric `subject_id`. Never carries identifiers or secrets. |
| `PhonesChanged` | `` | The attached set changed (`1.17.0`, #269). No arguments. The active consumer refreshes with `ListAttachedPhones`. |
| `ResourceChanged` | `ttstss` | Resource grant state transition (`1.16.0`, `#269`): `incarnation`, `registration`, `resource`, `number`, `state`, `reason`. Never carries identifiers or secrets. |
| `AudioFocusRequested` | `tttttus` | `1.32.0` (#235), draft, sent to the active consumer only: `incarnation`, `registration`, `session`, `grant` (0 without a live one), `request`, `type` (1 gain, 2 transient, 3 may duck, 4 release), `stream` (always `unknown`). |
| `AudioStateChanged` | `ttttss` | `1.32.0` (#235), draft, sent to the active consumer only: `incarnation`, `registration`, `session`, `grant`, `state` (`unattached`, `flowing`, `pressure`, `eof`, `fault`), `cause`. |

The wired receiver allows 30 seconds by default from link loss to active projection.
`--reconnect-ms` overrides this window (1–120000 ms). If the window expires,
the wired lifecycle reports `failed` and the receiver exits. The packaged
supervisor starts its wired worker with a 5 s window, so wireless can take
over soon after an unplug. A phone still plugged in goes back through
arbitration: a new wired worker starts after the backoff, unless wireless has
started a session or bootstrap in the meantime. That worker can take about 17 s
to give up on a phone that never leaves accessory mode (#505). A live wireless session is
never preempted.

### Receiver Properties

| Property | Type | Access | Value |
| --- | --- | --- | --- |
| `ContractSemVer` | `s` | `read` | `1.32.0` |

### Receiver Errors

Custom contract errors defined in `src/ipc/dbus_adapter/DispatchReply.hpp`:

| Error | Meaning |
| --- | --- |
| `org.custom.AndroidAutoReceiver1.Error.UnsupportedContractMajor` | Caller addressed an unsupported `org.custom.AndroidAutoReceiverN` major version. |
| `org.custom.AndroidAutoReceiver1.Error.PeerUnauthorized` | Caller UID mismatch, unowned consumer name, not the active consumer, or `GetPairingOutcome` queried with a `request_id` issued to a different registration. |
| `org.custom.AndroidAutoReceiver1.Error.ConsumerRejected` | Another consumer is already registered, no consumer is registered, or pairing request/window already open or spent. |
| `org.custom.AndroidAutoReceiver1.Error.MalformedRequest` | Zero or unknown `request_id` in `PairingGate` (`src/ipc/PairingGate.cpp`) or `GetPairingOutcome`, zero `number`/`attachment` or unknown grant `number` in `ConfirmScreenRetired` (`1.18.0`; a nonzero non-retiring `attachment` for an owned grant returns `Error.StaleState`), invalid `StartSession` transport, or a phone outside its approved transport. Not used for D-Bus signature or viewport-bounds errors. |
| `org.custom.AndroidAutoReceiver1.Error.QueueFull` | Pending pairing table full (`8`), tracked revocation queue full (`256`), or gate-lifetime request budget spent (`64`; restart required). Since `1.32.0` also: no memory for an `audio` grant's `capacity_ms`. Since `1.30.0` also: another [approval is still being saved](#approving-a-phone-on-a-slow-disk), so repeat the call once that has ended. |
| `org.custom.AndroidAutoReceiver1.Error.IllegalTransition` | Invalid state transition or a member this receiver does not offer (e.g., an audio handoff member without `audio.handoff.draft`, `StartProjection` while projecting, `RequestIdrRecovery` while stopped or while no phone session is projecting video, including an active or degraded session whose video is not projecting). |
| `org.custom.AndroidAutoReceiver1.Error.NotWiredCandidate` | `GetPairingCandidate` called on a request with no wired candidate (e.g., wireless request). Request stays pending. |
| `org.custom.AndroidAutoReceiver1.Error.ApprovalPending` | Since `1.30.0`: the approval is accepted but [still being saved](#approving-a-phone-on-a-slow-disk). It is neither approved nor refused yet. Wait for the pairing outcome. Also the answer to `CancelPhonePairing` for that request. |
| `org.custom.AndroidAutoReceiver1.Error.NotDurable` | A record was written and directory `fsync` failed. For wired `ConfirmPhonePairing`, the request is spent and approval is unconfirmed. For a video setter, re-read the choice. |
| `org.custom.AndroidAutoReceiver1.Error.StaleIncarnation` | A grant call, an audio handoff call, `StartSession`, or `ConfirmScreenRetired` supplied an `incarnation` that does not match the current receiver incarnation (`1.16.0`, G1/G8). Changes nothing. |
| `org.custom.AndroidAutoReceiver1.Error.StaleState` | An audio handoff call named an endpoint, session, grant or focus request that is not the current one. A grant call, `StartSession`, or `ConfirmScreenRetired` failed because of a raised barrier, missing wireless grant, mismatched barrier generation, mismatched `want_id`, `replaces`, or retiring attachment, or resource currently `revoking` or `unproven` (`1.16.0`, G3/G6/G7). |

### Wire Dispatch Errors

Standard D-Bus errors returned by `src/ipc/dbus_adapter/ControlDispatcher.cpp` before or around method execution. The table covers the **receiver-interface methods** (`org.custom.AndroidAutoReceiver1`); the `Properties` and `Introspectable` standard interfaces have their own behaviour, listed after it.

| Error | When returned |
| --- | --- |
| `org.freedesktop.DBus.Error.InvalidArgs` | Wrong D-Bus method signature, unparseable or trailing body bytes, invalid boolean value (`> 1`), `ForgetPhone(0)`, or out-of-range `SetDisplayViewport` bounds (`width`/`height` not in `1..8192` or `dpi` not in `1..2000`). |
| `org.freedesktop.DBus.Error.Failed` | Missing daemon-stamped unique sender name, a failed peer-identity lookup on the session bus during `RegisterConsumer` or `admit()` UID lookup (timeout/transport error; emits `DiagnosticEvent("warning", "peer_lookup_failed", 0)`, fails closed and retryable, distinct from `Error.PeerUnauthorized`; forged replies followed by a timeout still return `Error.PeerUnauthorized`, and a failed owner lookup for an already-registered consumer in `require_consumer()` tears down registration and returns `Error.ConsumerRejected`), or any trust/helper/internal error without a custom mapping above (including `trust_unknown_phone`, `trust_rejected`, `helper_rejected`, `helper_unavailable`, and `trust_store_not_durable` outside `ConfirmPhonePairing`). |
| `org.freedesktop.DBus.Error.UnknownObject` | Object path is not `/org/custom/AndroidAutoReceiver`. |
| `org.freedesktop.DBus.Error.UnknownInterface` | Interface is not `org.custom.AndroidAutoReceiver*`, `Properties`, or `Introspectable`. |
| `org.freedesktop.DBus.Error.UnknownMethod` | Unknown member name on the interface. |

Standard-interface behaviour (`src/ipc/dbus_adapter/PropertiesDispatch.cpp`):

- `Properties.Get` / `GetAll` return `ContractSemVer`; an unknown property name returns `org.freedesktop.DBus.Error.UnknownProperty`, an unknown or foreign interface returns `UnknownInterface`, and malformed arguments return `InvalidArgs`.
- `Properties.Set` never writes: `Set` of `ContractSemVer` returns `org.freedesktop.DBus.Error.PropertyReadOnly`, an unknown property name returns `UnknownProperty`, and a malformed body returns `InvalidArgs`.
- `Introspectable.Introspect` returns the receiver's XML. A call with the right member name but an unexpected signature or a non-empty body returns `org.freedesktop.DBus.Error.UnknownMethod` (not `InvalidArgs`), and any other member on that interface returns `UnknownMethod` too.

---

## 3. AF_UNIX Video and Input Framing ABI and Display Geometry

Both media/input sockets use `AF_UNIX` `SOCK_SEQPACKET`, live in `$XDG_RUNTIME_DIR/android-auto-receiver/` (fallback `/run/user/$UID/android-auto-receiver/`, directory mode `0700`, socket node `0600`), and enforce same-UID `SO_PEERCRED` admission on both server and client (`transport_unauthorized_peer` on mismatch).

### Video Socket ABI

- **Path:** `android-auto-receiver/video.sock` (`include/aa/ipc/VideoChannel.hpp`, `src/ipc/video/VideoChannel.cpp`)
- **Direction:** Receiver binds/listens (`VideoServer` / `VideoProducer`); infotainment consumer connects (`connect_video_consumer` / `VideoConsumer`).
- **Codec authority:** `include/aa/ipc/VideoSocket.hpp`, `src/ipc/video/VideoCodec.cpp`.

#### Video Framing Constants

| Constant | Value | Meaning |
| --- | --- | --- |
| `kVideoProtocolVersion` | `1` | Base wire protocol version (data records also accept version `2` when carrying `VideoProfile` metadata). |
| `kVideoFrameMagic` | `0x41415631` | `"AAV1"` big-endian magic at offset 0 of every video fragment record. |
| `kVideoLimitsMagic` | `0x41414C31` | `"AAL1"` big-endian magic at offset 0 of the limits-exchange handshake record. |
| `kFrameHeaderBytes` | `56` | Fixed big-endian header length preceding fragment payload bytes. |
| `kLimitsRecordBytes` | `32` | Fixed big-endian limits-exchange record size. |
| `kLimitsRecordKind` | `1` | Limits-exchange record kind field (offset 8). |
| `kMinDatagramPayload` | `1024` | Minimum negotiable fragment payload size in bytes. |
| `kMaxDatagramPayload` | `16384` | Maximum negotiable fragment payload size in bytes (16 KiB). |
| `kMaxAccessUnitBytes` | `4194304` | Maximum reassembled access unit size in bytes (4 MiB). |
| `kSocketBudgetBytes` | `262144` | Default negotiated kernel socket buffer budget in bytes (256 KiB). |
| `kMinSocketBufferBytes` | `262144` | Lower clamp for profile-scaled `SO_SNDBUF`/`SO_RCVBUF` sizing (256 KiB). |
| `kMaxSocketBufferBytes` | `4194304` | Upper clamp for profile-scaled `SO_SNDBUF`/`SO_RCVBUF` sizing (4 MiB). |

#### Video Limits Record Layout

Sent by both sides immediately after `SO_PEERCRED` passes (32 bytes, big-endian). Effective limits are per-field `min(local, peer)`; handshake failure closes the connection. The server tracks the limits-exchange deadline (2 s) independently of non-blocking listener polling so a consumer preempted between `connect()` and sending its `AAL1` record is not closed prematurely.

| Field | Offset | Size | Description |
| --- | --- | --- | --- |
| `magic` | `0` | `4` | `0x41414C31` (`"AAL1"`). |
| `version` | `4` | `2` | Protocol version (`u16 = 1`). |
| `record_size` | `6` | `2` | Record size (`u16 = 32`). |
| `kind` | `8` | `4` | Limits-exchange record kind (`u32 = 1`). |
| `max_datagram_payload` | `12` | `4` | Fragment payload cap (`u32`, `1024..16384`). |
| `max_access_unit_bytes` | `16` | `4` | Reassembled AU cap (`u32`, `1..4194304`). |
| `socket_budget_bytes` | `20` | `4` | Kernel socket buffer budget (`u32`, `1..262144`). |
| `presentation_deadlines` | `24` | `4` | Server sends zero. Consumer sends zero (legacy) or `0x44504c31` (DPL1) to accept presentation deadlines. |
| `reserved_0` | `28` | `4` | Reserved (`u32 = 0`). |

Contract 1.18.0 adds optional presentation deadlines. A consumer opting in must decode each AU in order but withhold the picture if monotonic time at presentation handoff exceeds `timestamp_ns` plus the nonzero budget. A zero budget imposes no deadline. A deadline applies to the whole picture even when it spans fragments. The receiver derives it from the later of covered audio playout and the applied video hold plus 80 ms. Legacy consumers retain pre-decode expiry and keyframe recovery. For DPL1 only, the server confirms acceptance with a separate four-byte ASCII `DPL1` record after both limits records and before any fragments. Earlier receivers send their limits then close on the nonzero reserved word. On EOF during this handshake the reference display reconnects once with zero at offset 24. Other failures propagate. Legacy connections have no acknowledgement.

#### Video Fragment Header Layout

56-byte big-endian header preceding `payload_bytes` of encoded H.264/H.265/VP9/AV1 data. Slow consumers lose data at access-unit granularity with drop-to-IDR resync; end of stream is `shutdown(SHUT_WR)`, never a zero-length record.

On the packaged supervisor, a single consumer video connection remains open across wired worker retries and wired↔wireless transport handoffs for the life of a projection request; `frame` and `sequence` continue monotonically across producer changes and each new producer begins at an IDR. Displays should connect on `video.sock` after receiving a successful `StartProjection` reply (connections queued before the reply are closed without `AAL1` by the pre-start boundary drain). Consumers should treat `transport_closed` (EOF) on `video.sock` as the end of that projection stream — expected on `StopProjection`, `StateChanged(stopped)`, receiver exit/restart, a [controlled restart in managed mode](#controlled-restart-in-managed-mode) (reconnect at once), or replacement by a newer `video.sock` connection — and reconnect on `video.sock` (with a fresh `AAL1` limits exchange) after the next `StartProjection` reply or if the consumer deliberately replaces its own video socket under an active projection request. Handshake or shared-state preparation failures close the new socket before `AAL1` completion and emit `DiagnosticEvent("error", "video_consumer_setup_failed", consumer_id)`.

| Field | Offset | Size | Description |
| --- | --- | --- | --- |
| `magic` | `0` | `4` | `0x41415631` (`"AAV1"`). |
| `version` | `4` | `2` | `u16`: `1` without profile metadata, `2` with profile metadata. |
| `header_size` | `6` | `2` | Fixed header size (`u16 = 56`). |
| `idr` | `8` | `4` | Bit 0 indicates IDR. Bits 1–31 are zero except on a DPL1 consumer’s final fragment, where they carry the presentation budget in ns. |
| `frame` | `12` | `8` | `u64` access-unit id. |
| `index` | `20` | `4` | `u32` fragment index (`0..count-1`). |
| `count` | `24` | `4` | `u32` total fragments for this access unit. |
| `sequence` | `28` | `8` | `u64` monotonic per-fragment wire sequence. |
| `timestamp_ns` | `36` | `8` | `u64` common monotonic A/V clock. |
| `frame_bytes` | `44` | `4` | `u32` full access-unit byte length. |
| `payload_bytes` | `48` | `4` | `u32` fragment payload byte length. |
| `metadata` | `52` | `4` | `u32`: `0` for version `1`; `(resolution_index << 16) \| (fps << 8) \| codec` for version `2` (`resolution_index` 1-based into `kVideoResolutions` `1..9`, `fps` `30` or `60`, `codec` `3`=h264, `5`=vp9, `6`=av1, `7`=h265). |

### Input Socket ABI

- **Path:** `android-auto-receiver/input.sock` (`include/aa/ipc/InputSocket.hpp`, `include/aa/ipc/InputChannel.hpp`, `src/ipc/input/InputChannel.cpp`, `src/ipc/input/InputCodec.cpp`)
- **Direction:** Receiver binds/listens (`InputServer` / `InputEndpoint`); infotainment consumer connects nonblocking and sends (`InputSender`).

#### Input Framing Constants

| Constant | Value | Meaning |
| --- | --- | --- |
| `kInputRecordBytes` | `24` | Fixed big-endian input datagram size in bytes. |
| `kInputProtocolVersion` | `1` | Input wire protocol version. |
| `kInputRecordMagic` | `0x41414931` | `"AAI1"` big-endian magic at offset 0. |
| `kInputKindKey` | `1` | Keyboard / D-pad / steering-wheel Android keycode event. |
| `kInputKindTouch` | `2` | Absolute-viewport touch event. |
| `kInputKindBind` | `3` | Managed-mode first-record open-token bind (`1.21.0`, #441). |

#### Input Record Layout

24 bytes, big-endian. `InputSender` is strictly nonblocking so a congested receiver (`transport_queue_full`) never stalls the consumer's GUI thread; congestion is counted without tearing down the socket. In managed mode only, the first record on each `input.sock` connection must be `kInputKindBind` (`3`) carrying the current non-zero `screen.open_token` (`a` = high 32 bits, `b` = low 32 bits, `c` = `0`); standalone mode sends and expects only key/touch records.

| Field | Offset | Size | Description |
| --- | --- | --- | --- |
| `magic` | `0` | `4` | `0x41414931` (`"AAI1"`). |
| `version` | `4` | `2` | Input wire protocol version (`u16 = 1`). |
| `record_size` | `6` | `2` | Fixed record size (`u16 = 24`). |
| `kind` | `8` | `4` | `u32`: `1` key, `2` touch, `3` managed open-token bind. |
| `a` | `12` | `4` | `u32`: Android `keycode` for key; `x` in input-descriptor pixels for touch; `open_token >> 32` for bind. |
| `b` | `16` | `4` | `u32`: `pressed` (`0\|1`) for key; `y` in input-descriptor pixels for touch; `open_token & 0xFFFFFFFF` for bind. |
| `c` | `20` | `4` | `u32`: `0` for key and bind; `TouchAction` (`0`=down, `1`=move, `2`=up) for touch. |

### Display Geometry and Input Mapping

- **No geometry negotiation via `SetDisplayViewport`:** `SetDisplayViewport(width, height, dpi)` only validates (`width`, `height` in `1..8192`; `dpi` in `1..2000`) and stores the consumer-supplied viewport (`src/ipc/ControlService.cpp`). The receiver does **not** renegotiate video profiles or update input clamping from it. The packaged supervisor uses the size to order automatic video profiles and, since `1.8.0`, the `dpi` for `density=automatic` in the display description (Section 2). The advertised screen is otherwise set with `SetDisplayDescription`.
- **Stream profiles:** The receiver offers an ordered list of `VideoProfile` entries (`include/aa/config/VideoProfiles.hpp`, `docs/video-pipeline.md`), defaulting to `1280x720@30:h264, 800x480@30:h264` with `1280x720@30:h264` as the universal fallback unless `--exact-video-profiles` is requested. The packaged supervisor puts `1920x1080@60:h264` first for [automatic video](#automatic-video) on a display that reports support for its path. H.264 entries at 2560x1440 and above are dropped with a `video_profile_dropped` log line, because phones refuse them (#405); see `docs/video-pipeline.md`. Supported wire resolutions (`include/aa/protocol/Protocol.hpp`): five landscape sizes (`800x480`, `1280x720`, `1920x1080`, `2560x1440`, `3840x2160`) and four portrait sizes (`720x1280`, `1080x1920`, `1440x2560`, `2160x3840`); `480x800` is excluded.
- **Screen insets and scaling:** `aa::config::Screen` (`include/aa/config/Screen.hpp`, default `density = 160`) defines pixel margins and content insets in primary-profile pixels and scales them per axis (`scale_screen`) to every offered profile.
- **Touch limits and coordinate mapping:**
  - Since `1.29.0` service discovery declares one touchscreen beside the keycodes, with the width and height of the first offered profile (`src/app/WiredSession.cpp`). The phone picks a profile only after discovery and one display has one touchscreen, so the size does not follow a phone that picks a later profile. The phone reads touches in the pixels of the running stream, not of the declared touchscreen, so the receiver sends those, as below. Measured on an A26 (Android 16, Android Auto 18.2, USB, 2026-12-26) with the phone on the second profile: 1280x720 declared beside a 1920x1080 stream, and the reverse. Taps in stream pixels hit the corners in both, also beyond the declared size. Content margins changed nothing either.
  - `aa::input::InputService` (`src/input/InputService.cpp`) clamps incoming `TouchEvent` coordinates against a separate `aa::input::CapabilityDescriptor::touch_viewport()` defaulting to `1280x720` (`src/input/Capability.cpp`) — not `SetDisplayViewport` and not automatically the negotiated video stream dimensions.
  - **The receiver scales, once (`1.24.0`, #486).** The phone reads touch in the pixels of the picture it is sending, so `aa::app::WiredSession` multiplies each axis by `stream_extent / input_extent` and rounds down before it sends any down, move or up, on USB and Wi-Fi. A 1280x720 stream changes nothing. The centre maps to the centre, and the last input pixel stays inside the stream: `(1279, 719)` becomes `(1918, 1078)` at 1920x1080. At 1080p on an A26 (USB, 2026-12-23), a tap in stream pixels opened the icon it was aimed at, while the same tap in 1280x720 pixels did nothing.
  - The size is the one the phone selected for the stream that is running, never an earlier one. While no stream is running (before the phone starts one, and between a stop and the next start) the receiver refuses touches and sends nothing. It does not hold them back or replay them. If the phone changes size during a drag, the rest of the drag uses the new size.
  - Map a pointer inside the displayed pane to pane pixels. Do not add `(left, top)`: the phone reads touch relative to its content area, not the full frame. For example, the first pixel of the right third of a 1280×720 stream is touch `(0, 0)`. A live A26 test on 2026-12-07 ignored taps that included the margin offset. Translate pane pixels to the input viewport before sending a `TouchEvent` by multiplying each axis by `input_extent / stream_extent` and rounding down, where `stream_extent` is the full selected stream size, not the pane. The receiver then undoes exactly that factor, so the phone gets the pane pixel back to within one input pixel and never one past the pane edge. Content margins therefore need no term in the receiver. The reference display ignores new presses in the margins and clamps a drag at the pane edges.

---

## 4. Consumer-Helper Usage (`libaareceiver-consumer`)

Infotainment's C++ AA adapter should link `libaareceiver-consumer` (`include/aa/consumer/Decode.hpp`) to decode `aa::ipc::VideoAccessUnit` payloads received from `VideoConsumer`. The GPU zero-copy path (#85, route A) is specified in [docs/gpu-video.md](gpu-video.md). It ships in separate opt-in libraries (`aareceiver-consumer-gpu`, plus `aareceiver-consumer-gpu-v4l2` when built with `-DAA_ENABLE_GPU_V4L2=ON`) that the reference display uses. `libaareceiver-consumer` still outputs only the I420 `DecodedFrame` below.

1. **Build/integration path:** The Debian package (`android-auto-receiver`) installs runtime binaries and `libaareceiver-consumer.a`, but ships no public headers (under `include/aa/`), no contract doc, and no IPC archives (`VideoConsumer`, `InputSender`). Until a dedicated `-dev`/SDK package is published, the supported integration path for an independent C++ consumer is to build and link `libaareceiver-consumer` and the IPC libraries directly from a pinned `zucch1/android-auto-jetson` source checkout.
2. **Probe (optional, safe before open):** Call `DecodeHelper::probe_backends(codec)` to inspect runtime GStreamer element viability (`nvv4l2decoder` + `nvvidconv`, software decoders). Presence is measured at runtime, never assumed from JetPack.
3. **Open and profile selection (`src/display/DisplayController.cpp`):**
   - `DecodeHelper::open(DecodeConfig{caps, backend, on_frame, on_completion})` opens for fixed `DecodeConfig::caps`; an observed output dimension mismatch after `open()` is terminal (`channel_caps_unsupported`).
   - `DecodeBackend::automatic` selects NVIDIA (`nvv4l2decoder` + `nvvidconv`) when the complete output path is viable, otherwise falls back to software at `open()` time only. `DecodeBackend::nvidia` never silently downgrades; it fails typed (`channel_decode_unavailable`).
   - Open initially with the consumer's configured `caps` (used for profile-less v1 streams) and size the video socket receive buffer for those caps (`recommended_socket_buffer_bytes`).
   - The default execution is synchronous. Set `DecodeConfig::execution = DecodeExecution::worker` to opt into backend ownership by a dedicated thread. The reference display exposes the same choice as `--decode-worker`. The optional probe is independent of the cold-start deadline.
4. **Stream loop (one driving caller per session):**
   - Drive `VideoConsumer::receive()` until it returns `ReceiveStatus::complete` before reading `access_unit()` and submitting.
   - **Profile change / fallback reopen:** When a v2 access unit carries `unit.profile` differing from the active `caps`, require `unit.idr` (otherwise treat as `channel_caps_unsupported`), open a new `DecodeHelper` with `caps = *unit.profile`, close the old helper, update active caps, and resize the socket receive buffer before submitting `unit`.
   - Submit reassembled access units with `submit(au)`. `timestamp_ns` must be strictly increasing and session-unique (no reset on IDR recovery).
   - Drain decoded I420 frames with `pump(wait)`. `on_frame(const DecodedFrame&)` executes on the `pump()` caller's thread, never on a GStreamer streaming thread. Each `DecodedFrame` carries tightly packed I420 (`Y + U + V`) and the original `frame`, `sequence`, `timestamp_ns`, `width`, `height`, and `fps`.
5. **Error and resync handling — two independent loss paths:**
   - **`ipc_queue_full` from `submit()` (retryable backpressure):** the byte backlog rejected the AU and its timestamp was not consumed. Keep **exactly one** pending AU: copy it (`unit = video.access_unit()`) before any further `receive()`, do not read ahead, then drain via `pump()` and retry the *same* AU before reading or submitting any later unit (`src/display/DisplayController.cpp`: `pending_unit`, retried at the top of `pump()`; a repeat `ipc_queue_full` keeps it and returns to draining). Reading or submitting a later AU first would make the retained unit invalid — `timestamp_ns` must stay strictly increasing (item 4), so the later timestamp permanently poisons the retry. Drop the pending AU only when the retry fails with a non-retryable code.
   - **`ipc_consumer_rejected` from `submit()` or `pump()` (decoder loss):** non-terminal loss notice (5-second operational retention bound, capacity saturation, or accepted AUs stranded during `end_of_stream()` as `frames_lost_eos`). **Check `report().awaiting_idr` before triggering recovery:** `pump()` can report an older loss episode even after a recovery IDR has already been accepted (`awaiting_idr == false`) or during EOS drain. Only discard non-IDRs and call `RequestIdrRecovery` over D-Bus when `report().awaiting_idr` is `true`.
   - **Socket-side loss (before the decoder ever sees the AU):** `VideoConsumer` runs its own drop-to-IDR reassembly state and **suppresses** non-IDR units while it is waiting, so `receive()` returns `ReceiveStatus::waiting` and the units never reach `submit()`. Observe `video.waiting_idr()` alongside `report().awaiting_idr`: both conditions need the same recovery request. The socket state is `true` from connection open until the first IDR, so gate it with a startup grace — only treat it as loss after a unit was seen, after `rejected() > 0` or `suppressed() > 0`, or after ~1 s of projection (`kIdrStartupGrace`); otherwise a fresh stream fires a request before any video has flowed. Model on `DisplayController::observe_idr_recovery()`.
   - **Bounded, rate-limited requests:** drive both paths through one coordinator, not a raw `RequestIdrRecovery` per error. Requests are at most one per 250 ms (`kIdrRequestMinInterval`), the episode escalates after 1 s to a bounded number of nudges/transitions (`kIdrEscalationDelay`, `kIdrEscalationMaxNudges = 3`, 5 s transition cooldown; after a wireless video start the receiver, which picks the step for D-Bus requests too, does not transition for 1.5 s: `kIdrStartupEscalationDelay`), and I/O failures back off to a 2 s cap (`kIdrFailureBackoffCap`) while an idle link (`session_illegal_transition`) keeps the normal cadence. Keep the episode open and requesting while **either** decoder `report().awaiting_idr` **or** the startup-gated socket `waiting_idr()` is true; close it only when **both** are false (`DisplayController::observe_idr_recovery()`). Stopping when only one clears can strand a socket-only loss while the decoder is healthy.
   - `channel_decode_failed`, `channel_caps_unsupported`, `channel_decode_timeout` or `cancelled` from an active session: terminal for that `DecodeHelper` instance. Close it. On the next start, open a new session and request a fresh IDR.
6. **Worker deadlines and teardown:** Call `end_of_stream()`, drain via `pump()`, and `close()` (idempotent; destructor also closes). Both callbacks run on the pump caller. They may submit, signal EOS or close. A nested pump returns zero while the current completion and frame are being delivered. Another thread may call `close()` to cancel an active worker call. Join the driving caller before moving or destroying the helper.
   - Open has a 20-second deadline. Until first matched output, time spent opening and waiting for backend handoffs charges the cold budget, with a 500 ms minimum allowance per handoff. Time between handoffs is free. Missing or undecodable input with a responsive backend follows the existing retention, loss and IDR recovery rules. After first output, a stalled handoff returns `channel_decode_timeout` after 500 ms. A debugger or process pause can consume a budget while a call is outstanding.
   - The worker quarantines its backend until it returns. New opens report `channel_decode_quarantined` during the first second after stop and `restart_required` while the owner remains live beyond that deadline. Serialize replacement opens. The reference display closes faulted media and exits with status 1 only when a subsequent open returns `restart_required`. Quit preserves its exit status even after a slow close. A caller can block for up to 20 seconds on a cold open or handoff and up to another second for close. The warm handoff bound is 500 ms, plus up to one second for close. Each profile reopen has a new cold budget. A library process that runs driver static destructors while a detached vendor backend remains live has no target qualification.
   - `cancelled` and `channel_decode_timeout` from submit leave an in-flight AU's acceptance indeterminate. If the backend accepted it, close counts it once. Both errors stop the session, so the AU should never be retried there. A timed-out teardown can settle its final counters after close returns. Read the report again if the final tally is needed.
   - Worker mode refreshes held reports on submit, EOS and pump. Read `report()` again after close, which may race a driving call. In both modes a frame enters `frames_delivered` after its callback returns, and an exception propagates to the caller. Worker close also counts AUs stranded by a terminal decoder error. `DecodeReport::execution` and completion telemetry identify synchronous or worker execution.
   - A profile-change reopen returning `channel_decode_timeout` or `channel_decode_quarantined` surfaces that error, retains the old decoder and requests a fresh IDR using the existing recovery coordinator.


Reference consumers shipped in-tree (`aa-dummy-display` and `aa-wired-enrol`) are test and bring-up tools only; infotainment's UI is the production consumer.

`aa-dummy-display` polls the session bus for the receiver's unique owner every 250 ms. When that owner disappears or changes, the display shows `unavailable` and closes its video socket and decode session. When the receiver is available, the display registers and sets its viewport again, with at least one second between attempts that fail. With `--test-only-autostart` it then requests projection again. Otherwise it waits for F5.

---

## 5. Autostart Ownership

AA owns autostart of its own units. Infotainment starts independently and must never block boot or UI startup on any AA unit.

### Packaging and Policy Units

| Artifact | Scope | Purpose |
| --- | --- | --- |
| `packaging/systemd/aa-system-helper.service` | System (`root`, `multi-user.target`) | Runs `/usr/libexec/aa-system-helper` (`Requires=dbus.service`, `After=dbus.service`, `After=bluetooth.service`, `StateDirectory=aa-system-helper`, `LimitCORE=0`, `UnsetEnvironment=G_DBUS_DEBUG`). |
| `packaging/systemd/aa-receiver.service` | User (`default.target`) | Starts the reference receiver in pairing-only mode with the restart policy below. |
| `packaging/dbus/org.custom.AndroidAutoSystemHelper.conf` | System D-Bus | Reserves `org.custom.AndroidAutoSystemHelper` for `root` and denies method delivery by default until a per-UID fragment for `session.uid` is provisioned. |
| `packaging/ap.conf.example` | System (`/etc/android-auto-receiver/ap.conf`) | AP interface, regulatory country, jurisdiction confirmation, and projection port (`5277`) template. |
| `tools/usb-policy/70-android-auto-receiver.rules` | System udev | Scoped phone + AOA (`18d1:2d00`/`2d01`) ACL (`plugdev`, `0660`, `uaccess`) and `ID_MM_DEVICE_IGNORE=1` on any USB port (`#133`). |

### User vs System Boundaries and Packaged Defaults

- **System unit (`/usr/lib/systemd/system/aa-system-helper.service`):** Runs as `root` with `aa-system-helper.service`, the system D-Bus policy + per-UID delivery fragment, `/etc/android-auto-receiver/session.uid`, `/etc/android-auto-receiver/receiver.sha256`, `/etc/android-auto-receiver/ap.conf`, and `70-android-auto-receiver.rules`.
- **Packaged user unit (`/usr/lib/systemd/user/aa-receiver.service`):** Once enabled, it starts with the user manager (`WantedBy=default.target`, `LimitCORE=0`) and runs `/usr/bin/aa-wireless-receiver --store-dir %S/android-auto-receiver --pairing-only`. It uses the user session bus and the provisioned system helper. Its lifetime follows the user manager, including managers started by Xfce, by a non-graphical login such as SSH, or at boot for a user with linger enabled. It restarts on failure after two seconds (`Restart=on-failure`, `RestartSec=2`) with at most five starts per 60-second interval (`StartLimitIntervalSec=60`, `StartLimitBurst=5`). Invalid command-line arguments exit with status 2 and suppress restart (`RestartPreventExitStatus=2`).
- **Operator activation and provisioning:**
  - Operator activation is required for both services. The package ships no systemd presets or enablement symlinks for either unit. After provisioning and starting the system helper, enable and start the receiver with `systemctl --user enable --now aa-receiver.service` as the intended user. See `docs/debian-package.md` for migrating existing enablement links on upgrade.
  - The packaged `--pairing-only` default exposes the control and pairing API. The active registered consumer can enter projection-ready using `SetProjectionMode` and then request projection.
  - The operator provisions `/etc/android-auto-receiver/session.uid`, `/etc/android-auto-receiver/receiver.sha256` (computed from the installed wireless receiver binary after each install or upgrade), `/etc/android-auto-receiver/ap.conf`, the per-UID D-Bus fragment, and `HU_KEY_PATH` (an owner-only certificate/private-key PEM bundle, see `docs/tls-credentials.md`). Custom receiver units must preserve `LimitCORE=0`.
- **Infotainment scope:** Starts `infotainmentd`, `infotainment-ui`, and its display runtime (Weston or Qt Compositor) with no `Requires=`/`After=` dependency on AA.

---

## 6. Privileged System Helper Replacement API

If infotainment or a future platform service replaces `aa-system-helper`, it must implement the exact `org.custom.AndroidAutoSystemHelper1` wire contract (`docs/dbus/org.custom.AndroidAutoSystemHelper1.xml`, `include/aa/helper/BusService.hpp`, `include/aa/helper/SystemHelper.hpp`, `docs/system-helper.md`).

| Field | Value |
| --- | --- |
| Bus | System D-Bus (`unix:path=/run/dbus/system_bus_socket`, `SO_PEERCRED` UID `0`) |
| Service name | `org.custom.AndroidAutoSystemHelper` |
| Object path | `/org/custom/AndroidAutoSystemHelper` |
| Interface | `org.custom.AndroidAutoSystemHelper1` |
| Contract SemVer | `1.10.0` |
| Authority XML | `docs/dbus/org.custom.AndroidAutoSystemHelper1.xml` (reference metadata only; helper does not expose `Introspectable`) |

### Helper Methods

| Method | In | Out | Purpose |
| --- | --- | --- | --- |
| `PollBootstrapV1` | `tt` | `utssu` | Polls active RFCOMM bootstrap handoff handle, peer address/adapter, and `local_failure` (`0..14`). |
| `GetBaselineV1` | `` | `ut` | `1.8.0` authenticated, read-only Wi-Fi proof. Error, then 0 pending, 1 clean, 2 quarantine, 3 unavailable or 4 interface busy. Only (0, 1) is proof. |
| `GetBluetoothBaselineV1` | `` | `ut` | `1.9.0` / `1.10.0` (`#535`) authenticated, read-only Bluetooth proof. Error, then `0` pending, `1` clean (standalone/1.9.0), `2` unavailable, `3` refusing (1.10.0 managed: no connection held and refusing). Managed `1.31.0` accepts only `(0, 3)` as proof. |
| `PrepareAdoptPeerV1` | `ttss` | `ut` | `1.9.0` (`#269`): verify exact `Paired` and `Bonded` device under current BlueZ incarnation; returns single-use 60 s `adoption_token`. |
| `ProvisionalAdoptPeerV1` | `ttt` | `ut` | `1.9.0` (`#269`): durably record provisional adoption in `provisional-adoptions` without admitting to `managed-bonds` or clearing `revoked-bonds`. |
| `CommitAdoptPeerV1` | `tttt` | `ut` | `1.9.0` (`#269`): admit provisional bond to `managed-bonds` and clear revocation iff `stored_marker` matches `adoption_token`. |
| `AbortAdoptPeerV1` | `ttt` | `ut` | `1.9.0` (`#269`): cancel an open provisional adoption and roll back its `provisional-adoptions` entry; revocation history stays. |
| `AdoptCommittedV1` | `ss` | `ut` | `1.9.0` (`#269`): recover any intent entry for `(bond_address, adapter_identity)` and report whether the single commit point landed (`0` no, `1` yes). |
| `GetBootstrapWaitV1` | `tt` | `ut` | `1.5.0` (`#160`): read-only wait diagnostic (`0` none, `1` `no_bluetooth_link`). Grants nothing. |
| `AuthorizeBootstrapV1` | `tttuu` | `ut` | Authorizes or denies RFCOMM bootstrap (`allow`, `listener_ready`). |
| `GetAPCredentialsV1` | `ttt` | `utssssut` | Returns pinned AP activation snapshot (`ssid`, `password`, `bssid`, `receiver_ip`, `port`, `activation_generation`). |
| `RevokeAP1` | `t` | `ut` | Rotates shared AP credentials and evicts AP stations for a forgotten `phone_id`. |
| `PollPeerV1` | `` | `utss` | Returns one helper-observed public BR/EDR device (`handle`, `bond_address`, `adapter_identity`) chosen by the unnamed rule, for standalone use; otherwise rejects (`docs/system-helper.md`, "Peer selection", `#244`). |
| `PollNamedPeerV1` | `ss` | `utss` | `1.6.0` (`#244`): observes only the named phone; handle `0` and empty strings mean it is not admitted (`docs/system-helper.md`, "Peer selection"). |
| `BindPeerV1` | `ttt` | `ut` | Binds an observed peer handle to `(consumer_generation, request_source)` before confirmation. |
| `ReconnectPeerV1` | `t` | `ut` | Opens a 60 s reconnect window for an already-admitted, bonded peer handle. |
| `RevokePeerV1` | `ss` | `ut` | Demotes an exact `(bond_address, adapter_identity)` to `revoked-bonds` without removing the BlueZ pairing (`#136`). |
| `Issue` | `ttuu` | `ut` | Issues a single-use, 5 s random grant bound to `(receiver, generation, source, action, channel)`. |
| `Execute` | `uut` | `ut` | Executes strict typed action `1..12` (`acquire_ap`, `open_pairing`, `release_ap`, `ap_status`, `usb_status`, `modem_status`, `register_profile`, `unregister_profile`, reserved `9`, `close_pairing`, `profile_status`, `retire_bluetooth`). |
| `PairingBondConfirmedV1` | `tt` | `ut` | Read-only verification that numeric comparison was accepted and the exact bond exists. |
| `PairingBondAcknowledgedV1` | `tt` | `ut` | Marks the verified bond provisional after receiver-side checks pass (writes nothing durable). |
| `PairingBondCommittedV1` | `tt` | `ut` | Admits the provisional bond into `managed-bonds` after the receiver's durable trust write. |
| `ReconcileBondsV1` | `a(ss)` | `ut` | Reconciles helper bond state to the receiver's authoritative approved list (at most `256` entries). |
| `GetPairingComparisonV1` | `tt` | `utuss` | Retrieves one-time numeric comparison challenge (`challenge_id`, 6-digit `comparison`, `bond_address`, `adapter_identity`). |
| `RespondPairingComparisonV1` | `tttu` | `ut` | Submits explicit human accept/reject for the active comparison challenge. |
| `Invalidate` | `tt` | `ut` | Invalidates grants and leases for `(generation, source)` (`0, 0` clears all). |

### Replacement Requirements

Normative replacement rules live in `docs/system-helper.md` (Section "System bus API 1.10.0") and `src/helper/SystemHelper.cpp`. Any replacement must preserve:

- **Errors, states, and no `Introspectable`:** Wire error codes `0` (success), `1000` (unavailable), `1001` (rejected), `1002` (protocol mismatch). States: `0` (inactive), `1` (active), `2` (unavailable). Unknown interfaces, paths, members, or signatures fail closed. `docs/dbus/org.custom.AndroidAutoSystemHelper1.xml` is reference metadata only; the helper does not expose `org.freedesktop.DBus.Introspectable`.
- **Single receiver identity pinning:** Every call authenticates the daemon-stamped unique sender via `GetConnectionUnixUser`, `GetConnectionUnixProcessID`, `/proc/PID/status` UIDs, live starttime, and full SHA-256 of `/proc/PID/exe` against `/etc/android-auto-receiver/session.uid` and `/etc/android-auto-receiver/receiver.sha256`. One verified receiver owns helper authority at a time. A one-second liveness sweep clears a stale binding and its authority. While a binding is still in place, the only request that can transfer ownership is a newly verified receiver’s startup `Execute(ap_status, 0, 0)` probe. The helper asks `org.freedesktop.DBus.NameHasOwner` about the previous unique name and runs full `bus_lost()` cleanup before rebinding only if the daemon confirms the name is unowned. If the name still has an owner or the check fails, the probe returns retryable `helper_unavailable` (1000) and preserves the existing binding and authority. Unverified calls and other calls from a different receiver while bound return `helper_rejected` (1001). Denial logs use fixed reasons without identifiers. The receiver retries only 1000, within a bounded startup window and while its bus connection remains open.
- **Grant-consuming vs grant-zero actions:** Only privileged actions `1` (`acquire_ap`, channel `36`/`40`/`44`/`48` matching `ap.conf`) and `2` (`open_pairing`, channel `0`) require and consume a single-use `Issue` grant (consumed before revalidation and backend side effects). All non-privileged actions (`3` `release_ap`, `4..6` status, `7`/`8` profile register/unregister, `10` `close_pairing`, `11` `profile_status`, `12` `retire_bluetooth`) must pass `grant = 0` and fail closed if a nonzero grant is supplied (`src/helper/SystemHelper.cpp`). Action `9` is reserved and rejected. In managed mode, action `8` (`unregister_profile`) is rejected and action `12` (`retire_bluetooth`) closes any connection/window and enters the refusing state without calling `UnregisterProfile` (`#535`).
- **First-`ReconcileBondsV1` admission gate and packed result:** Until the first successful `ReconcileBondsV1` of a helper run, nothing is admitted, no enrolment opens, and no journal entry is released (`docs/system-helper.md`). Its `t` return value packs the unadmitted count in the low 32 bits and the open-window flag in bit 32.
- **Grant and bond invariants:** Max `16` pending grants, `4096` lifetime replay history, `5 s` grant TTL, non-DFS UNII-1 AP channels (`36`, `40`, `44`, `48`), durable `managed-bonds` / `pending-removals` / `revoked-bonds` under `/var/lib/aa-system-helper` (`0700`).
- **BlueZ restraint:** Never call `Connect`, `ConnectProfile`, `Disconnect`, `DisconnectProfile`, `CancelPairing`, or `RemoveDevice` (`#136`, `#160`).

---

## 7. Audio Streams and Focus Requests

- **Advertised production endpoints vs mixer capabilities:**
  - **Currently advertised endpoints (`tools/wired-receiver/main.cpp`, `tools/wireless-receiver/ServiceDescription.hpp`):** Both production receiver entry points advertise three playback endpoints — `media_audio` (`48000 Hz`, 16-bit, 2 ch), `guidance_audio` (`16000 Hz`, 16-bit, 1 ch), and `system_audio` (`16000 Hz`, 16-bit, 1 ch) — plus a separate `microphone` capture endpoint (`16000 Hz`, 16-bit, 1 ch). Neither entry point advertises a `speech_audio` playback endpoint.
  - **Internal mixer capabilities (`include/aa/audio/Audio.hpp`, `include/aa/audio/AudioMix.hpp`, `include/aa/audio/AudioRouter.hpp`):** The audio router can decode four AAP roles (`media`, `guidance`, `system`, `speech`; PCM or AAC-LC ADTS), duck and mix them internally (`media` `1.0` / `0.25` (-12 dB) ducked by `guidance`/`speech` within a `200 ms` window; `guidance` `1.0`; `system` `0.5` (-6 dB); `speech` `1.0`), and emit one mixed `48000 Hz`, 2-channel, 16-bit PCM stream.
- **Audio backend:** AA routes through GStreamer `pulsesink` (`pipewire-pulse`) to the current default PipeWire output. Native `pipewiresink` is refused on PipeWire 1.0.5 / Ubuntu noble (`#80`).
- **Playout buffer and added latency (`#182`, `#228`, `#433`):** Both receivers use the playout clock by default (`--audio-playout-ms`, default `60` ms fixed on `aa-wired-receiver`, default adaptive `120..180` ms on `aa-wireless-receiver` when omitted, or fixed `1..180` ms when explicitly given) with video held to match (`--video-delay-ms match`, following the audio playout offset, at most `700` ms on either). On wireless, both audio (`--audio-max-unacked`, default `4`) and video (`--video-max-unacked`, default `4`) advertise a 4-frame credit window; wired stays stop-and-wait (`1`) on both. This adds the playout offset (starting at `60` ms on wired and `120..180` ms on wireless) to audio, video, touch-to-photon, and IDR recovery latency while keeping A/V lip-sync unchanged. Neither receiver drops audio to correct the offset (wired `#228`, wireless `#230`): a burst after a stall deepens the buffer (on wired to about `360` ms for the phone's `341` ms capture buffer; on wireless to at most about `590` ms at `120` ms depth or `649` ms at `180` ms adaptive ceiling, the `4`-chunk credit window plus that buffer arriving at once after a Wi-Fi drought) and it drains by playing at most `0.5`% fast (`1`% while more than `100` ms over), back within `15` ms of the depth in about `45` s on wired and about a minute after the deepest wireless burst; a sink stall moves everything after it later by the stall (one `audio_playout_retime`; a sink that stood still keeps playing contiguously from where it stopped) and drains the same way; a stopped stream plays out what was accepted. Known limits (`#232`): a sink stall that recovers can still lose up to ~`50` ms inside the sink (the write in progress, which no counter shows), and A/V stays within its gates only for stalls up to the `700` ms hold cap less the normal depth (~`640` ms on wired, ~`580` ms at `120` ms wireless depth down to ~`520` ms at `180` ms adaptive ceiling); beyond that video leads audio by the rest until the buffer drains back under the cap. Audio that would play more than `2` s after its content time is cut (`audio_playout_overflow`), however it got there, a shutdown plays out for at most `2` s including the sink's end of stream (the rest is reported, `audio_stop_discarded`), and a sink that fails its write (`2` s) drops and reopens (`audio_stall_bypass`, `#60`). Wireless no longer uses the bounded drift trim, pad and shed of `#182` (`#230`). Passing `--audio-playout-ms 0` restores the legacy arrival-time model (where `--audio-catch-up-watermark-ms` is available).
- **Focus requests:** Inside the AAP protocol (`include/aa/protocol/Messages.hpp`), the phone sends `AudioFocusRequest` (`ControlMessageId::audio_focus_request = 18`: `gain`, `gain_transient`, `gain_transient_may_duck`, `release`) and AA replies with `AudioFocusNotification` (`ControlMessageId::audio_focus_notification = 19`). Currently `src/app/WiredSession.cpp` answers focus requests locally (`release -> loss`, otherwise `gain`), and `AudioRouter::set_muted()` provides global mute. The receiver does not forward general audio focus over D-Bus. [Navigation focus](#navigation-focus) uses separate messages.
- **Infotainment arbitration and `StopProjection`:**
  - Infotainment owns system-wide audio focus, volume, and output routing, and arbitrates AA audio at the PipeWire/WirePlumber layer (mute, duck, cork, or route AA's `pulsesink` stream).
  - Contract `1.3.0` stops the projection session on either transport, including standalone wired projection with the control bus enabled. The control reply accepts the stop request. Session teardown closes media asynchronously. Standalone wired with the control bus ends the session but keeps running: the bus name and the registration stay, `ListPhones` and `ForgetPhone` keep working, and the next `StartProjection` opens a new session with the attached phone. `UnregisterConsumer` or loss of the consumer's name after a `StartProjection` ends the session the same way; a consumer that never called `StartProjection` keeps the pre-`1.3.0` behaviour of projecting while the phone is attached. The packaged supervisor also stays available for another start. Use infotainment's PipeWire mute or routing policy for immediate focus changes.

### Experimental managed audio replay (#235, #269)

Only the uninstalled host fixture in `tests/managed_audio/main.cpp` implements this
experiment. The production gate in [resource handoff §7](resource-handoff.md#7-migration-in-small-prs-p)
still requires rows 8 and 10 (rows 2–7 and 9 have landed). The packaged receivers,
their local focus policy, mixed Pulse output, frozen base capability map and
production receiver `1.32.0` XML remain unchanged by this fixture.
The replay target has no audio router or output backend. It never falls back
to Pulse, including on denial, socket failure or registration loss.

With the usual host dependencies, staged GoogleTest archive and Python GI
bindings for Gio, run the following on a laptop.

```sh
cmake --preset host-dev -DAA_TEST_MANAGED_AUDIO=ON
cmake --build --preset host-dev --target aa-managed-audio-replay
ctest --preset host-dev -R '^managed_audio_'
```

For another test grantor, run `aa-managed-audio-replay wired` or
`aa-managed-audio-replay wireless` on a private session bus. Address the unique
name printed on stdout at the receiver path and interface. The fixture claims
no production name. Its introspection describes only this provisional subset.

1. Read `GetExtendedCapabilities` for `resources.mode=managed`, decimal
   `resources.incarnation`, `resources.audio=true`, `audio.experimental.pcm=1`
   `audio.experimental.retirement=1` and `audio.experimental.timeline=2`.
   Register once with `RegisterConsumer(s)` using the caller's unique bus name.
   The same-UID owner alone can use subsequent calls. Keep that connection
   alive independently of the UI. Unregister or disconnect closes the streams,
   retires the session and raises a fresh barrier.
2. Read `GetResources() → a{ss}` for `barrier`, `session`, `audio.state`,
   `audio.want_id`, `audio.grant` and `audio.reason`. Call
   `ResumeGrants(incarnation, barrier)` with the raised generation and read again.
   This starts the simulated link. Retrying the current generation succeeds
   without changing the session, want or grant. Older generations fail.
   `ReleaseAll(incarnation) → barrier` fences
   audio and returns the same generation until resumed.
3. Use `GrantResource(incarnation, "audio", want_id, replaces, terms) → grant`.
   Numbers are unsigned 64-bit. Match both current numbers, using zero for
   absent values. `RefuseResource(incarnation, "audio", want_id, reason)` consumes
   a nonzero want with a §2.6 refusal reason. Only an unopened grant can be
   replaced directly. For an open endpoint, explicitly revoke and prove
   retirement before requesting a fresh grant. `RevokeResource(incarnation,
   "audio", grant)` fences delivery and pending focus replies, sends unsolicited
   loss on the simulated link, stops the audio channels and keeps AAP up.
4. `OpenAudio(incarnation, grant, session, version, max_bytes) → (h,u,u)` accepts
   version 1 or 2 and a payload limit of at least 64 bytes (both uint32). The reply
   carries one connected nonblocking AF_UNIX SOCK_SEQPACKET fd by SCM_RIGHTS,
   version and accepted bytes (rounded down to four, capped at 8192). One open
   per grant. Only the controller may transfer this endpoint privately to the mixer.
   Never transfer an old endpoint into the next grant.
5. Subscribe before driving focus. The unicast `AudioFocusRequested(tttttus)`
   carries incarnation, registration, session, grant, request ID, AAP request
   type and stream `unknown`. Answer the latest request once with
   `ReplyAudioFocus(tttttu)` using the same five IDs and an AAP focus state
   (1–7). A new request supersedes the previous one. Navigation focus stays
   independent.

Version 1 has a 48-byte little-endian header. The fields in order are
four uint8 values (version, kind, role, timestamp valid), three uint32 values
(rate in Hz, channels, frame count), then four uint64 values (epoch, delivery ID,
first frame, source microseconds). Kind 1 starts an epoch at its first delivery,
2 carries interleaved S16LE, 3 marks a backwards timestamp before a fresh
epoch, and 4 ends the stream. Only PCM has a nonzero count and payload.
Ranges are half-open and start at zero per epoch. Blocks of a delivery share
its ID and original phone time. Zero time is unknown. Compare the next valid
time with the last valid time for that role across any unknowns. A discontinuity
closes the previous epoch. END is only due for a START accepted by the kernel.
It repeats the last accepted delivery and time at the next sent frame index,
excluding any cancelled suffix. Role 1 is 48 kHz stereo media,
2 and 3 are 16 kHz mono guidance and system. No speech, calls or capture.

#### Speaker timeline (experimental version 2)

The same grant and socket carry the timeline. Version 2 keeps the first
48 bytes with version set to 2, then appends six little-endian uint64
values before the payload. These are the content epoch, segment start in
phone µs, segment origin in content ns, slope in parts per million, block
start in content ns and block duration in ns. The payload limit excludes
the header. For PCM, divide the duration by the frame count for the
average sample period. Split blocks use differences of rounded endpoints.
Zero content epoch means unknown, even with a valid phone timestamp.
The duration then uses the nominal sample rate. Stream epochs and
delivery accounting remain independent of calibration.

Use the existing `TestStep(utut)` to script the fake clock. The final
argument advances manual time by up to one second in ns. Time starts at
zero on each grant and only advances on steps. The existing credit stall
and retirement deadlines still run on the host monotonic clock.

| Role | Second and third arguments |
|---|---|
| 4 | Video phone µs and zero. Send a synthetic IDR through channel 99. |
| 5 | Calibration phone µs and slope (900000–1100000, nominal 1000000). |
| 6 | Two zeros. Advance without a frame. |
| 7 | Lighting cue in content ns and zero. Zero cue follows the latest video frame. |

One clock covers all four channels. The first anchor maps to content ns 1.
Each later segment starts at the previous mapping's value for its phone
time. Within a segment add `(phone_us - segment_us) × slope / 1000` ns.
Calibrate between deliveries, in increasing phone order, without revising
published PCM. The fixture keeps 32 segments for lagging channels. Times
outside that history, zero, phone times above 10¹³ µs and a delivery
straddling a preannounced rate change are unknown. A backwards timestamp
within any channel clears all segments and route state and increments
the content epoch. Re-anchor before using the new timeline.

Alongside the six-word credit reports below, send separate 13-word
little-endian uint64 packets on the return path. In order these carry

1. kind (1 schedule, 2 observation, 3 discontinuity), route (1 or 2),
   output generation, content epoch,
2. sample time and exclusive expiry on the manual clock,
3. content start and end in ns, cumulative output frame start and end,
4. output start and end in manual ns before device delay, then device delay in ns.

Begin with a discontinuity selecting the speaker route. Increase the
generation on switch, suspend (route zero), restart or output discontinuity.
Zero the last nine words on this record. This clears both routes and
requires fresh reports. Old generations and old content epochs are ignored.
A route may run at a different rate from its peer. Each snapshot covers
one half-open interval after mixing and resampling, with increasing
cumulative end positions tracked separately for schedules and observations.
Report new ranges at slope changes. Set each schedule expiry from the
consumer's own reporting cadence. Refresh an earlier queued range with
a newer sample matching its content and output frame endpoints. This
updates that interval in place without rolling back the cumulative end.
Each range expires independently. Observation validity is at most 100 ms. The fixture bounds each interval
and device delay to two seconds. Observations must already have reached
the speaker at sample time. They cannot move a video deadline or return credit.

`GetGrant` exposes `clock.epoch`, `route`, `route.generation`,
`route.N.scheduled` and `route.N.observed` (output frame ends).
The simulated display carries `video.epoch`, `video.phone_us` (segment start),
`video.origin_ns`, `video.ppm` and `video.content_ns`. Interpolate only
within a fresh covering range on the selected route, adding device delay.
Keep at most 64 schedule ranges per route. Gaps, expiry, EOF and revocation
yield `unknown` for timing decisions. A credit older than `stall_ms` reports
pressure only. Its age neither clears a schedule nor blocks a fresh report. `lighting.due_ns` gives
the absolute speaker deadline. `video.hold_ns` gives the remaining wait
for the latest frame. The simulated display records `video.paints` and
`video.last_paint_ns`. It caps the wait at 700 ms from frame arrival and
increments `video.failures` once per frame requiring more, even if the
schedule subsequently recovers. If a frame is still waiting past the cap
with missing or expired timing, count the failure once and retire the
frame without painting it. A later schedule cannot revive it.

#### Capacity and credit

The controller supplies exactly four positive decimal uint32 values in
`terms` (`a{ss}`). Unknown, missing or duplicate terms fail the grant.

| Term | Fixture meaning |
|---|---|
| `max_frames` | Maximum frames per AAP delivery, up to 2048. Independent of socket block size. |
| `capacity_bytes` | Decoded PCM budget. Must cover `max_frames × (4 + 2 + 2) × window`. |
| `stall_ms` | Age of an outstanding delivery at which to report a stall. Never authorizes loss. |
| `retire_ms` | Monotonic time from first revoke to missing-proof state. Retries never extend it. |

Before AAP READY, reserve one full window for each role (wired 1, wireless
4). Each slot holds one delivery through PCM handling, block splitting,
socket, consumer and output. A send advances only `sent`. Only presentation
through the last frame of that delivery can return its slot via an AAP ACK.
The fixture reserves metadata for a possible timestamp reset on every credit
and stops replenishing before exceeding 64 epochs per grant. Socket buffers,
framing and script transport scratch are separate from the PCM budget. No
live grant permits expiry, catch-up discard or cancellation. On stall drain
the consumer and pump. On EOF admission stays fenced until explicit revoke
or session end. Oversize input stops credit with `ProtocolFault`. The rejected
range is outside submitted PCM and recorded whole in `fault.role`,
`fault.epoch`, `fault.delivery`, `fault.first` and `fault.frames`.

#### Reports and retirement

Send cumulative reports on the same socket, one packet of six little-endian
uint64 values in order — epoch, accepted, presented, dropped, gap first,
gap end. Accepted counts the contiguous prefix received by the consumer,
presented counts the prefix rendered (including zero gain), dropped counts
an explicitly cancelled output suffix. Counts never decrease. Accepted cannot
exceed sent. Both gap values are zero until a drop. Only after revoke or
session end can output cancellation extend the single half-open gap
`[presented, presented + dropped)` within accepted frames. A bad report
stops credit. Timestamp jumps count only as suspected gaps.

Read until EOF on revoke. END is best effort under pressure. The receiver
shuts down its write direction and retains the return path for final reports.
After sending those reports, the registered controller calls
`ConfirmAudioRetired(incarnation, grant, session, "drained" | "cancelled")`.
Confirmation consumes queued reports through EAGAIN or EOF before checking
proof and freezing the summary. A drain attempt that exceeds `retire_ms`
returns `Busy` and leaves the hold fenced for retry without extending the
original revoke deadline. Drained requires every sent frame presented. Cancellation proves quiescence
only. It cannot convert a lost report into a known discard. The receiver also
requires successful focus loss, channel stops and stream closure. Until both
sides prove retirement, the hold blocks grants. It is `revoking` while waiting
and `unproven` on deadline, proof loss or failed AA cleanup. Late matching
confirmation is allowed. Losing the registration with an unresolved hold
leaves this fixture blocked. Cross-registration baseline recovery is deferred.

`GetGrant(incarnation, "audio", grant) → a{ss}` keeps the current or closing
hold and last 64 released summaries for the registration, including after EOF.
Read `submitted`, `sent`, `accepted`, `presented`, `dropped` in frames, also
under `epoch.<id>.` with role and suspected gap count. At retirement each
epoch and the total reconcile `submitted = presented + discarded + unknown`.
Nonempty half-open ranges use `first-end` with causes `output_cancel`,
`unreported` (unknown, including process loss) and `aa_cancel` (unsent).
`cancelled` counts AA cancellations only. `unsent_records` includes control
records. `pressure`, `outstanding`, `acks`, `reserved_bytes`, `queued_bytes`
and `peak_bytes` expose backpressure and memory bounds.

#### Replay controls

The fake phone accepts `TestStep(utut)` with role, source microseconds, frames
(zero stops a drained role) and dispatch gap in nanoseconds. It generates
byte i as (i + role + source microseconds) modulo 256. A busy step admits
nothing. `TestPump() → b` processes reports and pending writes and indicates
media credit availability. `TestBeginDecode(utut)` pauses PCM processing
before sending, `TestFocus(u)` injects a phone request and `TestFailNextSend()`
injects a scripted transport failure. The wireless test replays all 42,667
dispatches from `tests/fixtures/audio/r1.txt` on a manual clock. The recording
contains timing only. The wired test uses a short prefix. A separate mixer
process exercises death and restart. Simulated presentation tests bookkeeping
only.

The timeline tests replay r1, r4 and r6 plus steady 2048-frame deliveries.
The fake consumer uses a fixed 120 ms initial depth and 5 ms device
delay. It refreshes queued ranges every two output periods with one
additional period of validity. Each injected video probe must paint
at the scheduled speaker time on the manual clock. The tests report
maximum absolute paint error and keep credit wait separate from output
depth. The four-credit window can queue arrivals before admission and
mask droughts, so these runs cannot qualify buffering or audio latency.
Infotainment owns consumer buffering policy and must validate it with
the real mixer. Standalone buffering is unchanged.
Real audiod, physical latency, lighting and paint alignment, output loss
and the choice of transport still require qualification. A loopback
bench on this prototype chooses the transport
([resource handoff §4.3](resource-handoff.md#43-audio)).

---

## 8. HFP Precondition

- Infotainment owns the Bluetooth HFP Hands-Free link (`0000111e`, WirePlumber on RFCOMM channel 7).
- A bonded phone initiates the wireless AA RFCOMM bootstrap (`4de17a00-52cb-11e6-bdf4-0800200c9a66`) only over an existing Bluetooth link (`docs/wireless-handoff.md`, `#160`).
- AA never pages, connects, or disconnects HFP. During a reconnect window, AA waits for the phone to dial.
- If the attempt deadline expires with no live bootstrap, `aa-wireless-receiver` emits the structured receiver log event `wireless_admission_expired` (`tools/wireless-receiver/Runtime.hpp`, `tools/wireless-receiver/AdmissionEvents.hpp`) — not a D-Bus signal — with one of three phases:
  - `phase: ap_activation`, `reason: attempt_deadline` (still waiting for AP activation).
  - `phase: bluetooth_link`, `reason: no_bluetooth_link`, `detail: "waiting for HFP (owned by infotainment)"` (when `GetBootstrapWaitV1` reports `Device1.Connected` false for the admitted phone).
  - `phase: phone_handoff`, `reason: attempt_deadline` (fallback phase when the link is connected, the helper is `1.4`, or the wait query timed out). Note that `Device1.Connected` being true by itself does **not** prove HFP is active.
- Forgetting a phone in AA (`ForgetPhone`) revokes AA trust and, on the wireless path, moves the bond to `revoked-bonds`, but leaves the BlueZ pairing intact (`#136`). To re-enrol a forgotten phone in AA, the user unpairs it in infotainment's Bluetooth settings first, then enrols it again. (The wired control service has no helper backend, so it only revokes AA trust locally.)

---

## 9. Privacy Rules

The following data must **never** be logged, exported in diagnostics/evidence, broadcast over D-Bus signals (`DiagnosticEvent`), or committed to git (`tools/qualification/check_privacy.py`, `docs/tls-credentials.md`, `docs/system-helper.md`):

- **Credentials and keys:** Head-unit TLS private keys and certificates (`headunit.key`, `headunit.crt`, PEM blocks), auth tokens, and bearer credentials.
- **Wi-Fi AP secrets:** AP SSID, WPA2 PSK, BSSID, and `/var/lib/aa-system-helper/ap.credentials` contents. AP credentials are confined strictly to the authenticated helper/receiver handoff (`GetAPCredentialsV1`) and the wireless bootstrap; keep them out of consumer telemetry and evidence. The helper holds PSKs in `explicit_bzero`-wiped fixed buffers (`nm::Psk`), enforces `LimitCORE=0`, and strips `G_DBUS_DEBUG`.
- **Bluetooth secrets and addresses:** Link keys, raw Bluetooth MAC addresses, and raw adapter addresses in logs, telemetry, or broadcast events. Raw comparison identity fields (`address`, `adapter`, and the 6-digit `comparison` from `GetPairingComparison`) are for the active registered consumer only during explicit enrolment and must be kept out of consumer logs, telemetry, and evidence exports.
- **Trust stores:** Contents of `approved-phones.json`, `managed-bonds`, `pending-removals`, and `revoked-bonds`.
- **Phone and location identifiers:** USB serial numbers, AOA strings, plaintext USB port strings (`tools/wired-receiver/main.cpp` redacts USB ports via `aa::diagnostics::redact_identifier` in startup and refusal logs), IMEI, IMSI, Android ID, MEID, UDID, and raw GNSS/location coordinates.
- **Raw captures:** Packet or media dumps (`.pcap`, `.pcapng`, `.h264`, `.aac`, `.pcm`, `usbmon`, `snoop`).

**Enforcement scope:** `tools/qualification/check_privacy.py` is a conservative export-time check that requires explicit manual review (`known export checks only; manual review required`), not a universal secret detector or runtime anonymizer.

Permitted telemetry: opaque per-process pseudonyms (`label` from `GetPairingCandidate` and `ListPhones`, `aa::diagnostics::redact_identifier` values), numeric `request_id`/`subject_id`, and consumer-only (never broadcast) responses to `GetPairingComparison`, `GetPairingCandidate`, `ListPhones`, and `GetPairingOutcome`. Qualification exports must strip or redact `phone_id` (for example `"[REDACTED]"` or an `id-<16 hex>` pseudonym) rather than copying raw decimal `phone_id` values from `ListPhones`; `tools/qualification/check_privacy.py` conservatively rejects unredacted `phone_id` values with `PRIVACY_SENSITIVE_VALUE`.

---

## 10. Infotainment Handoff Checklist

Exact amendments required in `zucch1/infotainment` when integrating Android Auto (none are implemented by this repository).

Split the work by process (`zucch1/infotainment#92`):

- **`infotainmentd`** is the only registered consumer, starting with the first standalone increment. It owns the receiver's bus name watch, `RegisterConsumer` and every D-Bus call in this section, including pairing, settings and session control. The receiver ends the projection when the registered consumer's bus connection goes away (`src/ipc/ControlService.cpp`), so registering from the UI would end the phone session on every UI crash.
- **`infotainment-ui`** connects only to the receiver's `video.sock` and `input.sock`. Everything else it needs goes to `infotainmentd` behind `AppState`.

Items marked **Standalone** or **Managed** apply to that `resources.mode` only. Managed is for host and test installations until row 10 enables it in production. Unmarked items apply to both.

- [ ] Read the installation mode before running competing hardware owners. Before provisioning, missing configuration means standalone. Once `/etc/android-auto-receiver/mode.py` is provisioned, a missing `mode.conf` blocks startup. Keep the AA agent and uplink out of conflict, fence during `switching`, and never infer cleanup from a stopped service. Treat unavailable or invalid mode data as blocked. Managed projection remains unavailable.
### Settings

- [ ] Add an Android Auto settings page behind `AppState` (QML declarative only), with `infotainmentd` making the receiver calls: show AA availability/degraded state when `org.custom.AndroidAutoReceiver` is absent (read `projection.mode.current` when advertised).
- [ ] **Standalone** enrolment: drive it separately for wireless (the precondition of the wireless enrolment sequence, step 1, established *first*, then `RequestAddPhone` -> `ConfirmPhonePairing` to open window / `PairingOpened` -> poll `GetPairingComparison` -> human modal -> `RespondPairingComparison(request_id, challenge_id, accept)` -> observe `PairingCompleted` / `GetPairingOutcome` for `"approved"`, `"approved_commit_failed"` (kept), `"not_durable"`, `"retracted"`, or `"retraction_failed"`) and wired (refused candidate under `--wired-enrolment` -> `RequestAddPhone` -> `GetPairingCandidate` -> human modal -> subscribe to `PairingCompleted` -> `ConfirmPhonePairing` / `CancelPhonePairing` -> take final result from the confirm reply or `PairingCompleted` (`Error.ApprovalPending` is not a result, keep waiting) -> restart receiver; after a durable confirm go straight to receiver restart, never a post-confirm `CancelPhonePairing`).
- [ ] **Managed** (host/test only) enrolment: infotainment's own Bluetooth agent pairs the phone and shows the number check; the receiver's pairing window is not used. After a separate user approval, call `AdoptBondedPhone(address, adapter)` under a live `bluetooth` grant, and use `LookupPhone` to find an already approved phone. See [managed Bluetooth](#managed-bluetooth). A never-approved USB phone has no path to the infotainment prompt in managed mode yet (`#455`).
- [ ] Approved-phone list / forget UI (unblocked in `1.2.0`): feature-detect `phones.list` in `GetCapabilities` (or `ContractSemVer >= 1.2.0`), call `ListPhones()` to render approved phones (`phone_id`, redacted `label`, `transport`, `strength`), and drive `ForgetPhone(phone_id)` from the list. Still do **not** read `approved-phones.json` directly. When `ForgetPhone` is wired: handle partial outcomes (local revocation can land while helper AP/bond legs remain pending and return `"revocation pending"` or another error), never announce a completed forget from the call's return alone, and wait for `phone_revocation_external_complete` — the receiver's refresh loop finishes pending AP revocations and bond reconciliation settles the bond leg automatically (`#371`). The AP/BlueZ legs exist only on the wireless receiver.
- [ ] Keep Bluetooth/HFP pairing and unpairing under infotainment Settings so the owner can connect HFP (`#160`) and unpair a forgotten phone before re-enrolment (`#136`).
- [ ] Feature-detect receiver contract `1.1.0` (`GetPairingCandidate`, `Error.NotDurable`) and `1.2.0` (`phones.list` / `ListPhones`, `pairing.outcomes` / `GetPairingOutcome` / `PairingCompleted`) via `ContractSemVer` / `GetCapabilities`, and handle `Error.NotDurable` by never reporting an unconfirmed wired approval as succeeded.

- [ ] Feature-detect `display.live_margins`, send the final pane size on resize release, and read the outcome and geometry before updating touch mapping. Offer an explicit restart for the saved setting if the phone does not acknowledge it.
- [ ] Feature-detect `projection.mode` and `transport.control` in `GetCapabilities`. Offer pairing-only / projection-ready (**Standalone** only; managed refuses `projection_ready`) and separate wired and wireless switches, initialize them from the runtime capability values, and re-read the values after changes or receiver restart. Keep the controls available to the active registered consumer.

- [ ] Feature-detect `display.description` with `GetExtendedCapabilities` (when `contract.semver` is `1.8.0` or later; `GetCapabilities` never carries it). Read `GetDisplayDescription` to show the operator default, the saved value and the plan for each field, and send `SetDisplayDescription` only on user action. Send the panel's real density, the density bucket or `automatic`, and content or stable insets for bezels or overlaid controls. Offer stream margins and non-square pixels only when `display.description.experimental_geometry` is `true`, and crop them as in the content margins item. Tell the user that changes apply at the next phone session.
- [ ] Feature-detect `display.day_night` with `GetExtendedCapabilities` (when `contract.semver` is `1.9.0` or later). Drive `SetDayNight("day"|"night")` from the head unit's own day/night policy (time of day, light sensor or vehicle lights, #86 phase 5, #269) or a user override, and show `GetDayNight` in Settings. It applies live; do not stop or restart projection for it. Never send a theme any other way.
- [ ] Feature-detect `settings.apply_now` with `GetExtendedCapabilities` (`contract.semver` `1.10.0` or later). Offer one "Apply now" action after the user saves video or display settings, labelled with the cost from `apply_class`: `live` applies without interruption, `live_gap` (video path) briefly blanks the picture, `reconnect` restarts the phone session for about 4 s. Subscribe to `DiagnosticEvent` first, then call `ApplySettingsNow` once for all saved changes. On `applying` with `path` `switching` in `GetApplyStatus`, reopen the decoder at the next keyframe with the plan from `GetVideoSettings`, call `RequestIdrRecovery` and report the route with `ReportVideoPath`. Show the result from `settings_applied` / `settings_apply_partial` / `settings_apply_failed` or `GetApplyStatus`, including `partial` and `next_projection` for a path that waits for the next start.
- [ ] Feature-detect `settings.runtime` with `GetExtendedCapabilities` (`contract.semver` `1.11.0` or later). Show `GetRuntimeSettings` in an advanced or service settings page, built from each row's `type`, `choices`, `min` and `max`, with `default` and `source`. Send `SetRuntimeSetting` only on user action, offer `ResetRuntimeSetting` per row, and label each change with `takes_effect`: `live` applies at once; for `next_session` or `next_projection`, offer the same "Apply now" action (a `reconnect` restart). Never expect audio settings here.
- [ ] Offer `driving_limits` (`contract.semver` `1.29.0` or later) as a user setting, off by default: ["Limit Android Auto while driving"](#driving-limits). Never turn it on without the user. Keep sending `speed_mm_s`: the receiver drops it while the setting is off.
- [ ] Feature-detect `video.settings`. Read `ListVideoOptions` and `GetVideoSettings`. Show the saved choice, the effective value, the timing and the recommendation reason. Send choices only on user action. The registered display applies the planned path at the next start and reports its actual path or failure. Keep video on the Unix socket.
- [ ] Feature-detect `video.support` with `GetExtendedCapabilities` (`contract.semver` `1.25.0` or later). After each registration, and before `StartProjection`, call `ReportVideoSupport` with the result of the zero-copy probe for 1080p60, 720p30 and 480p30 H.264. Send the pane size with `SetDisplayViewport`. Implement the [automatic video](#automatic-video) fallback, and show `automatic.cause` in Settings. Until this is done `automatic` stays on software.
- [ ] If the display uses `nvdec_cpu`, feature-detect `video.support.nvdec_cpu` (`contract.semver` `1.26.0` or later) and report that path as well, only when it was measured to keep up at 1080p60. Implement the failure steps in [1080p60 with `nvdec_cpu`](#1080p60-with-nvdec_cpu): never open software on the 1080p60 stream.

### App-Host

- [ ] In `infotainmentd`, register as the exclusive session consumer (`RegisterConsumer`), send `SetDisplayViewport(width, height, dpi)` with the pane size the UI reports, and make every other receiver call.
- [ ] In `infotainment-ui`, implement a C++ video and input adapter behind `AppState` (built against a pinned `zucch1/android-auto-jetson` source checkout until an SDK package exists) that makes no receiver D-Bus calls. It connects to `video.sock` (`aa::ipc::connect_video_consumer`), decodes frames via `aa::consumer::DecodeHelper` (including v2 profile-change reopen at IDR and rate-limited recovery triggered by either `report().awaiting_idr` or the socket's startup-gated `waiting_idr()`, ~1 s grace, closed only when both clear, retaining one queue-full AU for retry), renders I420 frames into the app-host surface, and maps pointer coordinates through the letterboxed video rect into the input descriptor's coordinate space over `input.sock` (`aa::ipc::InputSender`). Recovery requests go to `infotainmentd`, which calls `RequestIdrRecovery`.
- [ ] Support the selected display runtime (`zucch1/infotainment#9`: Weston `ivi-shell` client surface or Qt Wayland Compositor / embedded QML texture under `eglfs`) without placing D-Bus or socket I/O in QML.
- [ ] **Standalone** start: when `projection.mode.current` is advertised and still `pairing_only` (a freshly started packaged supervisor), call `SetProjectionMode("projection_ready")` first. Direct receivers omit that key. Then call `StartProjection` once. See [§2](#2-session-d-bus-control-contract).
- [ ] **Managed** (host/test only) start: `StartProjection` fails with `Error.IllegalTransition`. Wait for proven baselines, lower the startup barrier with `ResumeGrants` (grants are refused while it is raised), grant the needed resources, then call `StartSession(incarnation, transport, phone_id)`. Wireless needs live `wifi` and `bluetooth` grants. Video needs an active `screen` grant. Pass each new `screen.open_token` to the UI for `InputSender::attach`, and call `ConfirmScreenRetired` only once the UI's old decoder and GPU work are retired. See [managed session selection](#managed-session-selection) and [managed screen gate](#managed-screen-gate-and-two-consumers).
- [ ] When `display.screen_visible` is present, `infotainmentd` calls `SetScreenVisible(false)` when the user leaves the screen and `SetScreenVisible(true)` on return. Reserve `StopProjection` for disconnect. Request an IDR on socket `waiting_idr()` / `ipc_consumer_rejected` with `report().awaiting_idr` true — through one rate-limited coordinator in `infotainmentd`, never one raw call per notice.
- [ ] Arbitrate AA's `pulsesink` PipeWire stream for volume, mute, ducking against infotainment navigation/media, and output routing. On a `StateChanged` projection stop, confirm the active consumer and release the display sockets. Use PipeWire mute for immediate focus changes and for wired receivers on older contract minors.

### Startup

- [ ] Keep `infotainmentd`, `infotainment-ui`, and display-runtime units completely independent of `aa-system-helper.service` and `aa-receiver.service` (no `Requires=`, `Wants=`, or `After=` on AA).
- [ ] In `infotainmentd`, watch `org.custom.AndroidAutoReceiver` name ownership on the session bus: attach lazily when it appears, re-register after receiver restarts, degrade cleanly on vanish, and rate-limit retries to at most once per second.
- [ ] Bring up HFP (`0000111e` via WirePlumber) for bonded phones so wireless AA reconnect windows can complete without AA paging Bluetooth.

### Guard Amendments

- [ ] `tests/scope/check_network_listeners.py` (in `zucch1/infotainment`): scans `src/` and `qml/` for server APIs and POSIX `bind`/`listen` calls (allowing CAN-only sockets and `127.0.0.1` loopback routing). The UI's video and input adapter only calls `connect()` on `AF_UNIX` (`video.sock`, `input.sock`) and requires no TCP/UDP listener. Amend this guard **only if** infotainment adds an `AF_UNIX`-only Qt Wayland Compositor (`bind`/`listen` on a Wayland socket) — explicitly allowlist `AF_UNIX`-only sockets without `AF_INET`/`AF_INET6`, never weakening the `127.0.0.1` loopback-only rule for IP listeners.
- [ ] `tests/smoke/check_daemon_no_network.sh` (in `zucch1/infotainment`): currently launches `vehicled` (the car link, named `infotainmentd` until 2026-12-01) and probes listening TCP/UDP sockets via `ss` and `/proc/net/{tcp,tcp6,udp,udp6}`. It does not cover the new `infotainmentd`; add the same check for it. Keep `infotainmentd` free of listening TCP/UDP sockets; AA's AP/TCP listener stays in `aa-wireless-receiver` / `aa-system-helper`, never in `infotainmentd`.
- [ ] `tests/navigation/check_qt_purity.py` and `tests/smoke/check_ui_daemon_contract_seam.cmake` (in `zucch1/infotainment`): `check_qt_purity.py` checks that `CMakeCache.txt` and built ELF binaries link only against the pinned Qt prefix (`/opt/Qt/6.8.3/gcc_aarch64`) rather than system Qt; `check_ui_daemon_contract_seam.cmake` runs `vehicled --smoke` (checking the `vehicled smoke ok` marker) and `infotainment-ui --smoke` offscreen. Neither covers the new `infotainmentd` or enforces the process and QML/C++ boundaries. Add a smoke check for `infotainmentd`. Keep AA D-Bus calls in `infotainmentd`, keep AA socket and decode calls inside the UI's C++ adapter behind `AppState`, and add a dedicated boundary check if automated QML-isolation enforcement is desired.
- [ ] `tests/scaffold/check_repository_layout.cmake` (in `zucch1/infotainment`): checks that a fixed `required_paths` list exists in the repository (not a directory registration mechanism). Only add an AA adapter path there if you want its presence enforced as a required scaffold path.
- [ ] Provisioning hygiene: Provision `/etc/android-auto-receiver/session.uid`, `/etc/android-auto-receiver/receiver.sha256`, `/etc/android-auto-receiver/ap.conf`, `HU_KEY_PATH`, and the per-UID D-Bus delivery fragment via AA packaging/deployment; never commit them to either repository.
