# GPU video: hardware decode, GPU presentation and zero copy (#85)

Design contract for the GPU video path, PR 1 of 10 in #85. Nothing in it is implemented yet. PRs 2-10 build
against it, and changing a rule means editing this file in the same PR.

Every statement carries a tag:

- **[M]** measured on the bench Jetson (Orin Nano Super, L4T R39.2.2, GStreamer 1.24.2), or read from this
  repository's code or the installed packages. Sources: the dependency probe of 2026-11-29
  (`~/aa-research/issue85-probe-2026-11-29/`, raw output and build inputs, outside the repository) and the
  feasibility spike of 2026-11-28 (`~/aa-research/issue85-spike-2026-11-28.md`, with the corrections recorded on #85).
- **[P]** proposed. It becomes the rule once this file lands.

A heading tagged [P] or [M] applies to the whole section unless a line says otherwise.

## 1. What the probe and the spike showed [M]

| Route from the decoder to EGL | Build inputs | Pixels (known frames vs. software decode) | In-stream size change |
|---|---|---|---|
| GStreamer element that yields DMABuf or GL memory from NVMM | — | none exists | — |
| GStreamer `nvv4l2decoder` → NVMM sample → descriptor read with the installed NVIDIA header, **no** NvBufSurface call, **no** `libnvbufsurface` link ("field-only") | proprietary header at compile time | correct | **hangs** inside `nvv4l2decoder` |
| Stateful V4L2 through libv4l2's public API, capture MMAP + `VIDIOC_EXPBUF`, Linux UAPI headers only ("V4L2") | none from NVIDIA | correct with the block-linear modifier the probe found | handled (reallocate on the same device) |
| Link `libnvbufsurface` and call it (the spike) | proprietary header and library | not pixel-checked in the spike | not tested |

- GStreamer: `nvv4l2decoder` emits only `video/x-raw(memory:NVMM)`. Each buffer is a 72-byte `V4l2Memory`, the
  NVIDIA descriptor, and is neither DMABuf nor fd memory. `nvvidconv` cannot output `memory:DMABuf`. `glupload`
  does not accept NVMM; GL memory is reachable only through a system-memory copy plus a PBO upload.
- `/dev/v4l2-nvdec` is char device 1:3 (`/dev/null`). Plain `open()` works, but `ioctl()` returns ENOTTY. The V4L2
  API lives in user space: `libv4l2.so.0` is NVIDIA's LGPL-2.1 build of v4l-utils' libv4l2 (source published), and
  it `dlopen`s NVIDIA's proprietary decoder plugin. A binary that calls `v4l2_open`/`v4l2_ioctl` links only libv4l2.
- V4L2 facts:
  - `v4l2_mmap` of the bitstream buffers fails (ENODEV); `VIDIOC_EXPBUF` plus a plain `mmap` of the dmabuf works.
  - `EXPBUF` returns **one fd for both planes**. QUERYBUF's plane-1 `mem_offset` equals the plane offset in that dmabuf.
  - Neither layout nor modifier is reported. EGL accepts the public `DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D` modifier
    with block heights 0-4. Only block height 4 gives correct pixels. Heights 0-3 import without error and give
    9-11 dB garbage.
  - For 10-bit (`PM10`) `bytesperline` reports the 8-bit value.
- Field-only build: `DT_NEEDED` and the imported symbols contain no proprietary NVIDIA library and no NvBufSurface
  symbol (the probe binary also links libv4l2 for its V4L2 mode). The reader compiles to one function with no
  external relocation. What it takes from the header is struct offsets and ten colour-format constants.
- Pixel proof, both routes: H.264 CBP and H.265 Main at 1080p and 1440p, 120 frames each.
  - PSNR is 59.2-59.4 dB against a software decode of the same AU; the bottom and right 8-pixel strips are ≥ 58.7 dB.
  - The frame counter read back from the pixels matched on every frame.
  - All nine protocol sizes from 800x480 to 3840x2160 (portrait included) pass the PSNR check in H.264. In the
    portrait clips the counter is wider than the frame, so only PSNR identifies the frame there.
  - 10-bit (H.265 Main10, VP9 profile 2, AV1) is P010 at 46.1-46.2 dB minimum (46.5 mean), the same on both
    routes. The cause is not attributed.
- Colour: without EGL hints the driver samples **BT.601 limited**. A BT.709 stream then scores about 31 dB.
  The descriptor's colour field reports the BT.601 format for a BT.709 stream, so it is not a colour source.
- Copy trace (LD_PRELOAD on memcpy/memmove, dmabuf `mmap`, GL texel uploads), 120 frames, both routes:
  - no CPU copy of 1 MiB or more; the largest copy is the largest access unit;
  - no CPU mapping of a frame buffer and no texel upload;
  - the positive controls (today's `nvidia` backend shape, `glupload`, software decode) show 120-241 frame-sized
    copies, so the tracer sees them.
  - Each pool buffer's EGLImage is created once and stays correct as the decoder refills the buffer, so the image
    aliases decoder memory.
  - Engine-side copies (GPU, VIC, NVDEC) are invisible to this method.
- Pool sizes depend on codec and configuration; the spike's 6 buffers hold for one H.264 configuration only.
  - GStreamer route, buffers seen: 7 for H.264, 8 for H.265, 13 for VP9, 12 for AV1.
  - V4L2 `MIN_BUFFERS_FOR_CAPTURE`: 6 for H.264 at 1080p and 1440p, 7 for H.265, 5 for 720x1280.
  - Spike: a presenter holding 5 of 6 stalled decode by seconds; holding 6 deadlocked it.
- Spike, 1080p60 H.264 at 8.7 Mbit/s:
  - CPU path 56.99 fps;
  - zero copy with a Qt Quick render node 60.00 fps at 22% of a core and 7.06 W (idle 5.30 W);
  - with the default `__GL_YIELD`, one Qt Quick OES run fell to **46.26 fps (831 of 3633 superseded)**.
  - Decode p50 is 13 ms for H.264 at both sizes, and 9 ms (1080p) or 13 ms (1440p) for H.265.
  - The EGL import fails under GLX (`xcb_egl` is required), and NVMM RGBA cannot be bound as `GL_TEXTURE_2D`
    (NV12 and P010 are external-only for every modifier, linear RGBA too).

## 2. Module boundaries [P]

```
receiver ──(unchanged wire: encoded AUs over SOCK_SEQPACKET)──► consumer process (infotainment, reference display)
                                                                 │
   libaareceiver-consumer  include/aa/consumer/  (public: no NVIDIA, GStreamer, EGL or Qt types)
   ├─ decode session + decode worker + frame leases + typed errors
   ├─ src/consumer/gstreamer_adapter/   CPU path (today's), GStreamer only
   └─ src/consumer/<gpu backend>/       chosen in §15: v4l2_adapter (UAPI + libv4l2) or nvmm_adapter (field-only)
   video presentation library  (Qt Quick item, EGLImage cache, fences; Khronos EGL/GLES headers only)
   └─ used unchanged by tools/dummy-display and by the infotainment app
```

- The GPU path stays in the consumer process [M: decode already runs there]. No dmabuf or fence crosses the IPC.
- At most one translation unit includes an NVIDIA header, behind a CMake option that is OFF by default. Host CI and
  laptops build everything without it, and the GPU backend then reports `not_built`. No NVIDIA header or struct
  layout is ever copied into the tree.
- The presentation library sees only the public descriptor (§3). The consumer library never includes EGL or Qt.
- Public API shape (names may change in PR 4; the ownership rules may not):

```cpp
namespace aa::consumer {
enum class VideoPath : std::uint8_t { automatic, gpu_zero_copy, gpu_copy, cpu };
struct FramePlane { int fd; std::uint32_t offset; std::uint32_t pitch; };      // fd borrowed, see §4
struct GpuFrame { /* fields of §3 */ };
class FenceFd;                // owning wrapper of a sync_file fd; -1 is not a fence
class FrameLease {            // move-only; exactly one owner
public:
    const GpuFrame& frame() const;
    void release_unsampled() &&;            // never given to GL
    void release_after(FenceFd last_use) &&; // fence of the last GPU pass that sampled it
    void release_after_finish() &&;         // caller ran glFinish on every context that sampled it
    ~FrameLease();                          // see §4: never assumes a fence
};
}
```

## 3. Frame descriptor

| Field | Source and rule | Measured value |
|---|---|---|
| `epoch`, `buffer_index` | [P] epoch of the decode session (§8) and pool index. The only valid cache key. | — |
| visible `width`, `height` | [P] crop rectangle (V4L2 `G_CROP`; `G_SELECTION` is unsupported) | [M] 1920x1080 inside a 1920x1088 coded surface |
| `crop` x, y | [P] carried; the import uses offset (0, 0) and the visible size | [M] always (0, 0); bottom/right strips correct |
| `drm_fourcc` | [P] `NV12` (8-bit), `P010` (10-bit) | [M] NM12 → NV12, PM10 → P010 |
| `modifier`, `modifier_source` | [P] `reported` (descriptor) or `derived` (V4L2, §15). A derived modifier is only valid while the known-frame self-test passes. | [M] `0x0300000000606014` (block linear, height 4) for every size, codec and bit depth tried |
| `planes` | [P] 2 entries, both with the same borrowed fd | [M] one dmabuf. Plane-1 offset 2,211,840 at 1080p; 3,932,160 at 1440p; 4,423,680 for 1080p P010. Dmabuf sizes 3,440,640 / 5,898,240 / 6,881,280 B |
| `pitch` | [P] carried, not trusted for block-linear import | [M] descriptor 64-aligned, V4L2 unaligned; both import correctly |
| `matrix`, `range`, `transfer`, `chroma_siting` | [P] from the stream (parser caps / V4L2 `G_FMT` colorspace). Unspecified: BT.709 for height ≥ 720, else BT.601; limited range. Always passed to EGL as explicit hints. Never from the NVIDIA colour field. | [M] driver default without hints is BT.601 limited |
| `bit_depth` | [P] 8 or 10 | [M] 10-bit only as P010 |
| `external_only` | [P] always true; sampled only through `samplerExternalOES` | [M] every NV12/P010 modifier is external-only |
| `orientation` | [P] row 0 of the dmabuf is texture t = 0 (top) | [M] the flipped comparison scores 8-9 dB |
| `acquire_fence` | [P] `-1` today: decode is complete when the frame is published | [M] no corruption on any checked frame without one |

## 4. Leases, fds and fences [P]

States: `queued` (decoder owns it) → `published` (in the one-slot mailbox) → `acquired` (consumer owns the lease) →
`bound` (sampled by at least one GPU pass) → `retiring` (fence handed over) → `queued` again once the fence has
signalled. A `published` frame replaced before acquisition is `superseded` and goes back unsampled. A lease from an
ended epoch belongs to a `retired` pool (§6).

- **fds.** Plane fds are borrowed from the pool. They are valid from acquisition until the release completes, and
  the consumer never closes them. Because EXPBUF gives one fd for both planes [M], a backend closes each distinct
  fd once. `dup()` keeps the memory alive but not the picture [M: the decoder rewrites the same memory, and an
  existing EGLImage shows the new frame]. Anything that must outlive the lease copies on the GPU (blit mode, §10).
- **Release fence.** `release_after()` takes the native fence (`EGL_ANDROID_native_fence_sync`, [M] available)
  created after the last GPU pass that sampled the buffer. Ownership of the fd passes to the library.
- **Fence wait.** The fence is signalled only when `poll()` reports `POLLIN` with no error and the sync_file status
  is "signalled".
  - EINTR means "not yet": retry.
  - `POLLERR`, `POLLNVAL`, a negative status or an invalid fd means **errored, never signalled**. The buffer is
    quarantined, never requeued, and the epoch fails (§6).
- **No assumptions.** `release_unsampled()` is legal only for a lease never handed to GL. Its misuse cannot be
  detected, so the presentation library never calls it after binding.
  - `release_after_finish()` is the only fence-less release of a bound buffer. It is legal only after `glFinish` on
    every context that sampled it, for example during scene-graph invalidation.
- **Destructor.** A lease destroyed while `bound` without a release is treated as an unknown GPU state, never as
  success. The buffer is quarantined until its pool retires and the presenter reports its contexts idle. This
  counts `lease_dropped_unfenced` (a contract violation in qualification).
- **EGL bindings.** A failed `eglCreateImage` or `glEGLImageTargetTexture2DOES` is never cached: the next frame of
  that buffer tries again. Three consecutive failures fail the epoch with `import_failed`. A successful import is
  not proof of correct pixels [M: a wrong modifier imports]. Pixels are proven by the known-frame self-test and the
  pixel gates (§16).
- **Acquire.** A frame is published only after the decoder handed it out (V4L2 DQBUF, appsink pull). The consumer
  never samples a buffer it has not acquired, and never after its release returns.

## 5. Retained scene-graph nodes [P]

Qt Quick redraws whenever anything in the window changes, for example the map, without a new video frame. The video
node therefore keeps the current lease until a newer frame has replaced it **and** the last pass that drew the old
one has its fence.

- After each render pass that sampled any lease, the render thread creates one native fence and gives each sampled
  lease a duplicate as its `last_use` fence. When the node moves to a newer frame, or is destroyed (item hidden or
  removed, window closed), the old lease is released with its stored `last_use` fence.
- Direct mode exposes no `QSGTexture`, so layers, `ShaderEffectSource` and grabs cannot hold the buffer. Blit mode
  hands Qt its own RGBA texture, so Qt's retention never reaches the decoder pool.
- On `sceneGraphInvalidated`, the render thread runs `glFinish`, destroys every EGLImage and uses
  `release_after_finish()`.

## 6. Credits, fence backlog, retired pools, fail and reset [P]

- **Credits.** The consumer may hold at most `C = 3` leases at once (acquired + bound + retiring: one on screen, one
  retiring, one acquired).
  - The backend allocates `min_buffers + C + 1` buffers (`REQBUFS` count, or `num-extra-surfaces` plus the appsink
    queue on the GStreamer route). That is 10 at 1080p H.264, about 34 MB [M: sizes in §3].
  - At the limit, acquisition returns `would_block` and the mailbox keeps superseding. The decoder always keeps its
    minimum, so a stalled presenter cannot stall decoding [M: holding 5 of 6 stalled decode; 8 extra surfaces fixed it].
- **Fence backlog.** At most `C` fences are outstanding. A fence still pending 500 ms after release means
  `gpu_stalled`. The epoch fails: publication stops, the pool is retired, and the decoder reopens with a new pool.
- **Age never recycles.** A sampled buffer is never returned to the decoder because it is old. Only its fence, or
  `release_after_finish()`, returns it. A timed-out or errored buffer stays in its retired pool.
- **Retired pools.** A retired pool is freed when its last lease resolves. At most one retired pool may exist besides
  the active one. If a second would be needed, the GPU path fails with `gpu_stalled`. `automatic` then falls back to
  the CPU path with that cause recorded; an explicit choice stops video and reports the reason (§14).
- Counters: `leases_outstanding_max`, `credits_exhausted`, `fence_wait_ms` p50/p99, `fence_timeouts`,
  `fences_errored`, `buffers_quarantined`, `retired_pools`, `import_failures`, `images_created`.

## 7. Decode worker [P]

- One library-owned worker thread per decode session, used on the CPU path too (PR 2), owns the decoder handle
  exclusively. Every decoder call, queue, dequeue, stream off, close or state change, runs on it.
- Its inputs are a bounded AU intake queue, keeping today's `ipc_queue_full` and retention semantics, and the
  release queue. Its outputs are the one-slot mailbox (latest wins, counted as `superseded`) and a wake-up for the
  presenter.
- Fences are polled by the worker or a library fence thread, never by the GUI or render thread [M: the spike's
  fence thread timestamped GPU completion without blocking either].
- Consumer callbacks never run on the worker thread. The presenter is woken through the event loop
  (`QQuickItem::update()`).

## 8. Epochs, reopen and stream changes [P]

- Every decode session gets a new process-wide `epoch`. EGLImage caches are keyed by `(epoch, buffer_index)`,
  **never by fd number**. [M] After a reallocation the new buffers reused fd numbers of the old pool (10 distinct
  numbers for 16 images).
- **Reopen per video setup, also at the same size and codec.** Equal dimensions do not make two pools the same.
- **Profile change** (a new `unit.profile` with an IDR, as in `docs/INTEGRATION-CONTRACT.md` §4): close the epoch
  as in §9, then open a new one.
- **In-stream size change without a new setup** is not expected from Android Auto (inferred, not measured).
  - The GStreamer NVMM route hangs on it [M: `nvv4l2decoder` blocks in its own pool deactivation; fixed or dynamic
    appsrc caps, headless, all references released, with and without appsink's last sample; `set_state(NULL)` then
    wedges for more than 10 s]. That route therefore parses the SPS of each IDR in the worker and reopens before the
    decoder sees a new size.
  - The V4L2 route handles `SOURCE_CHANGE` [M]: drop every image and fd, then STREAMOFF, `REQBUFS(0)`, reallocate,
    in 10-22 ms with 240 of 240 frames, both directions, H.264 and H.265. That still starts a new epoch.

## 9. Shutdown, stall and crash [P]

- **Shutdown order:**
  1. Stop publication; frames still arriving are released unsampled.
  2. The presenter detaches its node and releases every lease with its fence.
  3. Drain: wait for the fences, bounded by 500 ms. Errored or late buffers stay in a retired pool and are reported.
  4. Only then close the decoder.
  Closing the decoder with a lease outstanding is a bug.
- **Presenter stall** (render thread blocked, GPU hang): decoding continues within the credits and the mailbox
  supersedes. After 500 ms on a fence, §6 applies. The receiver is unaffected.
- **Decoder error:** the epoch fails, today's typed errors apply (`channel_decode_failed`), and the consumer reopens
  and requests an IDR (`docs/INTEGRATION-CONTRACT.md` §4).
- **Consumer crash:** decoder, buffers and fences die with the process. The receiver sees the socket close, as today.
  **Receiver restart:** the socket closes and the epoch ends (shutdown order). The display re-registers (#214).

## 10. Presentation modes

| Mode | What runs | GPU copies per frame | Constraints |
|---|---|---|---|
| `direct` [P] | `QSGRenderNode` samples the OES image | 0 | [M] spike best: 60.00 fps, 22% of a core, 7.06 W. [P] no QML effects, layers or grabs on the item; the node handles clip and opacity |
| `blit` [P] | OES → RGBA8 ring texture → `QSGSimpleTextureNode` | **1, counted** as `gpu_copies` and `gpu_bytes` (8.3 MB at 1080p, 14.7 MB at 1440p) | [M] spike 59.2-60.0 fps. A plain `QSGTexture`, so effects work. The lease is released after the blit's fence |

- Both need the OpenGL RHI and EGL on X11 (`xcb_egl`) [M]. Qt versions: 6.4.2 for the reference display and
  6.8.3 or 6.11.3 for infotainment [M: the spike built against all three].
- Before either mode becomes the default [P], it must pass in the **real infotainment scene** with MapLibre
  animating:
  - the pixel gate on the item's region at known frames;
  - correct stacking and clipping against the overlays;
  - every gate in §16 at 1080p60;
  - the map's own frame rate within 10% of its rate without video;
  - one hour without a lease, fd or EGLImage leak.
  If `direct` fails any item that `blit` passes, `blit` is the default.

## 11. Telemetry [P]

| Point | Definition |
|---|---|
| `submitted_ns` | AU handed to the decoder (V4L2 QBUF or appsrc push returned) |
| `decoded_ns` | Frame handed out by the decoder (DQBUF or pull returned). This is `video_decode_completed` for GPU paths |
| `acquired_ns` | Lease taken by the presenter |
| `drawn_ns` | Render thread finished issuing the pass that first samples the frame |
| `queued_ns` | `QQuickWindow::frameSwapped`: the swap is **queued**, not on screen |
| `gpu_done_ns` | That pass's fence signalled (fence thread, `poll` return) |
| scanout | Not measurable under X11 compositing [M: spike]. Needs present feedback or a camera |

- [M] Today's raster `video_presented` is taken right after `QPainter::end()` in `paintEvent`
  (`src/display/qt_adapter/ProjectionWidget.cpp`). It excludes the backing-store flush and the X11 transfer.
- **Dual instrumentation.** GPU paths keep `video_presented.completed_ns` = `drawn_ns`, the same meaning as the
  raster point, so existing A/V gates stay comparable. They add `queued_ns` and `gpu_done_ns`. Qualification reports
  both. Moving the A/V gate to `queued_ns` is an owner decision taken after dual runs.
- Events go through the telemetry writer off the GUI and render threads (#84), with the counters of §6, plus
  `superseded`, `epoch`, `path` and `mode`.
- A copy counter is only valid if it counts the GPU branch: blit bytes count as a GPU copy, and "0 CPU bytes"
  claims need the copy trace (§16).

## 12. Pacing [P]

- The receiver's content-time release (#255, #256) is the only jitter hold. The consumer adds none: the worker
  publishes as soon as the decoder hands a frame out, the handoff is one slot deep, and the presenter draws the
  newest frame at the next frame it renders.
- `superseded` and long-interval counts measure vsync phase collisions [M: 40-50 per minute in the spike from
  60 fps against 60 Hz]. Phase locking belongs to #86, not to a second queue.
- Swap-wait CPU [M: up to a full core at swap interval 1; 7.5-10% at swap interval 0 under the compositor]. The
  reference display sets `__GL_YIELD=USLEEP`. Any change for infotainment is measured in its own scene (PR 5),
  because default yield produced the 46.26 fps run.

## 13. Large access units over the IPC [P]

- [M] Limits:
  - wire: 16 KiB datagrams, 4 MiB maximum AU, 256 KiB socket budget (`include/aa/ipc/VideoSocket.hpp`);
  - receiver hold budget about 486 KB at 1080p60 and 864 KB at 1440p60 (`src/ipc/video/VideoCodec.cpp`);
  - an AU that finds the socket full and is larger than that budget is dropped (`tools/wired-receiver/VideoOutlet.hpp`).
- [M] Spike keyframes reached 485 KiB (1080p60 H.265, 18.3 Mbit/s) and 575 KiB (1440p60 H.264, 15.5 Mbit/s); the
  first is already above the 1080p60 budget.
- Requirements for PR 3:
  - a single AU up to the largest offered profile's measured maximum plus 50% is delivered whole, even when the
    socket is momentarily full;
  - a keyframe never enters a drop-to-IDR loop;
  - the consumer's bitstream buffer is at least the negotiated maximum AU [M: 4 MiB accepted by the V4L2 output queue];
  - tested over the real socket with 600 KiB keyframes at 1080p60 and 1440p60.

## 14. User choice: control-API fields for #221 [P]

Not implemented here. Shape agreed with the owner's 2026-11-28 decision. Receiver side, consumer-only methods, in
the existing `a{ss}` style:

| Item | Proposal |
|---|---|
| `GetCapabilities` keys | `video.settings` = `true`; `video.paths` = `automatic,gpu_zero_copy,gpu_copy,cpu` |
| `GetVideoSettings()` → `a{ss}` | `path`, `profile` (`automatic` or `WxH@FPS:CODEC`), `path.effective`, `profile.effective`, `fallback.cause` (only for `automatic`) |
| `ListVideoOptions()` → `aa{ss}` | one entry per path and per profile: `kind`, `id`, `available`, `qualified`, `recommended`, `reason`, `takes_effect` (`immediate`, `next_keyframe`, `next_session`), `refusal` |
| `SetVideoPath(s)`, `SetVideoProfile(s)` | persisted in the receiver's state directory across restarts. Refused with `Error.VideoOptionUnavailable` and a `refusal` code: `not_built`, `no_decoder`, `codec_unsupported`, `import_failed`, `phone_rejected`, `panel_limit`, `gpu_stalled` |
| `ReportConsumerVideo(a{ss})` | the consumer reports the paths it can run, with causes, and its painted against received frames, so the receiver can recommend |

- `automatic` is the default. It picks the best path **qualified** on this device and the highest qualified profile
  the panel and phone accept (target 1080p60). An unqualified option can be chosen but is never the default.
- A recommendation never changes the choice, and each carries a reason the UI can show.
- An explicit choice never falls back. If it cannot run, video stops with the refusal and the recommended option.
  Only `automatic` falls back, recording `fallback.cause`.
- When a change takes effect:
  - Path: at the next keyframe. The consumer closes the epoch, opens the new path and requests an IDR. Feasible
    from [M] V4L2 reallocation in 10-22 ms and the spike's 208-239 ms GStreamer open.
  - Profile: at the next session, unless the protocol is shown to renegotiate (untested).
- No change signal: consumers re-read, as with `SetProjectionMode`. The command-line flags stay for operators and
  the reference display.

## 15. Dependency and licensing boundary (the owner decides)

Facts [M]:
- `nvbufsurface.h` is `LicenseRef-NvidiaProprietary`. The NVIDIA agreement in `/usr/src/jetson_multimedia_api`
  forbids distributing modified headers and allows redistribution only of unmodified binaries under its terms.
  `libnvbufsurface` and the V4L2 decoder plugin are proprietary and installed by JetPack.
- NVIDIA's GStreamer decoder plugin (`gst-nvvideo4linux2`) and NVIDIA's `libv4l2` are LGPL, with source published.
  The plugin links `libnvbufsurface`.
- Today's `nvidia` backend already loads all of these at run time through GStreamer, with no NVIDIA build input.

| Option | Build needs | Runtime coupling | Measured | Risks |
|---|---|---|---|---|
| **A. V4L2 (UAPI + libv4l2)** | Linux UAPI headers, libv4l2 | NVIDIA plugin loaded by libv4l2 | pixels, codecs, size change, copy trace; **not** throughput | the plane offset and modifier are observed conventions, not documented API |
| **B. Field-only** | NVIDIA header at compile time; no NVIDIA library linked | GStreamer plugin, as today | pixels, copy trace; spike throughput | the binary embeds offsets and constants from a proprietary header; in-stream size change hangs |
| **C. Link `libnvbufsurface`** | header and library | direct | spike throughput | GPL-3 linking question; tightest coupling |

- **Recommendation [P]: A**, with B kept as the measured fallback.
  - A has no NVIDIA build input, the same property the repository has today, and its fd lifetime and reallocation
    are under our control.
  - A must keep a known-frame self-test: decode a built-in IDR at backend start and check the pixels, and refuse
    `gpu_*` with `import_failed` if it fails. A should use NVIDIA's documented V4L2 controls (BSD-3 header) only if
    the owner allows that header.
- **The owner decides:**
  1. Whether builds may use NVIDIA's proprietary header (option B) or link its library (option C) at all, given that
     binaries or images might be distributed.
  2. Whether the BSD-3 `v4l2_nv_extensions.h` may be used.
  3. Whether option A's reliance on observed conventions is acceptable with a self-test as the guard.

## 16. Acceptance

**Hard correctness gates [P]:** any failure fails the PR or the run.

1. Pixels for every codec and bit depth a path offers:
   - known frames against a software decode of the same AU score ≥ 50 dB for 8-bit [M: 59.2] and ≥ 44 dB for
     10-bit [M: 46.1];
   - the frame counter is exact;
   - the bottom and right strips pass;
   - orientation, crop, matrix and range follow the stream;
   - one import failure fails the run.
2. Copy trace, with a positive control in the same harness:
   - direct mode has no CPU copy of 1 MiB or more, no CPU mapping of a frame buffer and no texel upload;
   - blit mode counts exactly one GPU copy per presented frame.
3. Lease rules tested with injected fences:
   - no buffer is requeued before its fence;
   - EINTR and errored fences are never taken as signalled;
   - an unfenced destructor quarantines;
   - a failed binding is not cached;
   - `(epoch, index)` keys survive fd-number reuse.
4. A presenter stalled for 5 s does not stop decoding (≥ 95% of input decoded meanwhile) and never exceeds `C`
   leases. Shutdown with leases outstanding completes in ≤ 1 s, in the §9 order.
5. 100 same-size reopens: the first frame after each passes the pixel gate, and fd and EGLImage counts return to
   their baseline.
6. An explicit path or profile that cannot run is refused with its typed reason and never falls back.
7. For every frame, `decoded ≤ drawn ≤ queued` and `drawn ≤ gpu_done`.

**Qualification targets [P]:** synthetic 60 fps input over the real IPC at 1080p60 and 1440p60, for every offered
codec that NVDEC decodes, 3 runs of 60 s each plus one 30-minute run. Reported against these, with causes for any
miss:

| Target | Value | Spike reference [M] |
|---|---|---|
| presented fps | ≥ 59.5 in every 60 s window | 59.2-60.0; 46.26 with the default yield |
| superseded | ≤ 0.5% median, ≤ 1.5% worst run | 0-1.3% |
| decode p50 / p99 | ≤ 15 / ≤ 30 ms | H.264 13 / 17-21 ms; H.265 9 (1080p) or 13 (1440p) / 19-28 ms |
| submit → queued p99 | ≤ 50 ms | ≤ 46 ms (submit → `frameSwapped`) |
| consumer CPU at 1080p60 | ≤ 35% of one core | 22-31% (Qt Quick, `USLEEP`) |
| VDD_IN at 1080p60 | ≤ 7.5 W | 7.06 W |
| fence wait p99 | ≤ 33 ms | — |
| 30-minute run | no errored fence, quarantine, import failure or leak; RSS growth < 1 MB/min | < 1 MB per 60 s |
| phone runs (#79) | A/V ≤ 50 ms unchanged; painted ≥ 98% of received | — |

[M] Codecs NVDEC decodes here: H.264 CBP and High (8-bit), H.265 Main and Main10, VP9 profiles 0 and 2, AV1 8- and
10-bit. It does **not** decode H.264 High10 (both routes); that is listed as a hardware limit.

[M] Offered tuples: by default `1280x720@30:h264, 800x480@30:h264`, any of the 72 by configuration.
- Exercised for decode and pixels only, not for rate: H.264 at all nine sizes, H.265 at 1080p, 1440p and 2160p,
  VP9 and AV1 at 1080p.
- Exercised at 60 fps for throughput: only the spike's 1080p60 and 1440p60 H.264 and H.265.

## 17. PR order [P]

| # | PR | Depends on |
|---|---|---|
| 1 | This contract and the dependency probe | — |
| 2 | Decode worker on the existing CPU path (§7) | 1 |
| 3 | Large AUs over the real IPC (§13) | 1 |
| 4 | GPU decode backend, descriptor, leases and fences (§3-§6, §8-§9), behind the owner's §15 decision | 1, 2 |
| 5 | Shared Qt Quick item, in the reference display and in the real MapLibre scene (§5, §10, §11) | 4 |
| 6 | Profile negotiation and user settings (#79, #221, §14) | contract 1; implementation 4, 5 |
| 7 | Pacing (#255, #256, §12) | 1 |
| 8 | Cold start on the GPU path (#76) | 4 |
| 9 | Synthetic qualification (§16) | 3, 4, 5, 7, 8 |
| 10 | Phone runs; the qualified path becomes `automatic`'s choice | 6, 9 |

After 1, PRs 2, 3, 7 and 6's control-API contract can run in parallel. 4 waits for the §15 decision. 8 can run
alongside 5.
