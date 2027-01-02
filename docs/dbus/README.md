# Session D-Bus Control Contract

This directory holds the checked contract authority for the session D-Bus control
interface, `org.custom.AndroidAutoReceiver1.xml`. The tool
`tools/ipc/dbus_contract.py` validates that XML against the checked schema
(`tools/ipc/dbus_contract_schema.py`) and, in `generate` mode, embeds it into the
generated introspection header `aa/ipc/dbus_contract.generated.hpp`, which the
build produces through the `aa_dbus_contract_codegen` target and
`include/aa/ipc/Contract.hpp` serves as `aa::ipc::introspection_xml()`. The XML is
the checked contract authority: the generated header carries the same bytes, and
the build fails closed with named diagnostics on any drift.

## Message size limit (org.custom.AndroidAutoReceiver1)

The receiver accepts D-Bus messages up to 64 KiB (65,536 bytes) in total.
This covers the whole message: the 16-byte fixed header, header-fields array,
alignment padding, and body. Larger messages are drained and dropped; method
calls receive no reply. Clients must keep calls within this bound rather than
relying on a bus daemon’s potentially larger forwarding limit.

For dropped frames, `DiagnosticEvent` emits `dbus_message_dropped` immediately
on the first drop, then at most once per 10 seconds on a subsequent drop. Its
subject is the number of drops since the previous emission (including the
current drop); the transport also retains a per-connection lifetime counter.

## Task 21 Acceptance Limits

This section is a historical record. Task 21 delivered the checked contract and
its in-process components, not a running service. Later work delivered the
service export (bus name `org.custom.AndroidAutoReceiver`, object path
`/org/custom/AndroidAutoReceiver`) in `aa::ipc::ControlBusService`, used by
`aa-wired-receiver` and `aa-wireless-receiver`. It supports all eight signals of the
current contract, and its bus loop refreshes the consumer owner at least once per
second. The pairing-id budget below still applies. The following limits were the
acceptance conditions for task 21.

- Task 21 delivers the checked contract, the generated introspection, the
  in-process dispatch (`aa::ipc::ControlService`), the authorization semantics,
  and the typed event seams (`aa::ipc::ControlEvent`, `aa::ipc::ControlEventSink`).
  It does not deliver a persistent production-exported D-Bus service that owns the
  declared bus name `org.custom.AndroidAutoReceiver` and object path
  `/org/custom/AndroidAutoReceiver`.
- The task 21 contract's five signals each had a typed event representation (the
  `ControlEvent` variant members `StateChanged`, `PairingRequested`,
  `PairingOpened`, `PairingClosed`, `DiagnosticEmitted`), but no production D-Bus
  emitter was delivered in that task. `PairingCompleted` was added in `1.2.0`.
- Owner-loss reconciliation is lookup-on-use:
  `ControlService::refresh_consumer_owner()` re-resolves the registered consumer's
  owned name through the credential lookup and revokes authority when ownership is
  absent, different or unverifiable. Idle cleanup requires the future runtime
  (task 24) to drive that refresh while idle; this task delivers no autonomous
  `NameOwnerChanged` monitor.
- Pairing request ids are admitted against a bounded budget: 64 admissions per
  gate/service lifetime (`PairingGate::kIssuedBudget`), fail-closed when spent
  (`ipc_queue_full`). A one-time id is never re-admitted within the gate lifetime,
  including after cancel or close. Recovery requires ending the
  receiver/control-service lifetime and constructing a fresh service; consumers
  then re-register and discard old pending ids. Qualification: non-reuse is
  GATE-LIFETIME scoped. Random generation does not establish mathematical
  uniqueness across receiver lifetimes; do not read this as "an id can never
  repeat across all restarts". Removing the availability limit for a continuously
  running receiver is a separate future design that must preserve id
  unpredictability.

## Wired enrolment

