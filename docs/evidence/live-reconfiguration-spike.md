# Live reconfiguration spike (#221)

Status: complete (2026-12-09). Runs A, A2 and B2 on the wired A26. All restore checks passed (§5).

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
| Density, real density, pixel aspect | **via reconnect** (SDU ignored) | controlled session restart | 3.9–4.3 s blackout (1 of 7: 10.8 s); density 240 applied | §3.2, §3.3, runB2 |
| Stream width/height margins, resolution, frame rate, codec | **via reconnect** | controlled session restart (profile offer is fixed per wired worker) | same: ~4 s; 800×480 selected after restart | §3.3, runB2 |
| Video path (software / nvdec_cpu / gpu_zero_copy) | **yes, display-local** (needs a forced IDR) | decoder reopen at the next IDR, IDR forced by a focus transition | 0.7–1.6 s paint gap; one failure: `nvdec_cpu` after zero copy → `decode_failed` | §3.4, runB2 |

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
`runB-20261209T064515` (cut short) and `runB2-20261209T080116` (supervisor: path switch, restarts). Paint gaps come from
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

Path measured: the packaged supervisor (`aa-wireless-receiver --pairing-only`, under `digest_wrap.sh`, wireless
transport disabled and verified), driven by the registered reference display: `StopProjection`, then
`StartProjection` 0.3 s later. Each restart ends the wired worker's phone session, and the supervisor spawns a **new**
`aa-wired-receiver` with the current profile offer and screen arguments. That is why profile and density take effect
here, while a session's offer never changes.

| Restart | disconnected | discovering (phone back in AOA) | session active | first video | **blackout (last old paint → first new paint)** | Applied |
|---|---|---|---|---|---|---|
| same profile 720p | +18 ms | +2.7 s | +3.4 s | +3.86 s | **3.93 s** | — |
| same profile (repeat) | +26 ms | +10.0 s | +10.2 s | +10.7 s | **10.77 s** (outlier: phone took 10 s to re-enumerate) | — |
| same profile (repeat) | +63 ms | +2.9 s | +3.5 s | +3.84 s | **3.89 s** | — |
| same profile (repeat) | +60 ms | +2.5 s | +3.4 s | +3.95 s | **4.01 s** | — |
| profile → 800×480 | +22 ms | +2.6 s | +3.4 s | +3.87 s | **3.93 s** | phone selected 800×480 |
| density 160 → 240 | +14 ms | +3.3 s | +3.7 s | +4.21 s | **4.26 s** | UI re-laid out at 240 dpi |
| density 240 → 160 | +52 ms | +2.9 s | +3.5 s | +3.88 s | **3.94 s** | back to 160 |

(All times from the restart request. "Repeat" rows were also meant as profile changes, but the dialog had not
saved the setting; they are valid same-profile restarts.)

- **Cost:** about 4 s of no picture (6 of 7 between 3.89 and 4.26 s), dominated by the phone's USB re-enumeration into
  accessory mode (2.5–3.3 s). The new profile and the new density cost the same as an unchanged one.
- **Trust:** no re-approval and no pairing prompt in 8 sessions. Trust store and HU credential hashes were unchanged
  at the end of the run.
- **Audio and focus:** every new session set up audio again (8 sessions, 8 `audio_playout_anchor`, audio writes
  continuing). Video focus came back as projected each time, and touch worked after the restarts.
- **Phone meanwhile:** not captured. adb disappears while the phone switches its USB into accessory mode, so a phone
  screenshot during the restart came back empty every time. The receiver side shows the link down
  (`disconnected`) for the whole ~2.5–3.3 s window, so the phone is not projecting during it.
- **Display:** the display stays registered and shows its own idle state until the new stream's first frame.

### 3.4 Video path switch live (question 4) — **yes, display-local, if the IDR is forced**

The display closes its decoder at the next IDR and opens one on the new path, inside the same projection and the
same phone session (test-only `path P` command). There is no StopProjection and no receiver change.

The catch is the IDR. The A26 **ignores the receiver's first, plain IDR nudge** (a repeated projected-focus
notification). It sends an IDR only after the escalated native→projected focus transition. The receiver escalates
on a later request in the same episode, and only when that request is not too close to the first: 0.4 s apart did
not escalate, 1.5 s apart did. While no IDR arrives, the old decoder keeps painting, so the request just waits;
first-try waits of 10–29 s were seen.

Forced escalation (second request 1.5 s after the first), runB2:

