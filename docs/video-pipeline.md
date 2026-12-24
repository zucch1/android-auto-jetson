# Video profiles and pipeline options

The receiver offers an ordered list; the phone selects an announced
configuration index. The **provisional default** remains
**1280x720@30 H.264, then 800x480@30 H.264**. It is defined in the single return
statement of `aa::config::default_video_profiles()`; changing the default after
benchmarking is a one-line configuration change. The packaged supervisor puts
**1920x1080@60 H.264** first when its control API choices are `automatic` and the
registered display reports zero-copy support, or when the path is `nvdec_cpu` and the
display reports that it can run it
([automatic video](INTEGRATION-CONTRACT.md#automatic-video)). No resolution or rate is
rejected for performance reasons.

```
aa-wired-receiver --port PORT --decoder software --video-profiles 2560x1440@60:h265,1920x1080@60:h265,1280x720@30:h264
aa-wireless-receiver --store-dir DIR --phone-id N --video-profiles 1920x1080@60:h264,1280x720@30:h264
aa-dummy-display --decoder software --presentation cpu --media-thread gui --video-profiles 2560x1440@60:h265,1920x1080@60:h265,1280x720@30:h264
```

The reference display can start before the receiver and stays open across
receiver restarts. It shows `unavailable` while disconnected. After it
re-registers, press F5 to request projection, or use `--test-only-autostart`
to request projection after every attachment.

`--video-profiles` accepts comma-separated `WIDTHxHEIGHT@FPS:CODEC`, without
spaces. Both receivers parse it with the same `aa::config` helper, so a wireless
service offer names the profiles it was configured with. Every video combination
in the vendored protocol is valid:

| Axis | Protocol values |
| --- | --- |
| Landscape | 800x480, 1280x720, 1920x1080, 2560x1440, 3840x2160 |
| Portrait | 720x1280, 1080x1920, 1440x2560, 2160x3840 |
| Frame rate | 30, 60 |
| Codec | h264, h265, vp9, av1 |

All 72 combinations can be written, and all but the refused ones below can be
offered, in caller preference order. Empty lists,
duplicates, unknown protocol values and trailing commas are refused. The
receiver validates protocol shape and decoder availability, **not throughput**.

One combination is never offered: phones refuse H.264 at 2560x1440 and above,
in either orientation (#405; the A26 logs `VideoCodecResolutionType 4 is not
allowed for the codec type 3`). Both receivers drop such entries after parsing
and log `{"event":"video_profile_dropped","profile":"2560x1440@60:h264","reason":"h264_resolution_refused"}`
for each. Offer H.265 at those sizes instead. Dropping never changes the
`--screen-*` basis: if the refused entry is the first one and `--screen-*`
pixel values are given (in its pixels), startup fails (exit 2) and asks for the
profile they describe to be listed first. Without `--exact-video-profiles`
the 1280x720@30 fallback is still appended. An `--exact-video-profiles` list
that only held such entries is a usage error (exit 2), because the phone would
otherwise reconnect in a loop with no video. The control API (#221) can only
choose profiles that are left after this, and a saved H.264 1440p choice shows
as `available=false` with the refusal as its reason.
`--screen-*` pixel quantities are in the first offered profile's pixels and
scale per axis for every fallback, as in #103. Panel density and non-pixel
properties remain unchanged.

READY announces every index compatible with the channel's SETUP codec. START
must select an index actually announced by that channel; audio still announces
only index zero. An unannounced index is a protocol error. A duplicate START
cannot silently change profile within the same session. Configured 1080p,
1440p, 4K, portrait and 60 fps profiles use the same acceptance path as 720p30.

The chosen profile travels with media delivery and across the video socket.
Before submitting the first access unit, the display configures its decoder
with the selected resolution, fps and codec. Decoded dimensions drive image
size/aspect ratio; fps drives decoder duration and presentation telemetry.
Touch retains the receiver's registered viewport coordinate space. A
`video_profile` qualification record carries width, height, fps and codec once
when media begins for a session. This is negotiation, not a physical panel
refresh or scanout measurement. When the phone selects any profile other than
the first one offered, the receiver also logs
`{"event":"video_profile_downgraded","requested":"…","selected":"…"}` once per
selection, so a fallback is never silent. On the packaged supervisor the same
case reads `profile.cause=phone_selected_alternate` in `GetVideoSettings`.

## Runtime codec discovery

Use the same `--decoder software|hardware|auto` and offered profile list on the
wired receiver (`aa-wired-receiver`) and display (`aa-dummy-display`);
`aa-wireless-receiver` does not expose `--decoder` or `--list-video-capabilities`.
The wired receiver checks the decoder admission policy locally before announcing
anything. The display checks its configured list at startup
and probes the actual selected codec again when opening a decode session.
`auto` uses an installed usable hardware path, otherwise software. Explicit
hardware never silently downgrades to software.

| Codec | Parser | Software candidates, preferred first | Hardware |
| --- | --- | --- | --- |
| H.264 | h264parse | openh264dec, avdec_h264 | nvv4l2decoder |
| H.265 | h265parse | avdec_h265 | nvv4l2decoder |
| VP9 | vp9parse | vp9dec, avdec_vp9 | nvv4l2decoder |
| AV1 | av1parse | dav1ddec, av1dec | nvv4l2decoder |

The existing H.264 automatic probe also knows desktop `nvh264dec`; explicit
Jetson hardware admission requires `nvv4l2decoder`. Factory presence is checked
at runtime, decoder sink caps must accept the requested codec, and the existing
probe checks READY viability. The NVMM output path additionally requires
`nvvidconv`. All paths require appsrc, the codec parser, videoconvert and
appsink. Missing paths return `channel_decode_unavailable` with the codec,
missing elements and detection causes. There is no hard-coded ban on H.265,
VP9 or AV1. Installed software paths use the matching parser and encoded caps.

Inspect the host without starting a session or opening a GUI:

```
aa-wired-receiver --list-video-capabilities
aa-dummy-display --list-video-capabilities
gst-inspect-1.0 nvv4l2decoder
gst-inspect-1.0 avdec_h265
```

The listing emits one JSON record per codec, with parser-path, software and
hardware availability plus installed/usable decoder elements. Availability
says nothing about sustainable resolution or frame rate. VP9 uncompressed
headers and AV1 low-overhead OBU headers identify recovery frames; H.264 uses
IDR NALs and H.265 uses IRAP NALs. Header detection follows the
[WebM VP9 specification](https://downloads.webmproject.org/docs/vp9/vp9-bitstream_superframe-and-uncompressed-header_v1.0.pdf)
and [AV1 specification](https://aomediacodec.github.io/av1-spec/av1-spec.pdf).

## Pipeline options and capability matrix

The provisional display default is **software + cpu + gui**. The three axes
live in one validated `PipelineOptions` structure:

| Axis | Values | Status |
| --- | --- | --- |
| `--decoder` | software, hardware, auto | Runtime element/caps admission; existing decoder adapter |
| `--presentation` | cpu, gpu, zerocopy | CPU implemented. GPU and zero copy run only through `--video-path=gpu_upload` and `--video-path=gpu_zero_copy` |
| `--media-thread` | gui, worker | GUI implemented; worker follows in a later PR |
| `--decode-worker` | flag | Opt into a dedicated backend owner for CPU presentation |

On this laptop without NVIDIA, hardware, GPU and zero-copy return a clear
“not available on this host” error naming `nvv4l2decoder`. On a host with the
NVIDIA decoder, the legacy `--presentation gpu` or `zerocopy` without the matching
`--video-path` is still refused as “not yet implemented”, and the legacy zerocopy
flags also need an explicit hardware decoder. The supported routes are chosen with
`--video-path` ([GPU video](gpu-video.md)). `--video-path=gpu_zero_copy` sets its
own decoder and presentation and does not use the GStreamer `nvv4l2decoder`
element; the zero-copy setup admits it instead, with its own build, runtime
and layout checks that refuse with a typed cause. Worker pulling is “not yet implemented”.
Unsupported selections never silently downgrade.
The pre-existing NVIDIA-to-system-memory adapter is reused, with no new
hardware implementation or Jetson qualification claimed here.

With `--decode-worker`, the decode helper owns the CPU-output backend on a
dedicated thread. Its frame and completion callbacks still run on the caller of
`pump()`, which is the GUI thread in the reference display. The default is
synchronous execution. This flag is independent of `--media-thread`, which
selects where the display pipeline is driven. When `--video-path` is available,
the option applies to the CPU-output paths `software` and `nvdec_cpu`.

`--decoder-backend` retains its original lazy semantics: software/nvidia/
automatic select the existing DecodeHelper policies only when projection
starts, so idle startup can still succeed without the requested decoder.
It shares the options structure and presentation/thread validation. The new
`--decoder` performs early admission. Legacy NVIDIA never silently falls back;
legacy automatic may. The default decoder is now explicitly software.

`--check-pipeline` checks availability and exits before bus/socket attachment.
Run the small matrix on a private session bus:

```
dbus-run-session -- python3 -B tools/dummy-display/pipeline_matrix.py --display build/host-dev/aa-dummy-display
```

It probes all 18 combinations, starts and cleanly quits each available display,
and writes JSON records plus exact ran/unavailable/failed totals. The laptop
runs software/cpu/gui and auto/cpu/gui; the remaining 16 are unavailable.
This is a startup smoke matrix, not a decode or performance benchmark. The
consumer suite separately decodes synthetic H.265, VP9 and AV1 single-frame
fixtures whenever their software elements are available.

### Reference display video paths

Use `aa-dummy-display --video-path=software|nvdec_cpu|gpu_upload|automatic` to select a
presentation path. `gpu_upload` uses the NVIDIA decoder and decode worker with three
8-bit I420 plane uploads to the Qt Quick OpenGL RHI. `automatic` retains CPU presentation
and chooses the decoder with the existing policy. The legacy `--decoder-backend` flag
works as before when `--video-path` is absent. An incompatible combination is a usage
error. `gpu_blit` is reserved and refused.

`gpu_zero_copy` ([docs/gpu-video.md](gpu-video.md)) samples the Jetson decoder's own
buffers through V4L2 and EGL dma-buf import. The control API's
`automatic` path chooses it when this display reports it usable, and the packaged receiver
then offers the phone 1080p60 first
([automatic video](INTEGRATION-CONTRACT.md#automatic-video)). `--video-path=automatic` does
not choose it. It exists
only in builds configured with `-DAA_ENABLE_GPU_V4L2=ON`, needs EGL on X11, and refuses
any platform or layout without an owner-approved allowlist entry. The shipped allowlist
holds 8 approved entries for one exact Orin Nano L4T R39.2.2 platform
([docs/gpu-video.md](gpu-video.md), section 3). For hardware testing only, `--gpu-qualification-allowlist=FILE` uses an operator's provisional entries.

## IPC compatibility

Legacy senders retain the byte-identical version 1, 56-byte data header with a
zero reserved word. Profile-bearing access units use data version 2 with the
same header size: offset 52 holds a big-endian word `resolution << 16 | fps << 8
| codec`. Resolution IDs are the vendored enum order 1–9 (the table above);
codec IDs are 3 (H.264), 5 (VP9), 6 (AV1), 7 (H.265). All fragments must carry
identical metadata. Invalid values and inconsistent fragments are rejected.
The limits handshake stays version 1. Upgrade receiver and display together:
older displays reject version 2. Legacy producers without metadata retain
DisplayConfig caps. Protocol validity and observed output-dimension validation
remain enforced; the old 720p30-only decoder guard is removed.

## Video IDR recovery

When video frames are dropped (`backpressure`, `waiting_idr`, `no_consumer` before
first attachment, consumer disconnect/reattach, or decoder `awaiting_idr`), the
pipeline suppresses non-IDR access units until a fresh IDR arrives and requests a
keyframe from the phone while projecting:

- `--idr-recovery auto|nudge|transition` (default `auto`) configures the wired
  and wireless receivers' recovery step policy:
  - `auto`: sends an unchanged projected `VideoFocusNotification` (`unsolicited=true`)
    as the first cheap nudge (rate-limited at `kIdrRequestMinInterval = 250 ms`),
    and escalates to an ordered focus transition (`native` followed by the prior
    projected mode, `projected` or `projected_no_input_focus`) if no IDR arrives
    within `kIdrEscalationDelay` (`1000 ms`) or `kIdrEscalationMaxNudges` (`3` nudges).
    After a wireless video start the earliest transition is `kIdrStartupEscalationDelay`
    (`1500 ms`) later; until then it only nudges. Further starts without a keyframe do not
    extend that. The A26's first keyframe can come just as the third nudge is used up, and a
    transition then probably restarts its video (#260; not proved). The transition follows the focus-toggle workaround documented in
    `aa-proxy/aa-proxy-rs@2af9270` (#142).
  - `nudge`: only sends projected `VideoFocusNotification` nudges.
  - `transition`: performs the ordered `native` -> prior focus transition directly,
    bounded by `kIdrTransitionCooldown` (`5000 ms`).
- Escalation emits `idr_escalated` naming `step` (`focus_transition`). Focus
  transitions are rate-limited by `kIdrTransitionCooldown` (`5000 ms`), and both
  per-request and transition cooldown timestamps persist across episode
  boundaries so rapid IDR/drop cycles or interleaved D-Bus `RequestIdrRecovery`
  calls cannot burst focus notifications.
- Late consumer attachment arms recovery if frames arrived before the first
  consumer connected (or after `kIdrStartupGrace = 1000 ms` waiting for an initial
  IDR on either endpoint).
- `idr_recovered` reports both `episode_requests` and lifetime `total_requests`.
  Endpoint `latency_ms` differs intentionally by endpoint:
  - `source: "producer"`: time from entering wait (`begin_wait()`) until the
    producer dispatches the recovery IDR onto the IPC socket (`SendStatus::sent`).
  - `source: "consumer"`: time from entering wait (`begin_wait()`) until the
    display decoder exits `awaiting_idr` and socket resync clears.

## Video IPC socket buffer sizing

`VideoProducer::configure_send_buffer()` and
`VideoConsumer::configure_receive_buffer()` request a profile-scaled buffer target
from `recommended_socket_buffer_bytes()` (`256 KiB`–`4 MiB`) using `setsockopt`
without mutating sysctls or using `SO_SNDBUFFORCE`. On Linux/Jetson kernels with
stock sysctls (`net.core.wmem_max = net.core.rmem_max = 212992`), the kernel
clamps the requested option above at `wmem_max`/`rmem_max` and floors the
doubled accounting value below at `SOCK_MIN_SNDBUF`/`SOCK_MIN_RCVBUF`:
`getsockopt()` returns the authoritative `granted_raw_bytes` kernel option value
(`max(2 * min(requested, sysctl_max), SOCK_MIN_*)`, e.g., `425984` when capped at
`212992`), while `granted_bytes` reports the normalized Linux option value
(`granted_raw_bytes / 2`, e.g., `212992`). Because `getsockopt()` returns the
unchanged socket option even when `setsockopt()` fails, `granted_bytes` only
reflects the applied grant when `setsockopt_errno == 0 && getsockopt_errno == 0`,
and `granted_raw_bytes` plus the errno fields remain authoritative. In addition,
`SO_RCVBUF` has no queueing effect on `AF_UNIX` `SOCK_SEQPACKET` beyond the sender
buffer. Whenever `short_grant()` (`setsockopt_errno == 0 && getsockopt_errno == 0
&& granted_bytes < requested_bytes`) or a socket option error occurs,
`video_socket_buffer` records the raw and normalized option counts alongside a
non-fatal `video_socket_buffer_warning` event. Extra IPC burst headroom above
`212992` bytes is not available on stock sysctls and requires an explicit
administrator setting such as `net.core.wmem_max=4194304` (4 MiB).

## Transient backpressure hold

When a large IDR keyframe (e.g., ~214 KB at 1440p60 H.265) fills a short-granted
`212992`-byte kernel `SO_SNDBUF`, the next P-frame ~4 ms later can hit
`EAGAIN`/`EWOULDBLOCK` before the display consumer completes its 5 ms pump /
~28 ms Jetson paint cycle. Immediately dropping that P-frame into `waiting_idr`
forces a periodic IDR recovery loop even though the socket drains momentarily.

Both wired and wireless receivers share `aa::wired_receiver::VideoOutlet`, which
holds whole access units in a strictly bounded FIFO pending queue via non-dropping
`VideoProducer::try_send_access_unit()` (resuming mid-AU fragment index if `EAGAIN`
occurs mid-AU without breaking `VideoReassembler`'s monotonic sequence contract):

- **Bounds (`aa::ipc::recommended_backpressure_budget`)**:
  - **Age (`max_age`)**: `clamp(ceil(2000 / fps), 50 ms, 100 ms)` — `50 ms` at 60 fps,
    `67 ms` at 30 fps, capped at `100 ms` (owner-approved hold window; unchanged).
    This rides out one display pump + paint jitter window while keeping worst-case
    queueing bounded before escalating to keyframe recovery.
  - **Bytes (`max_bytes`, multi-AU queue policy)**: scaled by frame pixel count
    (`width * height`, independent of orientation and frame rate):
    - unknown / `<= 800x480` (480p): `256 KiB` (`262,144 B`) — policy tier (no fixture-backed keyframe sizing)
    - `<= 1280x720` / `720x1280` (720p): `512 KiB` (`524,288 B`) — policy tier (no fixture-backed keyframe sizing)
    - `<= 1920x1080` / `1080x1920` (1080p, 30 or 60 fps): `1,024 KiB` (`1,048,576 B`) — margin over the `728 KiB` §13 fixture floor
    - `<= 2560x1440` / `1440x2560` (1440p, 30 or 60 fps): `1,536 KiB` (`1,572,864 B`) — margin over the `863 KiB` §13 fixture floor
    - `> 2560x1440` (`3840x2160` / `2160x3840`, 4K, 30 or 60 fps): `2,048 KiB` (`2,097,152 B`) — policy tier (no fixture-backed keyframe sizing; not required for single-AU admission)
  - **Single-AU admission & above-tier follow-up**: when `pending_queue_` is
    empty, `VideoOutlet` admits one valid AU up to the negotiated
    `max_access_unit_bytes` (`<= kMaxAccessUnitBytes = 4 MiB`) if it hits
    `EAGAIN`, rather than dropping a valid large keyframe solely because it met
    a full socket. If that admitted AU exceeds `budget.max_bytes` and an AU of
    the active stream epoch arrives while it is still draining within `max_age`
    (even when the draining AU is an older stream's, after a warm restart),
    the admitted AU keeps its `max_age` window to complete: the incoming picture
    is dropped and counted once (`backpressure`), an IDR is requested, and
    epoch-bound resync (`waiting_idr`) is armed once that in-flight AU finishes
    sending so subsequent dependent frames are suppressed. Stale-epoch releases
    never arm resync or request recovery for a newer stream, and deferred resync
    is cleared on any stream boundary, reset, consumer replacement, expiry, or
    `dropped_waiting_idr` drain. For in-tier multi-AU holds (`pending_bytes_ <=
    budget.max_bytes`), exceeding `budget.max_bytes` or `max_age` overflows the
    pending and delayed queues as before.
  - **Over-cap AUs (`> negotiated max_access_unit_bytes`)**: checked before
    advancing the local frame counter or copying the payload. On an idle
    producer (`pending_queue_` empty — including when a pending AU expires
    during the pre-check drain attempt), `deliver_locked` returns
    `transport_oversize_frame` without an AAP data ACK, matching `main`. While
    an AU remains pending after the drain attempt, `VideoOutlet` emits
    `video_oversize_access_unit` (`code: "transport_oversize_frame"`), counts
    the rejected AU once, retires the pending queue and whole presentation hold
    (`delayed_`, matching `main`'s byte-overflow behavior) into `waiting_idr`,
    and requests a recovery key without failing the phone session or suppressing
    the AAP `AvSinkAck`.
  - **Pending payload bound and exclusions**: `VideoOutlet::pending_queue_`
    retains at most `max(budget.max_bytes, negotiated max_access_unit_bytes) <=
    4 MiB` of AU payload bytes (at most `1` AU when above `budget.max_bytes`,
    for at most `max_age`). This is a **pending AU payload budget**, not a total
    process or userspace memory bound: it excludes the incoming AU copy during
    delivery, original AV/media storage, `VideoOutlet::delayed_` (separately
    bounded at `64` units / `32 MiB`, which may also hold an AU before cap
    validation), `VideoConsumer`'s single `VideoReassembler` slot (`<= 4 MiB`),
    the two `16,440 B` datagram scratch buffers, `std::vector` capacity /
    allocator overhead / deque nodes, and kernel socket buffers.
- **Stream-epoch fencing (#259)**: `VideoOutlet` attaches a monotonic
  `stream_epoch_` to every held (`delayed_`) and pending (`pending_queue_`) AU.
  `stream_epoch_` advances on `request_startup_idr()`, on any
  `profile`/`session`/`generation` change seen at ingress in `on_message()`
  **before** releasing any due older AU, and on `reset()`. Coordinator episode
  state, failure backoff, and phone-wide cooldowns are unchanged at stream
  boundaries (matching `main`); `stream_epoch_` gates held-key suppression in
  `keyframe_held_locked()`, dispatch recovery credit, and deferred above-tier
  resync. Older-epoch AUs never suppress requests or credit recovery when
  dispatched or drained; current-stream keyframes (including warm same-profile
  restarts where headers crossed earlier) still close the wait on dispatch.

### Large access units and replay profile (#85 PR 3)

Existing wire framing (`56`-byte header, `16 KiB` `kMaxDatagramPayload`,
`256 KiB` nominal `kSocketBudgetBytes`, `4 MiB` `kMaxAccessUnitBytes`) is
unchanged.

| Profile class (landscape or portrait, 30 or 60 fps) | Multi-AU queue policy (`max_bytes`) | Measured PR 3 fixture coverage | Single-AU admission cap | Hold window (`max_age`) |
| --- | --- | --- | --- | --- |
| `800x480` (480p) / no profile | `256 KiB` | Policy tier only (not fixture-sized) | Negotiated `max_access_unit_bytes` (`<= 4 MiB`) | `67 ms` @ 30 fps, `50 ms` @ 60 fps |
| `1280x720`, `720x1280` (720p) | `512 KiB` | Policy tier only (not fixture-sized) | Negotiated `max_access_unit_bytes` (`<= 4 MiB`) | `67 ms` @ 30 fps, `50 ms` @ 60 fps |
| `1920x1080`, `1080x1920` (1080p) | `1,024 KiB` (`1 MiB`) | `600 KiB`, `728 KiB` (H.264), `1.5 MiB` custom boundary | Negotiated `max_access_unit_bytes` (`<= 4 MiB`) | `67 ms` @ 30 fps, `50 ms` @ 60 fps |
| `2560x1440`, `1440x2560` (1440p) | `1,536 KiB` (`1.5 MiB`) | `600 KiB`, `863 KiB` (H.265), `4 MiB` wire boundary | Negotiated `max_access_unit_bytes` (`<= 4 MiB`) | `67 ms` @ 30 fps, `50 ms` @ 60 fps |
| `3840x2160`, `2160x3840` (4K) | `2,048 KiB` (`2 MiB`) | Policy tier only (not fixture-sized) | Negotiated `max_access_unit_bytes` (`<= 4 MiB`) | `67 ms` @ 30 fps, `50 ms` @ 60 fps |

- **Replay profile**: deterministic host IPC harness over the real `VideoOutlet`,
  `VideoProducer`, and `VideoConsumer` (`tests/wired_e2e/video_outlet_test.cpp`,
  `tests/video_socket/large_au_fixture.hpp`). After `VideoOutlet` applies its
  profile socket sizing, the harness reapplies and reads back a `64 KiB`
  `SO_SNDBUF` request (`getsockopt` verified `< 600 KiB`), asserts real-kernel
  `EAGAIN` separately from injected pre-fragment-0 and mid-AU `EAGAIN`s, and
  steps a fake steady clock. Real 1-frame Annex-B base keyframes
  (`tests/fixtures/media/h264_1080p60_gray_1f.h264`,
  `h265_1440p60_gray_1f.hevc`) are padded at runtime with spec-compliant Filler
  Data NAL units (H.264 type `12` / H.265 type `38`), verified by Annex-B
  parsing and software `DecodeHelper` decode (`tests/consumer/consumer_decode_test.cpp`).
  Covers byte-identical in-order delivery within `50 ms`, above-tier boundary +
  dependent-frame resync, over-limit rejection (idle typed error and blocked
  real-`AvSink` recovery with AAP `AvSinkAck`), `50 ms` fragment expiry and
  resync on the next eligible large key, repeated recovery keys, mid-AU
  disconnect after a real prefix crosses IPC + reconnect, four-codec startup
  through real `AvSink` at `0 ms` and `120 ms` hold, and #259 stream-epoch
  fencing across wireless starts and wired metadata transitions.
- **Draining**: Held frames flush in strict FIFO order on the next incoming AU
  (`VideoOutlet::on_message`) and periodically via `VideoOutlet::service_pending()`
  under the existing outbound-message and `idr_dispatching` guards. On wired USB,
  `receive_with_audio()` bounds `poll_transport()` to `5 ms` while frames are
  held. On wireless TCP, `TcpTransport::poll_receive()` is intentionally
  unsupported so `WirelessLink::poll()` still runs blocking `poll_transport()`,
  which services `Runtime::checkpoint()` in `25 ms` `TcpIo` slices when TCP is
  idle (`Runtime.hpp` also shortens its outer sleep to `5 ms` on non-blocked
  turns); accordingly, when TCP is quiet during a hold, drain/expiry on wireless
  can overshoot the nominal `max_age` by up to one `~25 ms` slice (still
  strictly finite).
- **Overflow & reset**: Exceeding either `max_age` or `max_bytes` drops all held AUs
  (and the overflowing AU if any), logs `video_dropped` with `reason: "backpressure"`,
  enters `waiting_idr` (`enter_waiting_idr_on_backpressure()`), and triggers IDR
  recovery identically to the prior drop-and-report policy. Consumer disconnect,
  consumer replacement (`install`), stream profile/session/generation change, session
  `reset()`, and `close()` clear the pending queue immediately (without emitting
  `video_backpressure_released`), account for discarded held AUs, and force
  `waiting_idr` on any retained producer regardless of whether any fragment of the
  held AU escaped.
- **Telemetry**: Emits `video_backpressure_held` (`held_units`, `held_bytes`,
  `age_ms`, `max_bytes`, `max_age_ms`) on entering a hold episode and
  `video_backpressure_released` (`held_units`, `held_bytes`, `age_ms`) once the
  held queue drains onto the socket. Real overflows still emit `video_dropped`
  (`reason: "backpressure"`).

## Following PRs and qualification

1. Implement/optimize and qualify the Jetson hardware decode path.
2. Implement media pulling on a worker with explicit lifetime and GUI delivery.
3. GPU YUV texture presentation: landed as `--video-path=gpu_upload` (#279).
4. Zero copy: route A landed as `--video-path=gpu_zero_copy` (#295, #302, #303)
   with 8 owner-approved layout entries (#319). See [GPU video](gpu-video.md).
5. Benchmark every available combination at every configured profile through
   the existing 1800 s and 7200 s stages (the 60 s stage is retired; a
   same-phone drive smoke gates them): the
   [signed A/V contract](qualification/wired-perf-runbook.md#signed-av-contract)
   (p99 of |skew| <=50 ms among its limits), audio latency
   <=200 ms on wired (wireless uses <=300 ms max write lateness, zero lost
   audio, and pro-rata playout underruns per #417 / `tools/perf/aa_audio_gate.py`),
   receiver CPU <=50% of one core, RSS <=250 MB and growth <10%, zero
   crashes, and strict all-zone thermal coverage. Record copy/upload costs,
   frame loss and per-thread load. Decode p95 remains informational. Choose the
   documented default from those results, rather than rejecting profiles in
   validation because they may be expensive.

Qt `frameSwapped` means queued for presentation, not measured scanout. Phone
codec/profile support, hardware decode and sustained high-resolution throughput
still require on-target qualification.