`GetPairingCandidate(t) -> a{ss}` (#133) presents the redacted phone a pending
request is bound to, so a human can answer before `ConfirmPhonePairing` (yes)
or `CancelPhonePairing` (no). The wired directory refuses a confirm whose
candidate was never retrieved. See `docs/wired-enrolment.md`.

Typed errors added with the method:

- `org.custom.AndroidAutoReceiver1.Error.NotWiredCandidate` from
  `GetPairingCandidate` when the pending request has no wired candidate (a
  wireless request). The request is not touched: it stays pending and is
  confirmed or cancelled as usual.
- `org.custom.AndroidAutoReceiver1.Error.NotDurable` from
  `ConfirmPhonePairing` when a wired approval was written but its directory
  sync still failed after a bounded retry. The request is spent; the consumer
  must not report the phone as approved.

## Contract versioning

`1.13.0` adds consumer-only `SetLocationProvider` and `PushLocation` (extended key `sensor.location`). See [GNSS sharing](../INTEGRATION-CONTRACT.md#gnss-sharing).

`1.14.0` adds consumer-only `SetNavigationFocus` and `GetNavigationFocus` (extended key `navigation.focus`). See [Navigation focus](../INTEGRATION-CONTRACT.md#navigation-focus).

`1.15.0` adds `resources.mode=standalone` to extended capabilities only. Helper `1.7.0` adds the startup fence without a new bus member.

`1.16.0` (#269) adds the consumer-only resource grant core (`GetResources`, `GrantResource`, `RefuseResource`, `RevokeResource`, `GetGrant`, `ReleaseAll`, `ResumeGrants`, signal `ResourceChanged`, errors `Error.StaleIncarnation` and `Error.StaleState`, and extended keys `resources.control`, `resources.incarnation`, `resources.wifi`, `resources.bluetooth`, `resources.audio`, `resources.screen`). See [Resource grants](../INTEGRATION-CONTRACT.md#resource-grants).

`1.17.0` (#269) adds consumer-only `StartSession` and `ListAttachedPhones`, the empty `PhonesChanged` signal and extended capability `resources.start_session`. See [Managed session selection](../INTEGRATION-CONTRACT.md#managed-session-selection).

`1.18.0` (#269) adds consumer-only `ConfirmScreenRetired(ttt)`, `screen.attachment`, `screen.retiring_attachment` and `screen.gate` in `GetResources`, and extended capability `resources.screen_gate`. See [Managed screen gate and two consumers](../INTEGRATION-CONTRACT.md#managed-screen-gate-and-two-consumers).

`1.19.0` adds managed Wi-Fi retirement proof with helper `1.8.0` (`GetBaselineV1`). See [Managed Wi-Fi](../INTEGRATION-CONTRACT.md#managed-wi-fi).

`1.20.0` (#269) adds managed Bluetooth (`AdoptBondedPhone`, `LookupPhone`, no AA agent or quiet path, named observation only, and profile retirement proof with helper `1.9.0` `GetBluetoothBaselineV1`). See [Managed Bluetooth](../INTEGRATION-CONTRACT.md#managed-bluetooth).

`1.21.0` (#441) adds `screen.open_token` to `GetResources`: a random token drawn each time the managed screen gate opens (`0` while closed), which every managed `input.sock` connection must carry in a `kInputKindBind` (`3`) first record. Standalone input is unchanged. See [Managed screen gate and two consumers](../INTEGRATION-CONTRACT.md#managed-screen-gate-and-two-consumers).

`1.22.0` (#269) adds the extended capability `resources.sleep`. The aggregate release lists include `transport` while a managed link is stopping. See [Managed sleep](../INTEGRATION-CONTRACT.md#managed-sleep).

`1.23.0` (#455) adds managed wired approval: in managed mode the receiver itself emits `PairingRequest` when its enrolment probe refuses a never-approved USB phone, and the consumer answers with the existing `GetPairingCandidate`, `ConfirmPhonePairing` and `CancelPhonePairing`. `RequestAddPhone` stays refused in managed mode. No method, signal or error signature changes. See [Managed wired approval](../INTEGRATION-CONTRACT.md#managed-wired-approval).

`1.24.0` (#486) scales touch from `input.sock` to the phone's picture size inside the receiver. No D-Bus member changes. See [Display geometry and input mapping](../INTEGRATION-CONTRACT.md#display-geometry-and-input-mapping).

`1.25.0` (#186) adds `ReportVideoSupport(path, cause)`, the extended capability `video.support` and the `GetVideoSettings` key `automatic.cause`. A display that reports `gpu_zero_copy` usable gets that path and a 1080p60-first offer from the `automatic` choices; without a report they are unchanged. See [Automatic video](../INTEGRATION-CONTRACT.md#automatic-video).

`1.26.0` (#483) lets `ReportVideoSupport` take `nvdec_cpu`, under the extended capability `video.support.nvdec_cpu`. The `automatic` profile then offers 1080p60 first while that path is chosen explicitly. No signature changes. See [1080p60 with `nvdec_cpu`](../INTEGRATION-CONTRACT.md#1080p60-with-nvdec_cpu).

`1.27.0` (#495) carries out the receiver's controlled phone-session restart in managed mode, keeping the `StartSession` selection. No D-Bus member changes. See [Controlled restart in managed mode](../INTEGRATION-CONTRACT.md#controlled-restart-in-managed-mode).

`1.28.0` (#392) lets the settings setters answer before a stalled disk has saved the change, and adds the `save` key to the settings getters and the `settings_save_failed` `DiagnosticEvent`. No signature changes. See [Saving on a slow disk](../INTEGRATION-CONTRACT.md#saving-on-a-slow-disk).

`1.29.0` (#431) adds the runtime setting `driving_limits`, for both transports. Off by default: the phone is told that nothing is restricted while driving, and `speed_mm_s` stays out of the fixes it gets. No D-Bus member changes. See [Driving limits](../INTEGRATION-CONTRACT.md#driving-limits).

`1.30.0` (#90) adds `Error.ApprovalPending`: a stalled disk is still saving the approval, and the pairing outcome gives the result. No D-Bus member changes. See [Approving a phone on a slow disk](../INTEGRATION-CONTRACT.md#approving-a-phone-on-a-slow-disk).

`1.31.0` (#535, with helper `1.10.0`) keeps the Android Auto Bluetooth profile registered in managed mode after its first grant and refuses per connection when no `bluetooth` grant is live, instead of calling `UnregisterProfile` on revoke, session end, receiver end or registration loss. Release proof requires helper `1.10.0` `GetBluetoothBaselineV1` = `3` (`refusing`). No receiver D-Bus member changes. See [Managed Bluetooth](../INTEGRATION-CONTRACT.md#managed-bluetooth).

`1.32.0` (#235) adds the draft audio handoff: `OpenAudio` (the only member that passes a file descriptor), `ConfirmAudioRetired`, `ReplyAudioFocus`, `SetAudioFocus`, and the signals `AudioFocusRequested` and `AudioStateChanged`. No installed receiver offers it. See [Audio handoff (draft)](../INTEGRATION-CONTRACT.md#audio-handoff-draft).

`ContractSemVer` is `1.32.0`. The major version is carried in the interface
name (`org.custom.AndroidAutoReceiver1`); the minor version grows when methods,
signals, capability keys, or typed errors are added compatibly. `1.1.0` added
`GetPairingCandidate` and the two errors above; `1.2.0` added `ListPhones`,
`GetPairingOutcome`, `PairingCompleted`, and capability keys `phones.list` and
`pairing.outcomes`; `1.3.0` added `SetProjectionMode` and `SetTransportEnabled`
(keys `projection.mode` and `transport.control`); `1.4.0` added
`ListVideoOptions`, `GetVideoSettings`, `SetVideoPath`, `SetVideoProfile` and
`ReportVideoPath` (key `video.settings`). `1.5.0` added `SetContentMargins` and
`GetContentMarginsStatus` (key `display.live_margins`). `1.6.0` refuses content margins that leave a pane below a quarter of
the stream width or a third of its height, and adds the optional `reason` key
(`offer_unchecked`) to `GetContentMarginsStatus`. `1.7.0` (#347) adds the
`available` key to `ListVideoOptions` profile rows, lists a saved profile the
receiver no longer offers as `available=false`, and reports it with
`DiagnosticEvent` `video_profile_unavailable`. `1.8.0` added
`GetDisplayDescription` and `SetDisplayDescription` (key `display.description`),
`GetExtendedCapabilities`, the optional `width_margin` and `height_margin`
status keys, the `offer_refused` reason (in `GetContentMarginsStatus` and
`GetDisplayDescription`) for a session start refused for too small a pane,
and the `screen_offer_refused` `DiagnosticEvent`. `GetCapabilities` stays frozen at its `1.6.0` keys (at most 16
entries, the limit `1.4.0`-`1.7.0` clients enforce); keys added from `1.8.0` on,
such as `display.description`, are only in `GetExtendedCapabilities`.
`1.9.0` (#221, #343) added `SetDayNight` and `GetDayNight` (extended key
`display.day_night`): day or night through the night-mode sensor, applied live
and at every session start. Pending calls coalesce: only the latest accepted
mode is reported, and a same-mode call re-arms delivery. The receiver no longer sends `ui_theme` in a live
`UpdateUiConfig`, which stalls the phone's video.
`1.10.0` (#221) added `ApplySettingsNow` and `GetApplyStatus` (key
`settings.apply_now`, extended only), the `apply_class` keys (values `live`,
`live_gap` and `reconnect`) in `ListVideoOptions`, `GetVideoSettings` and
`GetDisplayDescription` (`takes_effect` keeps `next_session`), and the
`settings_applied`, `settings_apply_partial`, `settings_apply_deferred` and
`settings_apply_failed` `DiagnosticEvent`s. `GetApplyStatus` `outcome` is one of `idle`, `applying`,
`applied`, `partial`, `next_session`, `failed` or `cancelled`.
`1.11.0` (#221) added `GetRuntimeSettings`, `SetRuntimeSetting` and
`ResetRuntimeSetting` (key `settings.runtime`, extended only, packaged
supervisor): typed, bounded operator settings (`wireless.diagnostics`,
`wireless.idr_recovery`, `wireless.video_pacing`, `wireless.video_delay_ms`,
`wireless.video_max_unacked`, `wired.idr_recovery`, `wired.video_pacing`,
`wired.video_delay_ms`), each with `takes_effect` `live`, `next_session` or
`next_projection`. Audio settings are not on the API.

`1.12.0` (#424) adds `SetScreenVisible(b)` and the requested visibility in
`GetExtendedCapabilities` as `display.screen_visible`. The registered consumer
can hide before starting or leave the screen without stopping audio. A receiver
without a screen gate (the `aa-test-receiver` harness) omits the key and rejects
`SetScreenVisible`.

Consumers feature-detect by reading `ContractSemVer` (or `contract.semver` and
feature keys in `GetCapabilities`, then `GetExtendedCapabilities` from `1.8.0`)
and calling newer methods only when advertised. An older receiver answers
unknown methods with `org.freedesktop.DBus.Error.UnknownMethod`. See
[INTEGRATION-CONTRACT.md](../INTEGRATION-CONTRACT.md) for the full method list.

## Validation

- `tools/ipc/dbus_contract.py` runs in `check` (validate the checked XML) and
  `generate` (validate, then emit the introspection header) modes.
- Validation permits exactly 54 methods, 8 signals and
  one read-only property, with argument types restricted to scalars, the string
  map (`a{ss}`), and the bounded string-map array (`aa{ss}`) so bulk or
  high-rate payload shapes are rejected.
- Violations print named `DBUS_CONTRACT_*` diagnostics, exit nonzero, and produce
  no generated output, so the build fails closed.
- The embedding is byte-preserving: XML bytes are encoded as fixed-width octal
  escapes, and the generated header carries a compiled byte-length probe (a
  `static_assert` that the literal size matches the recorded byte count).
- `tests/dbus/contract_scenarios.py` holds the negative regression suite: mutated
  fixtures must fail closed, and embedding cases compile the generated header and
  byte-compare the compiled value against the fixture bytes.
