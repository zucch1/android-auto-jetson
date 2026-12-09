# Live reconfiguration spike (#221)

Status: DRAFT. Run A (insets, night mode, re-advertisement) is done. Run B (restarts, path switch) is in progress.

Owner goal (2026-12-09): "as much as possible changeable on the fly without waiting for a restart."
This spike finds which consumer settings the Samsung A26 accepts live within a wired session, and what a
receiver-initiated session restart costs where nothing live exists.

Base: `origin/main` 73e35d0e. Phone: Samsung A26 over USB. Wired only (the Jetson's Wi-Fi and Bluetooth were untouched).

## Summary table

| Setting | Live? | Mechanism | Measured cost | Evidence |
|---|---|---|---|---|
| Content margins | **yes** (already shipped) | UpdateUiConfig 0x8009 `margins` | 0 ms (≤ 70 ms worst gap); display crops locally | #336, #340, #344; §3.1 |
| Content insets | **yes** | 0x8009 `content_insets` (phone merges fields) | 0 ms: 30 fps held, ack in 14–65 ms; touch unchanged | §3.1, runA |
| Stable content insets | **yes** (acked; no visible change on A26 surfaces) | 0x8009 `stable_content_insets` | 0 ms | §3.1, runA |
| Day/night theme | **yes** | sensor channel `NightModeData` | 0 ms: 30 fps held; switch visible within 4 s | §3.5, runA2 |
| `ui_theme` | no (stalls video) | 0x8009 `ui_theme` | video stall | #343 |
| Density, real density, pixel aspect | **via reconnect** (SDU ignored) | new phone session | TBD | §3.2, §3.3 |
| Stream width/height margins, resolution, frame rate, codec | TBD (expected: via reconnect) | VideoConfiguration / profile selection | TBD | Run B |
| Video path (software / nvdec_cpu / gpu_zero_copy) | TBD | display-local decoder reopen at next IDR | TBD | Run B |

## 1. Protocol research (question 2)

Sources: vendored aasdk protos (`third_party/aasdk/protobuf/aap_protobuf/`) and the open-android-auto semantic
reference pinned at 61eab61 (`third_party/reference/open-android-auto/61eab61…/oaa/`).

Every per-display value the phone uses to lay out the projection (`density`, `real_density`,
`pixel_aspect_ratio_e4`, `width_margin`/`height_margin`, resolution, frame rate, codec, `decoder_additional_depth`)
lives in `VideoConfiguration`, which the head unit sends once, inside `ServiceDiscoveryResponse` (control 0x0006),
in answer to the phone's request. The phone then picks one configuration index in the media SETUP (0x8000).
Searching both trees for a message that could make the phone read that block again found:

- **ServiceDiscoveryUpdate (control 0x001A).** This is the only head-unit message that carries a whole service
  descriptor after discovery (`ServiceDiscoveryUpdate { Service service = 1; }`). The reference
  (`oaa/control/ServiceDiscoveryUpdateMessage.proto`, silver confidence) says that Android Auto 17.3 dispatches
  it only to endpoints implementing its update interface, that the input endpoint is the only such endpoint, and
  that "AV/video endpoints are not replaceable through this message". The live probe result is in §3.
- **UpdateUiConfig (media 0x8009 HU→phone, 0x800A phone→HU).** Per the reference
  (`oaa/video/UpdateUiConfigRequestMessage.proto`, gold), the payload wraps the same `AdditionalVideoConfig` that is
  `VideoConfiguration` field 11: insets 1–3 (margins, content insets, stable content insets), `ui_theme`, plus
  hidden UI elements, resize actions, margin configs and blended-UI config. Field 6, `resize_actions`
  (`RESIZE_TO_SMALLER`/`LARGER`), advertises what the head unit can do. It is not a request to resize. Nothing in
  it carries density, pixel aspect, stream margins or resolution.
- **Video focus (0x8007 phone→HU request, 0x8008 HU→phone notification).** `PROJECTED`, `NATIVE`,
  `NATIVE_TRANSIENT`, `PROJECTED_NO_INPUT_FOCUS`. A native→projected cycle restarts the encoder stream (the
  receiver already uses this as its IDR workaround), but the message has no configuration fields.
- **Channel open/close.** Channel opens are phone-initiated (`ChannelOpenRequest` from the phone). The head unit
  cannot reopen the video channel to force a new SETUP.
- **Other control messages:** `UserSwitchRequest` 0x0016 (no send path in the APK per the reference),
  `CarConnectedDevices`, `BYEBYE_REQUEST` 0x000F (ends the session). None renegotiates video.
- **Night mode.** `NightModeData { bool night_mode }` in a sensor batch (sensor type 10). The reference
  (`oaa/sensor/NightModeData.proto`, verified by DHU injection + logcat) traces it to
  `updateDayNightMode(source=SENSOR)` → "CAR.WM (video config update)", meaning the phone re-themes itself without
  a new session.

Conclusion from the protocol side: only the `UiConfig` subset and the night-mode sensor are designed to change
within a session. Everything else in `VideoConfiguration` needs a new service discovery, which means a new
session.

Note on the brief: the reference display has **no** manual night-mode-sensor toggle. Its Alt+D/Alt+N keys (from
the #336 spike) send `ui_theme` in 0x8009, which is the path that stalls video (#343). `SensorSink::set_night_mode`
exists but nothing calls it at runtime. Only the session-start value (day) is ever sent. The spike adds a
test-only hook (§2).

## 2. Spike hooks (test-only)

- `aa-wired-receiver --test-only-spike-fifo PATH`: one command per line, each logged as
  `{"event":"spike",...,"mono_ns":…}`, with every phone 0x800A ack logged as `live_ui_config` (`spike:true`).
  - `ui M=t,b,l,r C=t,b,l,r S=t,b,l,r`: any subset of margins, content insets and stable insets, never a theme.
    The pane floor (pane ≥ ¼ width × ⅓ height, #344/#349) and an inset ceiling (insets leave ≥ ½ of the pane per
    axis) are enforced before sending.
  - `night 0|1`: night-mode sensor batch.
  - `focus native|projected|transient|cycle [unsolicited]`, `idr`.
  - `sdu density|real|par|wm|hm N …`: ServiceDiscoveryUpdate re-sending the advertised video descriptor with
    changed screen fields.
- `aa-dummy-display` test-control `path software|nvdec_cpu|gpu_zero_copy`: the display closes its decoder at the
  next IDR and opens one on the new path within the same projection, then requests that IDR.
- `aa-wireless-receiver`: `AA_TEST_ONLY_SPIKE_SCREEN_ARGS_FILE` appends `--screen-*` arguments to the next wired
  worker. This lets a controlled restart change density, which is not yet consumer-settable on main (#351).

## 3. Results

Runs (private, mode 700, screenshots show map locations and are not uploaded): `~/aa-build/live221spike/`
`runA-20261209T025911` (insets), `runA2-20261209T060114` (margins + insets, night mode, focus, SDU),
`runB-20261209T064515` and `runB2-…` (supervisor: path switch, restarts). Paint gaps come from
`video_presented.completed_ns` (CLOCK_MONOTONIC) around each command's `mono_ns`, measured by
`~/aa-build/live221spike/gaps.py`. Baseline painting is 30 fps, with a run-wide p50 gap of 34.7 ms and p99 of 49.7 ms.

### 3.1 Content and stable insets live (question 1) — **yes**

| Sent in 0x8009 (no `ui_theme`) | Phone 0x800A ack | Visible effect | Worst paint gap in 4–6 s after |
|---|---|---|---|
| `content_insets` left 200 | echoed in 51 ms | UI re-laid out inside the inset rect; wallpaper in the inset; the A26 switched to its bottom-rail layout | 50 ms |
| `content_insets` top 100 | echoed in 16 ms | content moved down 100 px, wallpaper above | 45 ms |
| `content_insets` reset to 0 | echoed in 40 ms | back to the original layout | 46 ms |
| `stable_content_insets` left 200 / top 100 / 0 | echoed in 14–30 ms | no visible change on the launcher or Maps | 48–54 ms |
| both left 200 | echoed | layout follows `content_insets` | 52 ms |
| margins left 640 (real `SetContentMargins` path), then insets-only `content_insets` left 100 | echo carried **margins 640** + insets 100 | inset measured from the pane edge; compact layout | 50 ms |
| `margins` + `content_insets` in one message | echoed | same as above | 59 ms |

- **Touch stays right.** Insets do not move the stream, so touch needs no remapping. Under a 200 px left inset,
  two taps on the map "+" at its stream position zoomed the map.
- **Omitted fields are kept.** The phone merges each update, so an insets-only message does not reset margins.
  The ack is a full echo of the phone's current `UiConfig`. A live-insets API can send only what changed and
  confirm from the echo, just as content margins do (#340).
- **No video cost.** 30 fps held through every change. The run's seven gaps over 100 ms all came at
  startup, or 2.7 s or more after a command, also during idle stretches.

### 3.2 In-session re-advertisement (question 2) — **no**

| Probe | Phone behaviour | Video |
|---|---|---|
| ServiceDiscoveryUpdate 0x001A, video descriptor unchanged (density 160) | no reply, no error, session continues | no gap (max 66 ms) |
| ServiceDiscoveryUpdate, density 240 | silently ignored: layout identical | no gap (max 45 ms) |
| …then focus native→projected cycle | stream restarted (`peer_stopped_video`), still the 160 dpi layout | one 725 ms blackout |
| explicit native focus for 3.5 s, then projected | painting stops in native and resumes 215 ms after projected; still 160 dpi | blackout for the native period |

This matches the reference: the phone does not replace AV endpoints from ServiceDiscoveryUpdate. Neither
focus changes nor a stream restart make it re-read `VideoConfiguration`. Density, real density, pixel
aspect, stream width/height margins, resolution, frame rate and codec therefore need a new phone session (§3.3).

### 3.3 Controlled session restart (question 3)

TBD (Run B).

### 3.4 Video path switch live (question 4)

The display can reopen its decoder on another path at the next IDR within one projection: no phone session,
no StartProjection. A software→`gpu_zero_copy` switch reopened at the IDR about 770 ms after the request and
painted 30 fps on zero copy right after. **The limit is getting that IDR.** The A26 ignores the receiver's
first, plain IDR nudge (a repeated projected-focus notification). Only the escalated native→projected focus
transition makes it send one. See the receiver's `idr_escalated step=focus_transition` records:
`software→nvdec_cpu` waited 29 s and `gpu_zero_copy→software` 10 s, until a later request escalated. Measured
gap with the escalation forced: TBD (Run B2).

### 3.5 Night mode (question 5) — **yes**

The sensor-channel `NightModeData` (sensor type 10) switches the A26 live. Maps turned to its night style
within 4 s and back to day on `night 0`, twice. There is no phone reply, and video is unaffected: 30 fps,
worst gap 50–59 ms. This is the working replacement for `ui_theme` (which stalls video, #343). It needs a
runtime setter (§4); today only the session-start value is sent.

## 4. Recommended "apply now" design

TBD (after measurements).
