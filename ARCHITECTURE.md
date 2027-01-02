# Architecture and module layout

> **Current status: module architecture and boundary contracts are fully implemented.** The headers under `include/aa/` define the public interfaces and boundary contracts; implementations live in `src/**` and `tools/**`. The architecture boundaries are mechanically verified by `ctest -R architecture_boundary` (`tests/architecture/boundary_scan.py`).

## Processes

- `aa-wired-receiver` (unprivileged user session; standalone wired receiver, no packaged unit runs it): Android Auto protocol and session state, media handling, session D-Bus control/status service (`org.custom.AndroidAutoReceiver`), bounded video socket, and input socket.
- `aa-wireless-receiver` (unprivileged user session): wireless projection over TCP on the helper's access point (AAP framing with encapsulated TLS, not an outer TLS socket), with the same D-Bus service, video socket and input socket. The packaged `aa-receiver.service` user unit runs it as the supervisor: it starts in `pairing_only` and arbitrates wired and wireless projection.
- `aa-system-helper` (`aa-system-helper.service`, privileged, narrowly scoped): NetworkManager access point management, USB policy status, BlueZ profile registration and RFCOMM bootstrap mediation. The receiver reaches it only through `aa::helper::HelperClient`; no privileged tool is called directly.
- `aa-dummy-display` (consumer-side decode helper and test display): GStreamer hardware/software multi-codec (H.264 default, plus H.265/HEVC, VP9, AV1) decode pipeline, optional Jetson V4L2/EGL GPU zero-copy presentation, Qt6 presentation, and a 5 ms precise timer pump (`tools/dummy-display/pump_timer.hpp`) for A/V synchronization.
- Bounded `AF_UNIX` `SOCK_SEQPACKET` channels: Video channel carrying encoded video access units (H.264, H.265/HEVC, VP9, or AV1; timestamps, sequence numbers, IDR flags, drop-to-IDR recovery, 16 KiB fragment payload, 4 MiB frame limit, 56-byte header) and input channel for touch and key input reports (plus per-open `kInputKindBind` tokens in managed mode).

## Module map

| Module | Public header | Owns | Implemented by |
|---|---|---|---|
| core | `include/aa/core/*` | typed errors, `Result`, strong ids/time, cancellation, logging boundary, session thread | implemented (`src/core/*`) |
| transport | `include/aa/transport/*` | framed-message transport, byte endpoints, USB AOA adapter, TCP and TLS adapters | implemented (`src/transport/*`, `src/transport/usb_adapter`, `src/transport/tls_adapter`) |
| protocol | `include/aa/protocol/*` | message/channel shape, channel roles, AASDK adapter, service and input validation | implemented (`src/protocol/*`, `src/protocol/aasdk_adapter`) |
| session | `include/aa/session/*` | session state machine, lifecycle deadlines, event dispatch | implemented (`src/session/*`) |
| channels | `include/aa/channels/*` | capability advertisement, service dispatch, AV/input/sensor/microphone sinks | implemented (`src/channels/*`) |
| ipc | `include/aa/ipc/*` | D-Bus control surface contract (`org.custom.AndroidAutoReceiver1`), pairing gate, video socket, input socket, resource grants | implemented (`src/ipc/*`, `src/ipc/video`, `src/ipc/input`, `src/ipc/dbus_adapter`) |
| tls | `include/aa/tls/*` | head-unit PEM credential loading, policy validation, and OpenSSL context boundary (confined to `src/tls/**` and private adapters) | implemented (`src/tls/*`) |
| audio | `include/aa/audio/*` | multi-role PCM audio routing and sink boundary, A/V sync gating; `pulsesink` is the default and only supported real-time route (`pipewiresink` is refused on PipeWire 1.0.5 / Ubuntu noble) | implemented (`src/audio/*`, `src/audio/gstreamer_adapter`) |
| trust | `include/aa/trust/*` | persistent identity allowlist, atomic persistence, fail-closed admission (wired identifiers are spoofable; serial-backed wired approvals match on any port) | implemented (`src/trust/*`) |
| config | `include/aa/config/*` | typed validated configuration boundary, fail-closed jurisdiction rules, installation-mode gate | implemented (`src/config/*`) |
| diagnostics | `include/aa/diagnostics/*` | structured JSON events, privacy redaction (salted pseudonyms), ring buffers | implemented (`src/diagnostics/*`) |
| helper | `include/aa/helper/*` | privileged helper client/service, NetworkManager AP worker, BlueZ AA RFCOMM bootstrap | implemented (`src/helper/*`, `src/helper/bluez_adapter`, `src/helper/bluetooth_bootstrap`, `src/helper/crypto_adapter`, `src/helper/nm`) |
| display | `include/aa/display/*` | Qt6 presentation adapter, GPU/zero-copy display import, 5 ms precise timer pump, telemetry writer | implemented (`src/display/*`, `src/display/gpu_import`, `src/display/qt_adapter`, `src/display/quick_video`, `src/display/zero_copy`, `tools/dummy-display/`) |
| consumer | `include/aa/consumer/*` | consumer-side multi-codec GStreamer hardware/software decode and Jetson V4L2 GPU zero-copy decode pipelines | implemented (`src/consumer/*`, `src/consumer/gpu`, `src/consumer/gstreamer_adapter`, `src/consumer/v4l2_adapter`) |
| input | `include/aa/input/*` | input event injection, capability advertisement, vehicle sensors service | implemented (`src/input/*`) |
| replay | `include/aa/replay/*` | deterministic session recording, verification, and fixture playback | implemented (`src/replay/*`) |
| app | `include/aa/app/*` | wired receiver session (`WiredSession`, `WiredLink`), wireless handoff eligibility/link | implemented (`src/app/*`, `tools/wired-receiver/`, `tools/wired-enrol/`, `tools/wireless-receiver/`) |