| Switch | Paint gap at the reopen |
|---|---|
| software → gpu_zero_copy | 0.71 s |
| software → nvdec_cpu | 1.57 s |
| nvdec_cpu → gpu_zero_copy | 1.08 s |
| gpu_zero_copy → software | 0.73 s, 0.76 s |
| gpu_zero_copy → software → **nvdec_cpu** | **failed**: `decode_failed`, nothing painted for 9.4 s until the next switch |

The 0.7 s floor is the focus-transition blackout itself (Run A2 measured 725 ms for a bare focus cycle). Each IDR
arrived about 0.75 s after the focus transition. The `nvdec_cpu` failure after a zero-copy session in the same
display process needs a follow-up before a live switch ships. Until then, a live switch into `nvdec_cpu` after
zero copy has run should fall back to the next projection start.

### 3.5 Night mode (question 5) — **yes**

The sensor-channel `NightModeData` (sensor type 10) switches the A26 live. Maps turned to its night style
within 4 s and back to day on `night 0`, twice. There is no phone reply, and video is unaffected: 30 fps,
worst gap 50–59 ms. This is the working replacement for `ui_theme` (which stalls video, #343). It needs a
runtime setter (§4); today only the session-start value is sent.

## 4. Recommended "apply now" design

1. **Every option reports when it takes effect.** Extend the existing `takes_effect` field (today always
   `next_session` in `ListVideoOptions`) to every settable option, with one of:
   - `live`: applied in the current session with no picture loss: content margins, content insets, stable
     insets, day/night.
   - `live_gap`: applied in the current session with a short picture gap: video path (about 0.7–1.6 s).
   - `reconnect`: needs a new phone session: density, real density, pixel aspect, stream width/height margins,
     profile (resolution, frame rate, codec), and the margins/insets *as advertised at session start*.
2. **Setters take an apply mode:** `apply = "next_session" | "now"` (default `next_session`, which is today's
   behaviour and backwards compatible).
   - `live` options always apply now.
     - Insets go in a 0x8009 UpdateUiConfig carrying only the changed fields, since the phone merges. The
       receiver confirms from the 0x800A echo, as content margins do (#340).
     - Day/night is a new runtime setter that drives the night-mode sensor. Retire `ui_theme`, which stalls video
       (#343); a dark/light preference maps to the sensor.
   - `live_gap` (video path) with `now`: the display reopens its decoder at the next IDR. The request must use the
     **focus-transition** IDR straight away (the A26 ignores the plain nudge), so the gap is about 0.7–1 s rather
     than seconds. Fall back to the next projection start for the `nvdec_cpu`-after-zero-copy case until it is fixed.
   - `reconnect` options with `now`: the receiver performs a **controlled session restart**. It ends the wired
     worker's phone session and starts a new worker with the new description, without asking the consumer to
     Stop/Start. Cost: about 4 s blackout (outlier 11 s), no re-approval, audio and focus recover.
3. **Batch reconnect-class changes into one restart.** A display-description setter (#351) should accept every
   reconnect-class field in one call. A consumer that changes density, margins and profile together then pays one
   ~4 s restart, not three.
4. **Report the outcome:** each `now` returns an outcome token (`applied`, `restarting`, `refused:<reason>`), and
   a signal reports when the new session is projecting with the new values (`SettingsApplied`, or reuse
   `StateChanged` with the projection/session id).
5. **Keep the guards:** the pane floor (#344/#349) applies to live margins and insets, and the receiver
   rate-limits `now` restarts, for example one in flight at a time. A changed value on the way to the phone is never
   sent twice.

## 5. Restore checks

- **runA (part 1):** the harness was killed mid-cleanup by a tool time limit. It was restored by hand and verified:
  trust store byte-identical to its backup, HU credential untouched (mtime 2026-10-16), null sink gone, phone mtp
  with stay-awake, flag and backup removed.
- **runA2:** cleaned up by itself: trust store and HU credential unchanged, null sink removed, phone mtp, flag
  removed.
- **runB:** was signalled when the agent session was cut off; its own cleanup completed: digest restored
  (same as backup), `aa-system-helper` active, trust store and HU credential unchanged, video-settings removed, null
  sink removed, phone mtp.
- **runB2:** clean close: the same checks all passed, and phone stay-awake was confirmed
  (`mStayOnWhilePluggedInSetting=2`).
- **Runs launched after runA** used `setsid nohup` with hard slot and hold deadlines, so cleanup survives the agent
  dying.
- **Throughout:** wired only. Wireless transport was disabled and verified before every supervisor projection.
  No hostapd/wpa/nmcli/iw/rfkill or Bluetooth actions. Audio went only to the private null sink. Screenshots stay
  in mode-700 directories and are not uploaded.