## Error model

- `aa::ErrorCode` is a stable, project-owned enum (values grouped in per-module numeric bands; existing values never change meaning). External failure kinds (errno, OpenSSL, AASDK, protobuf) are converted into these codes at private adapter boundaries and never cross a public interface.
- `aa::Error` carries the code only; its message is a stable description. Dynamic diagnostic data goes into pre-redacted log fields.
- `aa::core::Result<T>` is a C++20 `std::variant<T, Error>` (no C++23 `std::expected` anywhere in this codebase). `Result<void>` is `std::variant<std::monostate, Error>`. Callers branch on `has_value()`.

## Threading and ownership

- **Session thread** (`aa::core::SessionThread`): the single serialized owner of all session state (state machine, channel registry, active consumer, trust decisions). Other threads only `post()` tasks; posted tasks run FIFO, never concurrently, and must not throw. `request_stop()` drops queued work and fires the C++20 stop token that transports and helper calls observe.
- **Transport I/O**: each `aa::transport::Transport` owns its fd/USB handle/SSL object exclusively; it is called from the session thread and returns whole frames or typed errors. Raw handles never leave the adapter.
- **Audio thread**: owns the `aa::audio::AudioSink` (GStreamer adapter using `pulsesink` [default and only supported real-time route via `pipewire-pulse`; `pipewiresink` is refused]); PCM chunk spans are valid only for the duration of `write()`.
- **Display pump**: Qt event loop runs on a 5 ms precise timer cadence (`tools/dummy-display/pump_timer.hpp`) to bound schedule-to-present latency and ensure A/V synchronization.
- **IPC adapters**: D-Bus and socket adapters own their connections on their own threads and post parsed requests to the session thread.
- **config**: immutable after `aa::config::validate()`; owned by the entry point.
- **diagnostics/log sinks**: owned by the entry point; `emit()`/`write()` are legal from any thread.

## Logging and privacy boundary

Modules log only through `aa::core::Logger` (no backend in any public header). Messages are stable literals; dynamic values are fields that have already crossed `aa::diagnostics::redact_identifier()` — phone identifiers, Bluetooth MACs, locations and credentials never appear raw in logs or events. Redaction produces a stable per-process pseudonym (`id-<hex>`, salted) so events correlate inside one run without carrying the identifier. Captures and secrets are never committed.

## Process stdout (receiver and dummy display)

`aa-wired-receiver` and `aa-dummy-display` emit JSON on stdout. Libraries they
load also print there. On the Jetson, `libv4l2_nvvideocodec.so` does
`puts("Opening in BLOCKING MODE")` whenever `nvv4l2decoder` opens. Both
executables therefore start with `aa::tools::StdoutIsolation`
(`tools/json_stdout.hpp`):

- The real stdout moves to a private descriptor, and fd 1 points at
  `/dev/null` for the rest of the process. Children inherit `/dev/null`.
- This fails closed. If it can't be set up (fd 1 closed at start, EMFILE, no
  `/dev/null`), the tool writes one `stdout_isolation_failed` line with the
  errno to stderr and exits with status 4, before loading any library.
- JSON is written only with raw `write(2)` on that descriptor, through
  `StdoutLog` (receiver), the telemetry writer (display) or `write_all`. No
  `FILE*` is on the JSON path, so no stdio lock can stall it.
- Library text to stdout, whether through C stdio or raw `write(1)`, is
  diagnostic only and is deliberately discarded. It is not counted, and it
  never blocks on a consumer. The C `stdout` pointer is never reassigned. To
  see that text, run the library directly (`gst-inspect-1.0 nvv4l2decoder`).
- After the bounded JSON shutdown, the process ends with `_Exit`. Exit-time
  stdio cleanup, `atexit` handlers and static destructors are skipped on
  purpose. C `stdout` (bound to `/dev/null`) and every `FILE` a library
  opened are never flushed or locked, so a third-party writer stuck holding
  a `FILE` lock cannot stall exit. stderr is unbuffered; nothing else is
  owed a flush.

## Include boundary (enforced)

`tests/architecture/boundary_scan.py` scans the real module trees (`include/aa/**`, `src/**`) and is registered as the `architecture_boundary` CTest suite. Its rules:

1. **No public header** may include Qt/QML, GStreamer, BlueZ, NetworkManager, AASDK, protobuf or OpenSSL. This is the protocol boundary as well: nothing under `include/aa/protocol/` may include those families or `aa/tls/**`.
2. **`aa/tls` stays confined** (task-8 legacy): its public headers expose OpenSSL and may be used only by the TLS module itself (`src/tls/**`) or by private adapters. Protocol consumers must never include it — the TLS transport adapter does (`src/transport/tls_adapter/`).
3. **External implementations belong in private adapters**: in `src/**`, the external families above are legal only under adapter directories (path segment `adapter`, `adapters`, or `*_adapter`, e.g. `src/protocol/aasdk_adapter/`). Everything else in `src/**` is project-owned logic and stays free of external headers.

The scanner matches include directives with full `#`/`include` whitespace tolerance (`# include`, `#\tinclude\t<...>`, `#include<...>`) and tokenizes comments/string literals away first, so commented spellings do not false-match and literals cannot hide or fake a directive. Every negative CTest case writes a real temporary source with a forbidden include and requires the scanner to fail closed on it; known limitation: macro-indirected includes are not resolved.

## Transport order

1. Wired USB / Android Open Accessory.
2. Receiver-hosted wireless via a dedicated fixed-channel 5 GHz access point (explicit jurisdiction handling; fail-closed channel validation; jurisdiction must be install-time confirmed or the AP never starts).

## Wired trust

The approved-phones store (`include/aa/trust/Store.hpp`) admits a wired phone
by its captured identity: USB descriptor ids, USB serial, AOA identity and the
port it was captured on. Since #133 a **serial-backed** identity matches on the
phone, not the port (`trust::match_key()` drops the port field), so an approved
phone is admitted in any hub socket. The recorded port stays in the store for
audit. A **port-only** (serial-less) identity can only be granted through the
explicit `approve_port_only()` call and matches only its own port. It is never
widened. Existing store files load unchanged, with no schema bump or rewrite.
Forget removes every record that matches the same phone. The udev policy
(`tools/usb-policy/`) grants device-node access to the approved ids on any
port. Node access is not trust: the store decides admission. Wired identity is
physical-access trust, not cryptographic proof (USB ids are spoofable).

A refused wired phone can be approved through the D-Bus control contract:
`aa-wired-receiver --wired-enrolment` holds the refused attempt open. The
registered consumer then calls `RequestAddPhone`, `GetPairingCandidate`, and
either `ConfirmPhonePairing` (yes) or `CancelPhonePairing` (no). The request is
one-time, expires after 60 s, and is bound to the refused attempt's captured
identity. Only a yes writes the store, and only a durable write (directory
sync confirmed) counts as approved. `aa-wired-enrol` is the terminal y/N
reference consumer. See [wired-enrolment.md](docs/wired-enrolment.md).

## Wireless handoff

The host-tested receiver listener and helper-owned RFCOMM bootstrap are implemented. The helper alone handles AAW framing and credentials; the receiver uses authenticated bootstrap RPCs and a fenced NetworkManager AP snapshot. A negotiated AAP WifiCredentials service is metadata-only and distinct from that bootstrap. Each accepted TCP link reuses a fresh `WiredSession` with AAP encapsulated TLS, not an outer TLS transport. See [wireless-handoff.md](docs/wireless-handoff.md) for authorization, lifetimes, and revocation.

**TCP admission:** The receiver admits an accepted TCP connection only while the coordinator is admitting a trusted phone and the listener's AP activation generation still matches. Otherwise it rejects the connection with `transport_unauthorized_peer` (`src/app/WirelessLink.cpp`). The binding proves possession of that activation's PSK; it cannot tell the phone from a device the phone shares the network with (see [TCP endpoint binding](docs/wireless-handoff.md#tcp-endpoint-binding)). Wireless projection has run live on a test phone; wireless qualification ([#186](https://github.com/zucch1/android-auto-jetson/issues/186), [#187](https://github.com/zucch1/android-auto-jetson/issues/187)) remains open.

## Contract budgets referenced by interfaces

- Video: provisional default `1280x720@30:h264` primary, `800x480@30:h264` fallback (`aa::channels::CapabilityProfile::bench_defaults()` / `aa::config::default_video_profiles()`), with `--video-profiles` supporting up to 4K60 across H.264, H.265/HEVC, VP9, and AV1 (72 protocol combinations; H.264 >= 2560x1440 is refused per #405/#412; see [video-pipeline.md](docs/video-pipeline.md)).
- Video socket: 16 KiB datagram payload, 4 MiB encoded access unit, 56-byte fragment header (`aa::ipc` — the wire format).
- The display controller retains one complete access unit rejected by the
  decoder with `ipc_queue_full`, pumps the decoder, and retries that unit before
  reading more video. This makes the controller lossless against retryable
  decoder backpressure, but does not guarantee end-to-end losslessness:
  sustained saturation can fill the bounded kernel socket buffers upstream.
  The video producer then reports `dropped_backpressure`, drops subsequent
  non-IDR units with `dropped_waiting_idr`, and resumes on the next IDR that
  can be sent; the consumer resynchronizes on that IDR.
- Audio: wired ≤200 ms latency (`aa::audio`); wireless uses its own audio gate of ≤300 ms max write lateness, zero lost audio, and ≤2 playout underruns per 2 hours (#417, [wireless.md](docs/qualification/wireless.md)) with adaptive wireless playout depth (120–180 ms default, #433).
- Display pump cadence: 5 ms precise timer (`tools/dummy-display/pump_timer.hpp`), bounding schedule-to-present delay to pass the A/V gate (PR #81).
- A/V skew limits (signed contract, `tools/perf/aa_av_contract.py`): every 5 s window mean within ±40 ms, p99 of |skew| ≤50 ms, 90 ms excursion threshold and 150 ms hard cap. A drive smoke and a soak allow different numbers of excursions; see the [signed A/V contract](docs/qualification/wired-perf-runbook.md#signed-av-contract).
- A/V sync formula: `abs((video_done - video_stamp) - (audio_done - audio_begin))` schedule-to-completion latency difference.
- Audio routing default: `pulsesink` via `pipewire-pulse` (PR #88) is the default and only supported real-time route (`--audio-sink automatic` selects `pulsesink`; `--audio-sink pipewire` fails at startup with `audio_sink_unavailable`, see [audio-quantum.md](docs/audio-quantum.md)).
- `bench_defaults()` carries only the two default video profiles. The wired receiver's service list (`service_descriptors` in `tools/wired-receiver/main.cpp`) advertises video, media, guidance and system audio, input, sensors (night mode, plus optional GNSS location when `SetLocationProvider(true)` is active, #426) and a 16 kHz mono microphone. At service discovery `WiredSession` adds the touchscreen and, unless driving limits are on, driving status (#431).

## Scope boundaries

- This repository owns the receiver sidecar and its test consumer only; it does not own any production infotainment UI, autostart, or display activation.
- Low-rate control/status over session D-Bus; bulk media over the `AF_UNIX` socket; no high-rate audio/video over D-Bus.
- Dependencies are pinned and vendored with provenance and license review (GPL-3.0-or-later compatible).

## Receiver screen description (single panel, issue #86)

`aa-wired-receiver` accepts `--screen-<field> N` alongside its existing
`--port`, `--store`, `--video-socket` and `--audio-sink` options. Values are
unsigned decimal integers (no sign, whitespace or trailing characters).
Invalid syntax, unknown screen fields or unsafe geometry exit with code 2,
name the field on stderr, and fail before opening USB, sockets or the store.

| Field | Accepted values | Default announcement | Gate |
| --- | --- | --- | --- |
| `density` | Android bucket: 120, 160, 240, 320, 480, 640 | 160 | – |
| `real-density` | 40–1000 DPI, explicitly measured by installer | absent | – |
| `pixel-aspect-ratio-e4` | 5000–20000 (10000 = square pixels) | absent | experimental unless 10000 |
| `decoder-additional-depth` | 0–8 extra buffered frames | absent | – |
| `width-margin` | pixels of the primary profile; with the left and right margins it must leave the pane floor below | absent | experimental if nonzero |
| `height-margin` | pixels of the primary profile; with the top and bottom margins it must leave the pane floor below | absent | experimental if nonzero |
| `theme` | 0 automatic, 1 light, 2 dark. Deprecated: use `SetDayNight` (night-mode sensor, #343) | absent | – |
| `margins-{top,bottom,left,right}` | primary-profile pixels; the drawable pane must keep at least 1/4 of the width and 1/3 of the height of every offered stream | absent | experimental if any edge nonzero |
| `content-insets-{top,bottom,left,right}` | primary-profile pixels; opposite edges must leave at least 1 px of the stream minus `width-margin`/`height-margin`. No pane floor: insets do not shrink the stream | absent | – |
| `stable-content-insets-{top,bottom,left,right}` | as for `content-insets` | absent | – |

The bounds are conservative receiver policy, not claimed protocol limits.

**Per-profile meaning.** By default the receiver offers two stream profiles,
1280×720 (primary, listed first) and 800×480, and `--video-profiles` may offer
other resolutions/codecs (#79, #415). Pixel quantities (`width-margin`,
`height-margin` and every inset edge) are **given in the first offered
(reference) profile's pixels** and are scaled **per axis** to each remaining
offered profile and rounded half up (for the default offer, x by 800/1280 and y
by 480/720). So `--screen-height-margin 120` announces 120 in the 1280×720 entry
and 80 in the 800×480 entry: the same fraction of the panel whichever profile
the phone picks. This follows the protocol, where margins and
insets are "pixels from edge" of the stream the entry describes (open-android-auto
`UiConfigMessages.proto` `Insets`; `VideoConfigData.proto` margin fields), so
they cannot be one number shared by two stream sizes. Panel properties
(`density`, `real-density`, `pixel-aspect-ratio-e4`, `decoder-additional-depth`,
`theme`) are sent identically in every entry. Active extent is the stream extent
minus the total stream margin, and the screen is validated against **every**
offered profile after scaling (rounding can push a value that fits the primary
profile over the bound in the other, for example `margins-left 1275` with
`margins-right 4`); an invalid field exits 2 and names the field. The drawable
pane (the stream minus `width-margin`/`height-margin` and the per-edge margins)
must also keep at least a quarter of the width and a third of the height of
every offered stream after scaling, the same floor as live content margins
(#335); otherwise the receiver exits 2 with `screen margins leave too small a
pane`. A decoded
discovery response must carry the primary entry's screen scaled into each other
entry, otherwise it is malformed.

**Session-start geometry gate.** Use `--screen-experimental-geometry` with
nonzero CLI stream margins, per-edge margins, or a pixel aspect ratio other
than 10000. Without the flag, the receiver exits with code 2. Total stream
margins and non-square pixels can still produce a wrong crop or touch mapping.
The reference display reads per-edge margins through the consumer API when
available. The input socket still uses `TouchViewport{1280, 720}` by default
(`src/input/Capability.cpp`). `content-insets-*` and `stable-content-insets-*` describe areas the
phone keeps its own interactive content out of; the display still draws the whole
stream and touch maps over the whole stream, so a wrong value only wastes screen
and is not gated. `density`, `real-density`, `decoder-additional-depth` and
`theme` change only the phone's layout/buffering and are not gated either.

**Consumer content margins (#335).** Contract 1.6.0 stores the consumer's
per-edge margins in the receiver process and refuses any request that would
leave a pane smaller than a quarter of the width or a third of the height. The
check covers the exact edges a live update sends for the stream in use, and the
startup screen for every offer the receiver can send (its own offer builder
lists them), scaled to each stream the phone may select. A live update must
also keep the floor after the carry-forward scaling `select()` applies when the
phone reselects another stream of the active offer on the same link, because no
new margin packet is sent then. A session whose offer was not declared starts on
the baseline and `GetContentMarginsStatus` reports `reason=offer_unchecked`
for the stored request. The session advertises them at service
discovery and can send a margin-only `0x8009` update while video runs. The video
pump handles the `0x800A` reply while D-Bus reports status separately. The
supervisor passes stored margins to its wired worker when launching it.
See the [content margins contract](docs/INTEGRATION-CONTRACT.md#content-margins).

**Consumer display description (#221 phase 4).** Contract 1.8.0 lets the
active consumer of the packaged supervisor replace the operator's screen
fields one by one (`density` or `automatic`, `real-density`,
`pixel-aspect-ratio-e4`, stream margins, content and stable insets).
`aa-wireless-receiver` takes the same `--screen-*` flags as the wired receiver
as the defaults. `ipc::DisplaySettings` parses and persists the request and
hands the combined screen to `config::ContentMargins` as its baseline, which
checks it with the stored margin request against every offer the receiver can
send. The next session start advertises it: the in-process wireless session
through `ContentMargins::begin()`, and the wired worker through `--screen-*`
arguments at launch. Stream margins and non-square pixels keep the
experimental gate. See the
[display description contract](docs/INTEGRATION-CONTRACT.md#display-description).

**Apply now (#221, contract 1.10.0).** `ipc::LiveApply` (owned by the packaged
supervisor next to `VideoSettings` and `DisplaySettings`) applies saved
settings to the running projection when the consumer calls
`ApplySettingsNow`. Content and stable insets go out live in one
UpdateUiConfig (the wired worker gets them over its handoff socket, kind
`insets`, with a request id and the stream they were checked for; the
wireless session queues them in-process). One request is in flight at a time,
the session re-checks it against the running stream before sending, and the
phone's echo confirms only that request (worker token `insets_applied <id>`).
Each request also carries the insets in the advertised primary's pixels: the
worker advertises the latest of them on every new link after an in-worker USB
reconnect, taking any request its main thread received while the link was down
just before it builds that link's service discovery
(`WiredSession::set_before_discovery`). It reports `link_reset` when the link attaches and
`link_advertised <content> <stable>` (the insets themselves) once that link's
service discovery went out, so the supervisor publishes them as its
advertised screen and settles the insets when they equal the latest plan,
without sending again (#361). A plan the phone already lays out still
reaches the worker as a discovery-only request, retried each tick until the
handoff socket takes it. A relink waits at most 30 s from the first reset of
the batch. A changed
video path switches the display's plan inside the
projection; the display's next `RequestIdrRecovery` becomes a forced focus
transition (`IdrRecoveryCoordinator::force_transition`, handoff kind
`keyframe` for the worker), which the video outlet keeps driving through the
transition cooldown and failed sends until it goes out. Reconnect-class changes share one controlled
restart: `Supervisor::request_restart` ends the wired worker (not counted as
a failed attempt) or the wireless run, and the next turn starts a new session
with the saved description and profile. In managed mode the `StartSession`
selection survives the restart, which waits for the same retirement proofs as
any new session (#495).

**Runtime settings (#221, contract 1.11.0).** `ipc::RuntimeSettings` (packaged
supervisor, saved in `runtime-settings` in the state directory) holds the
consumer's values for the operator flags that are safe at run time; the flags
stay the defaults. `wireless.diagnostics` toggles the supervisor's
`DiagnosticOutput` at once; `wireless.idr_recovery` reaches the running
`VideoOutlet` from the wireless runtime loop, and `wired.idr_recovery` reaches
the wired worker over its handoff socket (kind `idr_recovery`). The wireless
media settings are read once per wireless projection run, and the wired ones
become worker launch arguments. `RuntimeSettings::begin_session` records what a
session read, so `LiveApply` adds a changed non-live setting of the running
transport to its controlled restart. Audio flags are not exposed.

**Driving limits (#431, contract 1.29.0).** By default the phone is told that
nothing is restricted while driving. `WiredSession` serves both transports: in
each service discovery it declares a touchscreen of the first offered video
profile's size and only then asks `SensorSink::offer_driving_status`.
`protocol::validate_service_set` makes every encoder and decoder refuse driving
status without that touchscreen, which would crash Android Auto. `SensorSink`
answers type 13 with status 0 and removes speed from fixes. The runtime setting
`driving_limits` turns both off, for wired and wireless.

**Screen visibility, GNSS, navigation focus, and managed resource handoff (contracts 1.12.0–1.22.0).**
- **Screen visibility (`1.12.0`, #425):** `SetScreenVisible` / `tools/ScreenGate.hpp` hides or restores Android Auto video projection and input without stopping audio or voice guidance.
- **GNSS location forwarding (`1.13.0`, #426):** `SetLocationProvider` and `PushLocation` forward fresh consumer-supplied GNSS fixes over the wired and wireless sensor channel.
- **Navigation focus (`1.14.0`, #432):** `SetNavigationFocus` / `GetNavigationFocus` lets infotainment arbitrate turn-by-turn navigation guidance focus.
- **Installation modes (`1.15.0`, #438):** `docs/installation-modes.md` and `aa::config::standalone_start` separate standalone and managed test installations so packaged managed mode cannot touch hardware before production enablement.
- **Managed resource handoff (`1.16.0`–`1.22.0`, #269):** `ipc::ResourceGrants` and `docs/INTEGRATION-CONTRACT.md#resource-grants` implement grant-bound resource ownership, managed session/transport selection (`StartSession`, `ListAttachedPhones`), serialized managed screen/input attachment (`ConfirmScreenRetired`, per-open `kInputKindBind` `screen.open_token`), Wi-Fi and Bluetooth retirement proofs (`AdoptBondedPhone`, `LookupPhone`, helper `1.8.0`/`1.9.0` baseline RPCs), and managed sleep retirement (`ReleaseAll`, `ResumeGrants`). See [INTEGRATION-CONTRACT.md](docs/INTEGRATION-CONTRACT.md) for the normative contract and [resource-handoff.md](docs/resource-handoff.md) for the original design notes.
- **Audio handoff control (`1.32.0`, #235, draft):** `ipc::AudioControl` owns one `audio` grant's queue, endpoint, focus relay and both retirement proofs, and reports to `ipc::ResourceGrants`, which keeps state, deadlines and operation numbers. The wire format, counting and content clock are `aa/ipc/AudioChannel.hpp`. `tools/managed_audio.hpp` joins a phone session to it, and then the receiver opens no sound output. Over USB the worker relays its sound to the supervisor, which owns the endpoint and the counts (`tools/audio_relay.hpp`). No installed receiver offers it. See [audio-handoff.md](docs/audio-handoff.md).

**Live UI configuration spike (#335).** Enable `--test-only-live-ui-config`
on the wired receiver and on the reference display with `--video-path software`.
Alt+1, Alt+2 and Alt+3 request a full, half or one-third right-aligned pane.
Alt+D and Alt+N no longer send a theme here: `ui_theme` in a live update stalls
the phone's video (#343), so the receiver refuses those test keys. The display
sends them as `SetDayNight` instead (contract 1.9.0, night-mode sensor), with or
without this flag. The spike starts from full-width,
square-pixel geometry and requires the stream to match the 1280×720 touch
viewport. The display crops locally as soon as it queues a width command and
adds the left offset to touch coordinates. Alt+0 reveals the whole stream for
inspection. The encoded stream size stays fixed.
Receiver `live_ui_config` records show sends and peer updates.

Setting any edge creates its inset rectangle; the other edges of that rectangle
are sent as **explicit zeros** (the proto2 default) and a decoder treats absent
edges as zero too: per-edge presence is canonicalized, not preserved, and what
the phone does with an absent versus zero edge is unverified. Other optional
fields stay absent unless set, preserving the legacy discovery bytes exactly by
default (golden test against the video entry `main` announced). A decoder
ignores the obsolete `viewing_distance` field, as before. The `screen_description`
startup event logs all configured fields in primary-profile pixels (null means
not advertised). Density is an explicit bucket override; it is not automatically
inferred from DPI. Do not substitute physical DPI for an Android density bucket.

Example announcement experiment:

```sh
aa-wired-receiver --port 1-2.1 --screen-density 240 \
  --screen-real-density 210 \
  --screen-content-insets-left 12 --screen-theme 2 \
  --screen-pixel-aspect-ratio-e4 10000 --screen-decoder-additional-depth 1
```

These options describe screen capabilities during service discovery across the
offered video profiles (default 720p30/480p30, or the profiles selected via
`--video-profiles` / consumer `VideoSettings`; see [video-pipeline.md](docs/video-pipeline.md)).
The pinned schema has no
separate panel refresh-rate or presentation-pacing field. Decoder depth is a
phone buffering hint, **not** vsync or a frame-rate negotiation control (#79,
#85). `theme` sets `ui_config.ui_theme` in service discovery only and is
deprecated: day and night come from the consumer's `SetDayNight` through the
night-mode sensor, live and at session start (#221). Automatic scheduling and
ambient-light sources belong to the infotainment host (#86 phase 5, #269).

Remaining issue #86 work includes attached-panel/EDID detection, physical
dimensions and automatic density selection, aggregate stream margin mapping,
touchscreen description and real-phone verification. Phone screenshots at 120/160/240, non-16:9 coverage, accurate edge touch, and
1800/7200-second qualification remain required before issue #86 can close.

Replay video services may carry an optional `screen` object whose numeric keys
are the same field names used after `--screen-` (pixel values in primary-profile
pixels). Export preserves optional-field presence; default descriptions omit the
object, keeping existing fixture bytes and hashes unchanged. The loader uses the
same screen parser and geometry validation as discovery and rejects unknown keys
and unsafe values. Only the canonical form is accepted, so load then export is
byte-stable: a `screen` object that loads as the default (`{}`, `{"density":160}`)
or lacks `density` is rejected. Fixtures are data, not command lines, so the
experimental gate does not apply to them.
