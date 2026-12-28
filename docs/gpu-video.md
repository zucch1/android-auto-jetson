# GPU video: hardware decode, GPU presentation and zero copy (#85)

This contract defines required behaviour for PRs 2-10 of #85. The "As implemented" blocks say what exists. A change to a rule
and to the acceptance checks it affects travels in the same PR as an edit of this file.

Tags:
- **[M]** measured on the bench Jetson, or read from this repository's code or the installed packages. The numbers
  are in the evidence appendix (§A), cited as `E1`, `E2` and so on.
- **[P]** proposed. It becomes the rule once this file lands.
- A heading tag applies to the whole section unless a line says otherwise. The probe and the spike are feasibility
  evidence; they satisfy none of the gates in §16.

## 1. Findings that shape the design [M]

- **No GStreamer export.** On the tested image no probed GStreamer pipeline exported NVMM as DMA-BUF or GL memory
  (E2).
- **Two routes reach EGL with correct pixels on the tested fixtures (E3-E5).**
  - "Descriptor": `nvv4l2decoder` NVMM samples. The NVIDIA descriptor is read with the installed header; no
    NvBufSurface function is called and `libnvbufsurface` is not linked.
  - "V4L2": stateful V4L2 through libv4l2's API, capture MMAP plus `VIDIOC_EXPBUF`, built without NVIDIA SDK
    headers.
- **V4L2 gives no layout.** It reports neither layout nor modifier. A wrong NVIDIA block-linear modifier imports
  without error and gives garbage; one value gave correct pixels on every tested fixture (E3).
  - No public interface tried reports the layout: `fdinfo`, the EGL export query, V4L2 and libv4l2 (E3).
  - NVIDIA's private map-buffer ioctl fails on capture buffers (E3).
  - The descriptor route does report a modifier (E4).
- **Colour.** Without EGL hints the sampler behaves as BT.601 limited. The NVIDIA descriptor's colour field does not
  follow the stream (E6).
- **Copies.** No intercepted CPU copy of 1 MiB or more, and no intercepted mapping of capture-buffer size, in the
  direct runs. The GL-upload hook missed its own control, so uploads are unmeasured (E7).
- **In-stream size change.** It stalls inside `nvv4l2decoder`'s NVMM output path. V4L2 reallocation on the same
  device handled it in the four archived cases (E10).
- **Pool size** depends on codec and configuration. A presenter holding buffers starved decode (E9).

## 2. Module boundaries and public API [P]

```
receiver ──(unchanged wire: encoded AUs over SOCK_SEQPACKET)──► consumer process (infotainment, reference display)
   libaareceiver-consumer  include/aa/consumer/  (public: no NVIDIA, GStreamer, EGL or Qt types)
   ├─ decode session, decode worker, frame leases, typed errors
   ├─ src/consumer/gstreamer_adapter/   CPU path (today's)
   └─ src/consumer/<gpu backend>/       per §15: v4l2_adapter or nvmm_adapter, each behind its own build switch
   video presentation library  (Qt Quick item, import cache, fences; Khronos EGL/GLES headers only)
   └─ used unchanged by tools/dummy-display and by the infotainment app
```

- Decode stays in the consumer process [M: it already runs there]. No dmabuf or fence crosses the IPC.
- No NVIDIA header or struct layout is copied into the tree. A backend that needs an NVIDIA header compiles it in a
  single translation unit behind a switch that is OFF by default. Host CI builds without it.
- One owner-approved exception, route A only: `StatefulDecoder.cpp` defines two NVIDIA decoder control numbers
  (§8 "Decoder input mode"), with a comment naming NVIDIA's public decoder documentation as the source. Still no
  NVIDIA header is included or copied.
- A path reports separately whether its backend was `not_built`, its runtime is `runtime_missing`, or its layout is
  `layout_unqualified`.
- The presentation library sees only the public descriptor (§3). The consumer library includes no EGL or Qt header.
- API shape. Names may change in PR 4; the states and ownership may not:

```cpp
namespace aa::consumer {
enum class VideoPath : std::uint8_t {
    automatic, gpu_zero_copy, gpu_blit, gpu_upload, nvdec_cpu, software   // §10 maps them to #85's modes
};
class SyncFd;            // owning sync_file fd; never -1
class ContextFinished;   // proof that glFinish returned without error on a live context that used the allocation
class FrameLease {       // move-only; owns the backend allocation until it is retired
public:
    const GpuFrame& frame() const;
    void mark_submitted();                      // unused -> submitted; before ANY call that can enqueue GPU work
    void return_unused() &&;                    // legal only while unused
    void retire(SyncFd covering_all_use) &&;    // submitted -> retiring
    void retire(ContextFinished proof) &&;      // submitted -> retiring; one proof per participating context
    ~FrameLease();                              // unused: returned. submitted: quarantined, generation faulted
};
}
```

## 3. Frame descriptor and layout [P]

The descriptor reports:
- coded allocation geometry and the visible rectangle;
- a validated DRM fourcc (`NV12`, or `P010` for 10 bit) and bit depth;
- per plane: allocation identity (fd plus a stable allocation ID), import offset and byte pitch;
- the complete modifier and its **layout source** (`reported` or `qualified`);
- colour: matrix, range, chroma siting, transfer and primaries;
- `stream_id`, `capture_generation` and `buffer_index` (§8).

Plane fds may be shared when that is validated [M: V4L2 returns one fd for both planes, E3]. Offsets, pitches and
sizes are bounds-checked against the allocation size, and the descriptor must stay identical for every frame of
that allocation. Any check that fails is a typed refusal.

**Layout rules.** No guessed value is ever a product rule.

1. **Reported layout.** If a route reports the layout per allocation (the descriptor route reports a modifier, E4),
   use it. It is still bounds-checked, and it is pixel-qualified per configuration class (rule 2's key).
2. **Qualified layout.** Otherwise the layout comes from an **owner-approved allowlist**. It is keyed by L4T release
   and NVIDIA multimedia package versions, decoder backend, codec, bit depth and coded-size class.
   - Each entry fixes the modifier and how offsets and pitches are derived.
   - Every new capture pool is checked against its entry: plane count, allocation size and offsets.
   - Every new capture pool also passes a **known-frame validation** on its own decoder handle, before any stream AU
     is submitted to that handle. The sequence is in §8 ("Opening a qualified-layout handle"). The result belongs to
     that pool only: another handle, another REQBUFS or another pool inherits nothing from it.
3. **Anything else is refused.** Unknown configuration, failed check or changed platform fingerprint: typed refusal
   `layout_unqualified`.
   - The fingerprint covers L4T revision, package versions, EGL vendor and version, kernel release, the Jetson
     module and the decoder library.
     - Module: the first, most specific `/proc/device-tree/compatible` entry.
     - Decoder library: the path `dlopen("libv4l2.so.0")` resolves to (realpath) and a content identity of that
       file (`fnv1a64:<hex>:<bytes>`). This identifies the build; it is not an authenticity check.
       - The identity is of the file the loader mapped: the path is opened once, and that descriptor's device and
         inode must equal those of the library's mapping in `/proc/self/maps` (not ` (deleted)`) before it is
         hashed. The check catches replacement by rename after `dlopen`, as in a package upgrade or rollback,
         and leaves the identity empty. An in-place overwrite keeps the same device and inode, so the mapping
         check cannot detect it.
   - A module or library identity that is missing or unreadable is refused as `fingerprint_changed`, never matched.
   - `automatic` then uses the next qualified path, with the cause recorded.
4. **What the check proves.** A known-frame check, per pool or at start-up, only guards against regressions
   inside a qualified configuration. It never qualifies a new one.

How a layout is derived matters: size, offsets and pitch are constraints, and more than one layout fits them. The
EGL modifier query names what the importer accepts, not how a buffer was allocated [M: E3]. An allowlist entry
records the full modifier (block height, kind, generation, sector layout, compression) and its evidence.

**Shipped entries (route A).** The owner approved 8 entries on 2026-12-04 (#85). They shipped once #302 and #303
merged and a live A26 `gpu_zero_copy` drive passed (2026-12-06, 600 s, wireless). They are in
`LayoutAllowlist::shipped()`:
- H.264 and H.265, 8 bit, one coded size each: 800x480, 1280x720, 1920x1088 (1080p) and 2560x1440.
- Each imports NM12 as NV12 with modifier `0x0300000000606014` on both planes, in one shared allocation.
- Each is tied to one exact platform fingerprint: L4T R39.2.2, `nvidia-l4t-multimedia` 39.2.2-20261112230500,
  kernel 6.8.12-1029-tegra, NVIDIA EGL 1.5, and `/dev/v4l2-nvdec` through libnvv4l2.
  - Module `nvidia,p3768-0000+p3767-0005-super`: the Orin Nano dev kit the owner approved.
  - Decoder library `/usr/lib/aarch64-linux-gnu/nvidia/libnvv4l2.so`, `fnv1a64:0c5c49c53c25f139:1092504`.
  - Another module (an Orin NX, say), L4T, kernel or library build is refused (`fingerprint_changed` or
    `platform_unlisted`), even when every software version matches.

| Coded size | Pitch | Plane-1 offset | Allocation | Progress reserve (H.264 / H.265) |
|---|---|---|---|---|
| 800x480 | 800 | 442,368 (fixed) | 679,936 (fixed) | 5 / 7 |
| 1280x720 | 1280 | 983,040 | 1,474,560 | 5 / 7 |
| 1920x1088 | 1920 | 2,211,840 | 3,440,640 | 5 / 7 |
| 2560x1440 | 2560 | 3,932,160 | 5,898,240 | 5 / 7 |

The values are the ones the probe runs measured (`probefix-9`/`-10`/`-11`, #299; E14) and that every qualification
run used. At 800x480 no row alignment gives the measured offset, so that entry names it explicitly. The pool checks and
the known-frame check still run on every new pool. Since the owner's decision of 2026-12-11 `automatic` may choose `gpu_zero_copy` (§10).

A route to investigate in PR 4, not yet probed: capture into buffers we allocate with a known interoperable layout
(`V4L2_MEMORY_DMABUF`). It would need proof that the decoder accepts and respects that layout, plus its own acquire,
fence and staging-copy validation.

**Other fields.**
- **Crop.** The visible rectangle is applied when sampling. A crop whose origin is not (0, 0) is refused
  (`crop_unsupported`) until it is implemented and tested [M: every tested crop had origin (0, 0), E5].
- **Colour.**
  - Matrix, range and chroma siting come from the stream (parser caps, or V4L2 `G_FMT`). They are always passed
    with the EGL colour-space, range and chroma-siting hints [M: the default is BT.601 limited, E6]. The NVIDIA
    colour field is never used.
  - "Unspecified" in the VUI is a defined case, not an unknown one: BT.709 at 720 lines and above, BT.601 below,
    limited range, recorded in telemetry. Phones commonly leave it unspecified, so rejecting it would break them.
  - v1 output is SDR. EGL has no import attribute for transfer or primaries. PQ, HLG and BT.2020 primaries are
    refused (`colour_unsupported`). Any other signalled value the path does not support is refused with the same
    code.
- **Pitch.** It comes from the reported or qualified layout. A queue's reported `bytesperline` is not trusted
  [M: it is wrong for PM10, E3].
- **Sampling.** Only through `samplerExternalOES`. Row 0 of the allocation is texture t = 0 [M: E5].

## 4. Leases, fds and fences [P]

States: `unused` (acquired, nothing submitted), `submitted`, `retiring`, `quarantined`. A frame replaced in the
mailbox before acquisition goes straight back to the decoder.

- **Submitted before any GPU use.** The presenter calls `mark_submitted()` before any operation that can enqueue a
  GPU reference to the allocation: EGLImage creation or binding, texture specification, a draw. This also applies
  when that operation then fails. Only an `unused` lease may be returned immediately.
- **Release covers all use.** A retirement covers every command that can reference the allocation, including
  failed frames, on every participating context or queue. It is either one owning sync-file fd representing all
  that use, or one `ContextFinished` proof per participating context.
- **Fence creation on the GL path.** Insert `EGL_SYNC_NATIVE_FENCE_ANDROID` after the final commands, then
  `glFlush`, `eglDupNativeFenceFDANDROID`, then destroy the EGL sync. Every result is checked.
- **A failed latest fence voids earlier ones.** If a fence after the latest use cannot be created or duplicated,
  an earlier valid fence is no longer release evidence. The lease stays `submitted` until a later valid fence covers
  all use or completion is otherwise proven. If neither happens, it is quarantined.
- **Fence wait.** Poll without blocking presentation. EINTR means "not yet": retry. The fence counts as signalled
  only when the sync-file status (`SYNC_IOC_FILE_INFO`) is positive. An error status or an invalid fd is never
  signalled: the buffer is quarantined and its generation faults (§9).
- **No proof without a live context.** `ContextFinished` is created only when `glFinish` returned without error on
  a live, current context with no reset reported. A lost, absent or wedged context gives no proof, so its leases
  are quarantined.
- **Destructor.** Destroying a `submitted` lease without retirement quarantines the buffer and faults its
  generation. It is never treated as success, and it is counted as `lease_dropped_unfenced`.
- **fds.** Plane fds are borrowed and valid until the retirement completes. The consumer never closes them.
  - A backend closes each distinct fd once [M: V4L2 shares one fd between planes, E3].
  - `dup()` keeps the memory alive but not the picture: once the buffer is requeued the decoder rewrites it
    [M: cached images showed the new frames, E7]. Anything kept past the lease is a GPU copy (blit, §10).
- **Bindings.** A failed import or bind is never cached; the next frame of that allocation tries again. Three
  consecutive failures fault the generation (`import_failed`). A successful import does not prove correct pixels
  [M: E3].
- **Acquire.** DQBUF or an appsink pull only make a frame available to user space. Each backend documents and
  qualifies producer completion and GPU coherency before publishing without an acquire fence. Otherwise it supplies
  an acquire dependency that the presenter waits on before first GPU use, or it refuses the path.
  - [M] The probe called `glFinish` or read back before every requeue (E5). That shows no corruption in a
    serialised fixture; it does not show coherency on a pipelined production path. PR 4 must test the pipelined case.

## 5. Retained scene-graph nodes [P]

Qt Quick redraws whenever anything in the window changes, so the video node can draw the same lease again with no
new video frame.

- The node keeps its lease until a newer frame has replaced it **and** every pass that drew the old one is covered
  by a retirement (§4).
- After each pass that used any lease, the render thread creates one fence. Each lease used in that pass records it
  as its latest use. Release on replacement or node destruction uses that record; a failed fence invalidates it
  (§4).
- **Direct mode** exposes no `QSGTexture`, so Qt cannot hold the allocation in layers, `ShaderEffectSource` or
  grabs.
- **Blit mode.** Blit targets are Qt textures with their own lifetime. A target is reused only after Qt and its GPU
  work have finished with it.
- **Context loss.** `sceneGraphInvalidated` on a live context: `glFinish`, destroy all imports, retire with
  `ContextFinished`. A spontaneous loss gives no proof: §9's fault path applies.

## 6. Credits and resource budgets [P]

- **Credits.** Each active pool gives the presenter **three credits**: acquired, displayed, and retiring or
  quarantined surfaces together.
- **Backend budget.** It is computed from the count REQBUFS actually granted and a progress reserve the decoder
  needs, measured per allowlist class.
  - Accounted separately: the mailbox, transient dequeue and publication, backend queues and every outstanding
    import.
  - An appsink queue limit is not evidence of extra allocated surfaces.
  - [M] Pool sizes and the starvation results are in E9. Those show starvation, not a universal pool size.
- **At the cap.** A fresh output is dropped unsampled and counted, or the pending mailbox entry is returned, before
  another credit is spent. The progress reserve is always kept. If it cannot be kept, the path refuses or stops with
  a typed diagnosis.
- **Finite bounds** apply independently to latest-use fences, retirement fds, telemetry fences and retired
  allocation bytes.
- **Counters:** `credits_exhausted`, `leases_outstanding_max`, `fence_wait_ms` p50/p99, `fence_timeouts`,
  `fences_errored`, `buffers_quarantined`, `retired_bytes`, `import_failures`, `images_created`.

## 7. Decode worker: PR 2 rules [P]

PR 2 moves the existing CPU path onto a worker without changing what callers see.

- **The worker owns the decoder.** It serialises backend open, submit, dequeue, drain and close. Every wait is
  cancellable or ends in the typed timeout of §9.
- **The caller seam is unchanged.** These stay exactly as `docs/INTEGRATION-CONTRACT.md` §4 describes them:
  - submit and retry; EOS and drain; completion;
  - every decoded frame delivered in order through the callback on the `pump()` caller's thread;
  - the five-second retention and the typed loss rules.
  The CPU path gets no latest-wins behaviour.
- **Atomic intake.** An AU is accepted or rejected whole. A `ipc_queue_full` rejection consumes no timestamp and no
  bytes, and the caller keeps exactly that AU without reading ahead.
  - The intake has byte and age limits.
  - An accepted AU belongs to the worker until it is delivered, reported lost, or counted at close.
- **Opt-in.** The worker path is opt-in until parity is tested.
  - Tests: reentrant callbacks, close with work queued, close racing a release, loss and IDR recovery, repeated
    setup and reconnect.
  - CPU baseline parity at 720p30 under the existing gates.
- **CPU worker opt-in:** set `DecodeConfig::execution = DecodeExecution::worker` or use
  `aa-dummy-display --decode-worker`. Submission waits for acknowledgement of the whole AU at
  the existing 4 MiB backend feed queue. The five-second correlation retention includes the
  handoff delay and uses the existing drop-to-IDR policy. At most one AU is copied into the
  handoff at a time. The worker returns one I420 frame at a time so the next correlation is
  checked after the current callback. A callback can submit, signal EOS or close. A nested pump
  returns zero while the outer pump owns publication.
- **CPU worker faults and close:** see §9. Close counts accepted AUs that were never handed
  to a callback or otherwise reported lost. `cancelled` or `channel_decode_timeout` from an
  in-flight submit can precede its backend acknowledgement. Close counts that AU if the
  backend accepted it. A detached owner can update its final tally when it returns.
- **GPU paths** (PR 4) add the one-slot latest-wins mailbox with a `superseded` counter. Fences are polled off the
  GUI and render threads.

## 8. Identities, generations and stream changes [P]

- **Identities.**
  - **`stream_id`**: one per video setup or receiver connection. It tags encoded intake, pacing, recovery credit and
    callbacks.
  - **`capture_generation`**: new whenever the backing changes, including a same-size reallocation.
  - **`graphics_generation`**: one per EGL display and GL resource generation. Import caches are keyed by
    `(graphics_generation, capture_generation, allocation ID)`, **never by fd number** [M: fd numbers were reused
    after reallocation, E10].
- **Before a replacement starts**, the old stream's intake, pending IPC fragments, mailbox entries, wake-ups and
  telemetry are flushed or fenced off. Old releases clean up only their own generation.
- **Startup credit** goes only to a current-stream random-access AU that carries the decoder configuration, or was
  completed from the stream's retained headers (in-stream change, below). #259: an old keyframe must not end a new
  stream's wait.
- **Output identity** follows codec-specific parsing and framing, including reordered, hidden and multiple outputs.
  Reference AUs are never skipped to pace display.
- **Cold decoder open (#306, PR 8).** With explicit `--video-path=gpu_zero_copy`, the display starts a background
  pre-warm after startup admission and repeats it at session creation if no decoder is open and no pre-warm is
  running. The worker uses the loaded libv4l2 device for a throwaway open, `QUERYCAP` and close. This warms the
  NVIDIA multimedia and CUDA libraries in the page cache. The queued `gpu_decoder_prewarm` telemetry records the
  worker ID, start, trigger, duration and result.
  The pre-warm and qualified open share the NVIDIA library-loader path, so the decode owner waits for an in-flight
  pre-warm before starting the qualified-open deadline and watchdog. The wait is a new, non-approved tunable
  (`kDecoderPrewarmWait`, currently 3 s). At the bound, the owner logs `gpu_decoder_prewarm_wait` with
  `result=timed_out` and proceeds under the existing watchdog. A stuck pre-warm delays only the first qualified open
  by up to 3 s and suppresses further pre-warms until it finishes. The first skipped wait logs
  `result=skipped_stuck_prewarm`. With a warm cache, the session pre-warm adds about 12–15 ms before the first frame
  while the real open waits for it. End-of-stream caps the wait at the remaining drain budget. A terminal refusal
  or shutdown cancels the wait. These session limits leave the worker's timeout status alone, and shutdown leaves
  a stalled worker detached. Pre-warm failures do not affect admission or GPU fault accounting.
- **Opening a qualified-layout handle** (first open, and every reopen). The first real self-configuring random-access
  AU is **held by the worker, not submitted**, until step 5.
  1. Open a new handle with a new `capture_generation`. Submit the built-in known IDR of the held AU's class
     (codec, bit depth and visible size), with the drain request right behind it (step 2). A held AU whose profile
     or DPB parameters need another pool raises a second `SOURCE_CHANGE`, which refuses the handle. The
     `SOURCE_CHANGE` the known IDR causes is the only one allowed. Allocate the capture pool and record its buffer
     identities (inode and size).
  2. Drain the known IDR (**Drain completion**, below). The request is an empty OUTPUT buffer (`bytesused` 0) queued
     with the IDR: the L4T R39.2.2 decoder raises no `SOURCE_CHANGE` and decodes nothing for a lone access unit, and
     `V4L2_DEC_CMD_STOP` does not flush it [M: E14, E15]. With CAPTURE streaming, service both queues until the drain
     is complete. Take the identified non-empty picture, sample it through the real import path with the allowlist
     entry's layout, and check a small region. Its identity is reserved: it never reaches the mailbox, pacing,
     presentation telemetry, startup credit or a decoded-frame callback.
  3. Complete its retirement (§4). `STREAMOFF` both queues, which empties them. Keep the same indexed CAPTURE
     allocations and plane identities: no `REQBUFS`. Requeue the CAPTURE buffers that are safe, then `STREAMON` both.
  4. Restarting is a seek and does not clear the driver's parameter sets. The held AU must therefore carry every
     active header itself. An open whose headers cannot be shown to replace the known IDR's is refused
     (`layout_unqualified`, cause `header_transition`). Reset the worker's parser and output-identity mapping.
  5. Submit the held AU. Publish only error-free output that matches a real input and whose buffer is one of the
     recorded allocations.
  - **A `SOURCE_CHANGE` after the known IDR's own refuses the handle**, before anything after it is published. It may
    report a colour or crop change with the same backing; refusing those too is a choice of this contract. If
    the held AU itself caused it, this configuration cannot be validated this way: `layout_unqualified` (cause
    `pool_replaced`), without retrying the same probe.
  - **Deadline:** 1 s from open to step 5, else `layout_unqualified` (cause `validation_timeout`, or
    `drain_incomplete` when it passes during step 2). AUs that wait count against §7's byte and age limits. When those run out, the held AUs are dropped and counted, and one recovery
    keyframe is requested through the existing rate-limited coordinator.
  - **Measured for H.264 and H.265 at 800x480, 1280x720, 1920x1080 and 2560x1440** [M: E14, E15]: the decoder keeps
    its pool from the known IDR to a real IDR with other parameter sets, and steps 3-4 leave it clean. A class where
    it does not keep the pool is refused (`pool_replaced`). The per-pool check is not dropped silently.
- **Drain completion** (known IDR, end of stream, and changes detected before submission). The drain is complete:
  - when CAPTURE has returned `V4L2_BUF_FLAG_LAST` and every OUTPUT buffer queued at the request is back (the
    preferred basis, `v4l2_buf_flag_last`); or, without LAST,
  - when every expected picture has arrived exactly once, by timestamp (for the known IDR only its own; for a stream
    every accepted AU with a picture that has not come out yet), every such OUTPUT buffer is back, and nothing has
    been dequeued for the idle bound of **100 ms** (`kDrainIdle`; basis
    `all_expected_pictures_then_idle_without_last`). The L4T R39.2.2 decoder never sets LAST [M: E14]; the longest
    silence inside any measured drain was 29 ms [M: E15].
  - `V4L2_EVENT_EOS` is recorded but never completes a drain: a picture may follow it [M: E14].
  - With complete frames (**Decoder input mode**, below) no picture waits in the decoder. In the measured setup
    only (Jetson Orin, L4T R39.2.2, both controls, the non-reordering E15 clips) EOS came 0.31-0.32 ms after the
    flush instead of 6-20 ms [M: E15]; other streams and modes are not measured. LAST is still never set (#300), so
    the idle bound still ends the drain.
  - The flush's EOS may come out ahead of the open's `SOURCE_CHANGE` (the open's first event loop reads it before
    the drain exists). It is latched and given to the drain tracker when the drain is issued, so `drain_eos_event`
    reports it. A test pins that order.
  - An unknown, unmatched or repeated picture refuses the drain. One still incomplete at its deadline (1 s for the
    stream drains) is `drain_incomplete`: its missing AUs are counted lost and the handle is not reused.
- **Profile change.** A new `unit.profile` with an IDR (`docs/INTEGRATION-CONTRACT.md` §4) gives a new stream: the
  old one goes through §9's healthy shutdown, then a new one opens as above.
- **In-stream configuration change** (not expected from Android Auto; inferred, not measured). Both routes handle it by
  **reopening, not by reallocating on a live handle**:
  - **Detected before submission (the normal case).** The worker compares each AU's decoder configuration with the
    running one. Parameter sets may arrive before the IDR, so detection is codec-neutral, not "parse the SPS of each
    IDR". From the changed AU on, nothing reaches the old handle. The old handle is drained (**Drain completion**)
    and its pictures go to the mailbox in order. Then §9's healthy shutdown runs. What opens
    the new handle depends on the changed AU:
    - **It is an eligible random-access AU** (**Eligible** and the leading-picture rule below apply). It
      becomes the held AU. Apart from its own undecodable leading pictures, no AU is lost if this fits §7's limits.
    - **It is not** (parameter sets alone, or with a dependent picture such as a changed PPS and a P picture). It is
      not an entry point and no handle opens at it.
      - The worker keeps the new **active header set**: the latest content per parameter-set ID, on top of the old
        set's unchanged ones, bounded in bytes. Later header changes update this set. They are not a second change,
        because no reopen has started.
      - Headers sent just ahead of their IDR need no request. One recovery keyframe is requested through the existing
        rate-limited coordinator when the first AU with a picture that is not eligible arrives, or 500 ms after
        detection, whichever is first.
      - The changed AU's picture and every later AU with a picture are dropped until an eligible AU arrives. Each is
        counted once, as `dropped_stream_change`. An AU with parameter sets only updates the set and counts as
        consumed, not as a lost picture.
      - **Eligible:** a random-access AU of this stream with every header it references either in it or in the active
        header set. The missing ones are placed in front of it (its own win), so it is self-configuring when it
        becomes the held AU. One that still lacks a header is dropped and counted, and the wait goes on.
      - Pictures after the held AU that still reference pictures before it (leading pictures after an open-GOP
        random-access AU) are dropped and counted the same way.
  - **Missed, so the running V4L2 handle raises `SOURCE_CHANGE`.** Compressed input and references may already span
    the boundary, so nothing is injected into that handle and its capture queue is not reallocated. Stop submissions
    to it and keep the bounded intake for recovery. Leave OUTPUT streaming through the implicit CAPTURE drain to
    `V4L2_BUF_FLAG_LAST` (an empty LAST buffer is not a picture), then `STREAMOFF` OUTPUT and abandon the change.
    - Reconcile **all accepted AUs** against codec-aware output dispositions: those whose OUTPUT buffers had already
      returned without their picture, those still queued, and unsubmitted ones discarded before the recovery key. Each
      loss is counted once, as `dropped_stream_change`.
    - Close the handle under §9's retirement and fault bounds. Resume at the first unsubmitted
      eligible random-access AU, by the same eligibility, retained-header and drop rules. If there is none, request
      one recovery keyframe. Reopen at that AU, as above.
  - **Bounds.** One reopen per change. From detection to the first published new picture: 2 s after an eligible AU is
    available. The existing five-second retention runs from detection, in **both** branches above: if no eligible AU
    arrives in it, the result is a typed fault (cause `stream_change_key_timeout`), then §14's path rules. Headers
    and dropped AUs that arrive meanwhile do not restart it. A failed new open is a typed fault too. A second change
    during a reopen restarts it at the newest eligible AU and counts as one attempt; three attempts without a
    published picture are a fault.
  - **Old buffers.** A quarantined lease forbids reuse of its handle. The new handle is admitted only within §9's
    budget for live pools.
  - **Descriptor route.** It must detect the change before submission, because the decoder stalls otherwise
    [M: E10]. Its layout is reported per allocation, so it opens without the known-frame sequence (§3 rule 1 applies).
  - [M] V4L2 reallocation on one handle with no outstanding leases worked in four cases (E10). It stays evidence only:
    no shipped path uses it while §3 rule 2 applies.
  Any change the route has not qualified: fail typed and use the existing rate-limited recovery coordinator.
- **PR 4 tests**, with the validation itself running, on real hardware: size changes in both directions per codec,
  with at least four AUs queued on OUTPUT and reordered pictures pending, both detected before submission and forced
  through the missed path. Also:
  - a retained and a quarantined old lease; a new IDR with the same size and other parameter sets;
  - changed headers ahead of the eligible random-access AU, which does not repeat them (correct pixels in each case):
    headers alone, directly followed by an IDR (no keyframe request, nothing lost); and headers alone or in an AU with
    a dependent picture, followed by more dependent pictures before the IDR (exact drop counts, one request);
  - the same with no random-access AU for five seconds (typed fault; the drained old pictures are still delivered);
  - a failed and a timed-out validation; a `SOURCE_CHANGE` injected after step 2; a second change during the reopen;
    overlapping old and new pools.

  Pass: no picture from an unvalidated pool is published, the first published picture passes the pixel gate, every AU
  is delivered or counted, and the bounds hold.

## 9. Healthy shutdown and fault handling [P]

**Healthy shutdown:**
1. Stop admission and publication, invalidate outstanding wake-ups, return unused mailbox entries.
2. Get a render-thread **detach acknowledgement**: no new references after it.
3. Retire submitted leases. Once safe, destroy the textures, EGLImages and vendor import handles on their own
   graphics generation.
4. Release samples and exported fds as the adapter requires. The decode owner then tears down the pool and the
   decoder in the backend's documented order.

A retired pool can be reclaimed only after both GPU use and import ownership, and backend ownership, have resolved.
Healthy teardown has a **1 s** deadline.

**Faults:**
- **Cold decoder start.** Opening the CPU worker has a **20 s** deadline covering GStreamer
  initialization, probing and pipeline startup. Until the first matched output, open and outstanding backend
  handoffs charge the 20-second cold budget. Each handoff retains a **500 ms** minimum allowance.
  Time waiting for input, including a pump's requested wait, or between handoffs is outside the budget. A responsive decoder with no output uses
  the existing five-second AU retention, loss and IDR recovery rules. A stalled call returns
  `channel_decode_timeout`.
- **Warm watchdog.** After the first matched output, CPU worker handoffs have a **500 ms** limit while a
  backend call is outstanding. This stays in effect through subsequent IDR recovery.
  Render progress is watched whenever work is expected, including before detach and before any fence exists.
  The watchdog tells apart: paused or hidden, renderer blocked, fence unsignalled, decoder call blocked.
- **On timeout** (500 ms of no progress where progress is expected):
  - stop admitting work;
  - issue **one typed fault within 1 s**;
  - keep unsafe resources, and forbid requeue and same-handle reallocation.
- **Replacement.** Admitted only while adapter isolation and the total budget for live pools and bytes allow it.
  A closing or timed-out CPU worker whose backend has yet to return stays quarantined. New CPU worker opens
  return `channel_decode_quarantined` for the first **1 s** after the owner is stopped.
  An open still refused after that interval returns `restart_required`. Both refusals clear when
  the owner returns and releases the backend. The reference display exits with status 1 on an open
  refusal of `restart_required`, so process supervision can relaunch it. An operator quit preserves
  its exit status even if close reaches its deadline.
- **Restart.** If teardown is stuck, or a second fault would exceed the budget, the GPU path stops and reports
  `restart_required`. Recovery then goes to process supervision. Wedged-worker recovery is tested separately, under
  supervision.
  - **Host duty for any display on the zero-copy path (#366, #368).** Once a zero-copy teardown is unresolved, the
    process must not decode with NVIDIA again; `GpuPathState::process()->restart_required()` reports it. Today only the
    reference display (`tools/dummy-display/main.cpp`) acts on it. Its helpers `DecoderPathWatch`
    (`producer_endpoint.hpp`) and `TerminalReportExit` (`video_path_report.hpp`) are tool code, not library API. A
    display built on `DisplayController` needs the same behaviour:
    1. **Before any NVIDIA decoder open:** if the latch is set, don't open. Start the restart exit (step 4) instead.
       The reference display does this in its open callback, logging `restart_pending` as the local reason. Software
       decode is exempt.
    2. **After a replacement:** in `DisplayConfig::after_decoder_replaced`, return `restart_required` when the latch is
       set, so a live switch is never reported applied.
    3. **On every pump turn,** even with no switch pending:
       - poll retired owners without waiting (`join_retired(0)`);
       - if the latch is set, start the restart exit. A decoder fault or an owner that finished with a failed teardown
         sets it with nothing else outstanding.
       - if no owner is still running, report the path normally;
       - if an owner is still running within its bound (final pickup plus teardown plus one call limit), hold the path
         report, so a live switch stays `applying` until retirement is proven;
       - past that bound, mark the teardown overdue and start the restart exit.
    4. **Restart exit:** stop decoding and take no new work. Seal one terminal path result. On the wire it is
       [`ReportVideoPath`](INTEGRATION-CONTRACT.md#video-preferences) with the active projection token, an empty
       effective route and the cause exactly `restart_required`. The receiver rejects any other cause. The specific
       reason (`restart_pending`, `decoder_owner_outstanding`, `video_path_switch_unresolved`, …) goes only into local
       telemetry (`video_path_restart_required`). Arm an independent 500 ms timer that requests exit with status 1.
       - From the pump, retry delivery of that one result every 50 ms while it is pending.
       - Request exit early once it is delivered or rejected, the projection is gone, or the receiver is lost.
       - The timer asks the event loop to quit; shutdown work then runs before the process ends, so 500 ms bounds the
         exit request, not process termination.
  - Known limits of that exit, all needing a refused `REQBUFS(0)` or a stalled teardown:
    - Each delivery attempt is a synchronous D-Bus call. A hung receiver can block the GUI thread for that call's
      timeout, which also delays the 500 ms timer.
    - A result not delivered within the window makes the receiver see a display disconnect and settle the batch
      `cancelled` rather than `restart_required`.
    - The receiver doesn't acknowledge the result end to end.
- **Decoder error:** the generation faults. Today's typed errors (`channel_decode_failed`) and IDR recovery apply.
- **Consumer crash.** Process exit closes user-space ownership and lets the driver clean up. The receiver sees the
  socket close, as today. Reopen after a crash is qualified on its own.
- **Receiver restart.** The socket closes and the stream ends through the healthy path. The display re-registers
  (#214).

**As implemented in PR 4a (route A core, no hardware wiring).** `libaareceiver-consumer-gpu`
(`cmake/GpuVideoBackend.cmake`, headers in `include/aa/consumer/gpu/`) holds the rules of §2-§9 that do not need the
decoder or EGL. It includes no NVIDIA, GStreamer, EGL or Qt header, uses only the C++ library and the Linux UAPI
(`linux/sync_file.h`), and builds in host and cross builds. Nothing calls it yet, so no behaviour changes.
- **Paths and refusals** (`VideoPath.hpp`). `decide_video_path` never falls back from a named path; `automatic` takes
  the first ranked path that is runnable and eligible and records a cause for each path it passed over. The zero-copy
  status reports `not_built`, `runtime_missing` and `layout_unqualified` separately, in that order, and is
  eligible for `automatic` whenever it is runnable (§10). The backend's own switch, `AA_ENABLE_GPU_V4L2`, is OFF by
  default.
- **Descriptor** (`FrameDescriptor.hpp`). §3's checks are made with overflow-safe arithmetic. A non-zero crop origin is
  `crop_unsupported`. Colour follows §3, including the defaults for "unspecified". `same_layout` compares everything
  except the frame identity.
- **Allowlist** (`LayoutAllowlist.hpp`, `PlatformProbe.hpp`). Entries are keyed as rule 2 says. Each fixes the modifier
  and derives pitch, plane-1 offset and minimum allocation size from alignments; the reported `bytesperline` is never
  used. A lookup is refused `layout_unqualified` with one cause: `unknown_configuration`, `platform_unlisted`,
  `ambiguous_entries`, `fingerprint_changed`, `entry_not_approved` or `derivation_invalid`. Entries carry a status.
  A `provisional` entry is derived only by `find_for_qualification_harness`. The status travels through `check_pool`,
  and a production open (`OpenAdmission::production`) refuses a provisional pool as `entry_not_approved`. The shipped allowlist was empty in PR 4a;
  it now holds the 8 approved entries (§3, "Shipped entries"). The fingerprint comes from `/etc/nv_tegra_release`, the dpkg database, `uname`, the device tree, the
  loaded decoder library and the EGL vendor and version that the presentation library supplies. `check_pool` runs the per-pool checks (plane count,
  distinct allocations, sizes, offsets, no aliasing, one inode per fd across the pool, enough buffers for the reserve
  plus three credits). It assigns allocation IDs that are never fd numbers. A descriptor that names one fd under two
  allocation IDs is refused.
- **Opening a qualified-layout handle** (`QualifiedOpen.hpp`). §8 steps 0-5 form a state machine. The worker makes
  the V4L2 calls and reports what happened; the class decides what may follow. Each handle has its own instance.
  Identity (inode and size) is recorded per buffer index. Every dequeue carries its observed identity, which must
  match the recorded one exactly, and the restart is checked per index, so a swap or a resized allocation is caught. The causes are listed in the header.
- **Leases** (`FrameLease.hpp`). `mark_submitted` takes the graphics context, so one `ContextFinished` per
  participating context can be required. `retire` also takes a list of proofs. A proof comes from
  `FrameLease::finished`, taken after `glFinish`. It is bound to that lease and to the lease's latest submission on
  that context: a redraw makes it stale, and it never covers another lease.
  - Lease operations never call the backend. A released buffer waits as `returning` until the decode owner's next
    `acquire`, `poll` or `shutdown` requeues it. That happens after every fence of the pass has been seen, so a fault
    found later in the pass cancels it. Each return is decided again right before its own QBUF. A fault or stop
    cancels every return not yet issued, even while an earlier QBUF of the batch is blocked, without waiting for it.
    Only issued requeues are counted. `shutdown` stops admission before it polls, and it waits for any requeue in
    flight before reclaiming.
  - A pool dropped without `shutdown` closes each healthy export once. Exports that are still retiring or quarantined
    go to `keep_unresolved_exports`.
  - A fence is polled off the GUI and render threads (`CapturePool::poll`). A pending fence past 500 ms, an error
    status or an invalid fd quarantines the buffer and faults the generation.
  - After a fault, or once admission stops, nothing is requeued.
  - At the credit cap a fresh output is requeued unsampled and counted.
  - A colour change within a pool faults the pool.
  - Teardown closes each distinct fd once, and only when nothing is outstanding or quarantined. Otherwise, or past
    its deadline, it reports `restart_required`.
  - Ownership of an export (#354). The kernel answers each `VIDIOC_EXPBUF` with a new fd. NVIDIA's libv4l2 answers
    with its own fd for the buffer, the same number on every call, and closes it only when `REQBUFS(0)` frees the
    buffers, not at `v4l2_close`. The decoder asks for the first OUTPUT buffer twice to tell the two apart; against
    NVIDIA's library every fd it keeps (OUTPUT maps, pool exports) is its own `F_DUPFD_CLOEXEC` duplicate, and the
    library's fd is never closed here. Closing the node sends `REQBUFS(0)` on both queues first. Before this, the
    decoder closed the library's fds and never freed the buffers. The library then still listed those buffers under
    fd numbers that `nvv4l2decoder` and `nvvidconv` got next, so after zero copy an `nvdec_cpu` decoder in the same
    process failed with "NVMAP_IOC_DUP_HANDLE failed" and "NvVicCompose Failed" (`decode_failed`). Measured on the
    Jetson with `Hardware.NvdecCpuDecodesAfterTheZeroCopyPathInOneProcess354`.
- **Faults** (`Supervisor.hpp`). These hold §9's watchdog classification (hiding pauses only render progress; a
  detach stays watched), the one-slot latest-wins mailbox, and
  replacement admission within a pool and byte budget. A second fault while an earlier faulted pool is still live
  gives `restart_required`.
- **Evidence tool.** `tools/gpu-layout-probe/` is operator tooling run on the Jetson. It records what allowlist
  entries need: the product's canonical fingerprint in each row's `platform_fingerprint` JSON field; the
  capture format, crop, minimum buffers, granted count, and per plane its offset,
  inode and allocation size; the EGL modifier list; and a modifier × pitch sweep with PSNR against a software decode.
  It also runs §8's first measurement: STREAMOFF, then STREAMON without REQBUFS into a real IDR with other parameter
  sets. It builds with the product's fingerprint collector and public system headers, with libv4l2 loaded by
  `dlopen` in the probe process. The summary includes the fingerprint. When its identity is incomplete or the
  collector refuses, the row still reports diagnostic measurements and cannot report complete evidence.
  - The coded format comes from `VIDIOC_ENUM_FMT`: `HEVC`, or the `H265` that E3 recorded. `S_FMT` must keep it.
  - A pixel pass needs the requested number of frames (`--sweep-frames`, `--check-frames`), each imported and
    compared. A short decode is reported as insufficient evidence; the requirement is never shrunk.
  - `restart_pass` needs a complete drain with no timeout, no SOURCE_CHANGE after the restart, the same per-index
    identities, and the requested pictures with a pixel pass.
  - The restart clips must have different parameter sets, or the experiment is not run.
  - Identities after the restart are observed again with a fresh `EXPBUF`.
- **Left for PR 4b** at the time of 4a: see the blocks below.

**As implemented in PR 4b-1 (V4L2 backend, measured drain, bounded calls).** Nothing in the reference display calls it
yet, so no behaviour changes; the presenter and `--video-path` wiring are PR 4b-2.
- **Libraries.** `aareceiver-consumer-gpu` gains the drain rule (`Drain.hpp`), Annex-B inspection (`Bitstream.hpp`:
  NAL types, parameter sets, and from the SPS the coded and visible size, bit depth and VUI colour), the built-in
  known IDRs (`KnownFrame.hpp`), the backend call watchdog (`CallWatchdog.hpp`) and an operator's provisional
  allowlist file (`QualificationAllowlist.hpp`). `aareceiver-consumer-gpu-v4l2` (`src/consumer/v4l2_adapter/`) holds
  the stateful decoder and the session (`ZeroCopySession.hpp`). Both build in host CI against the public UAPI;
  `libv4l2.so.0` is loaded with `dlopen` (on the Jetson it resolves to NVIDIA's `libnvv4l2`). The presentation
  library's import and known-frame checker are `src/display/gpu_import/` (Khronos EGL and GL headers, linked to
  libEGL only).
- **Known IDRs.** One per class (H.264 constrained baseline and H.265 main, 8 bit, at the four sizes), encoded in
  software by `tools/gpu-known-idr/generate.py` and verified against the pattern with a software decoder
  (`consumer_gpu_known_idr`). Five 192x192 patches of random flat cells (corners and centre) on grey; the check
  samples each cell's interior through the real import and fails above 0.5% of pixels off by more than 8 levels.
  Each has **one reference frame**. The decoder sizes the pool from the DPB parameters: all-intra known IDRs (no
  reference frame) got a larger pool than the repository's baseline fixture needs, and its held AU replaced it [M:
  E15]. A stream whose parameter sets need yet another pool is still refused (`pool_replaced`); the phones' actual
  parameter sets have not been tried.
- **Colour** comes from the stream's SPS VUI (the decoder's own colour fields are not used, #279).
- **Allowlist.** An entry may fix explicit plane-1 offset and allocation size for one coded size (800x480). The
  qualification file only yields provisional entries. The shipped allowlist holds only approved entries (§3).
- **Session.** One decode owner thread makes every backend call. Intake is bounded (4 MiB, 5 s retention); frames
  reach the caller through the one-slot mailbox; the pending entry goes back before a credit is spent; capture pools
  are `MIN_BUFFERS_FOR_CAPTURE` + 4 (three credits and one in transit).
- **Entry points.** A held AU must carry, ahead of each slice, the PPS that slice references, that PPS's SPS and (for
  H.265) that SPS's VPS; otherwise a set with the same ID left by the known IDR would be used silently. An AU that
  does not prove this (including slice types the check cannot follow, a PPS ahead of the sets it names, a set forbidden
  bit, and in H.265 a non-zero layer ID or a zero temporal ID) is not an entry point. Geometry and colour come from the
  referenced SPS. The handle's configuration is the latest definition of each parameter-set ID.
- **Pool budget.** Capacity for a pool is reserved, on an upper bound of its bytes, before `REQBUFS(CAPTURE)` and the
  known-frame import, and corrected once the allocations are known. A reservation returns only with a decoder proven
  closed.
- **Known-frame retirement.** If the check handed the allocation to EGL or GL and returns no valid finish witness, the
  handle is refused and quarantined whatever the pixels said: the decoder and its exports are never closed, and the
  pool stays in the live budget as faulted.
- **Stream changes.** A parameter set that differs from the handle's (byte comparison; repeats are not changes) is
  detected before submission: drain, then reopen at that AU if it is a self-configuring random-access AU, else drop
  until one (`lost_stream_change`) and request a keyframe. A change the decoder reports (`SOURCE_CHANGE`) faults the
  handle, counts what was in flight and reopens at the next eligible AU. Three faults without a published picture
  stop the path. **Not implemented:** retaining headers sent ahead of their IDR, leading-picture drops, the 5 s
  `stream_change_key_timeout`, and the missed path's drain to LAST (this decoder never sets it).
- **Faults and hangs (#297 F2).** Every device call, and the known-frame check, runs under the call watchdog (the 1 s
  open deadline while opening, 500 ms after). A stuck call gives one fault, `restart_required`; `close()` returns
  within the teardown bound and the stuck owner's resources are never released. `CapturePool`'s backend lock is timed:
  `poll` never waits, `acquire` faults after 500 ms (`backend_call_blocked`), and `shutdown` reports
  `restart_required` at its deadline. After a stall nothing more is called on the device, no picture is published
  and an untaken one is withdrawn in the same step that makes the stall visible; a retiring generation is abandoned,
  never reported reclaimed. A decoder cleanup whose call stalls, even if it returns, keeps every export and mapping.
  The stall is the one fault of its open, with its cause.
- **Recovery already queued.** A handle that opens on an IDR queued before the fault takes what follows it, unless a
  unit was refused in between.
- **Retirement.** The retiring generation's picture still in the mailbox may be taken for 100 ms; then it goes back
  unused. Only after that is detach announced to the presenter (`on_detach`, §9 step 2) and the 1 s teardown started.
- **Drain budget.** The 1 s of an end-of-stream drain runs from `end_of_stream()`, a change drain's from its
  detection, including any wait for an OUTPUT buffer to carry the flush (`EAGAIN` is retried); a drain not seen
  complete before it is `drain_incomplete`, and no handle is opened past an expired end of stream.
- **Decoder input mode (it used to hold pictures).** By default the decoder reads OUTPUT buffers as a byte stream and
  finishes a picture only when the next access unit arrives (two AUs for the POC type 0 baseline fixture). Delimiters,
  an end-of-sequence NAL and the public display-delay controls (refused) do not change that [M: E15]. Two NVIDIA
  controls do. `StatefulDecoder::open()` sets them with `VIDIOC_S_EXT_CTRLS` (codec class) between `S_FMT(OUTPUT)`
  and `REQBUFS(OUTPUT)`. `S_CTRL` is refused. That order is what was measured on R39.2.2, where the CAPTURE format is
  only read after `SOURCE_CHANGE`; NVIDIA's reference sets both plane formats first, which this code does not. The
  controls last for the handle, restarts included:
  - **Complete frames, always.** `DISABLE_COMPLETE_FRAME_INPUT` (`0x990b03`) set to 0: every OUTPUT buffer is one
    whole access unit, decoded as soon as it arrives. With the decoded picture buffer kept, this removes the one-AU
    hold for POC type 2 streams; the POC type 0 baseline fixture still waited one AU until `DISABLE_DPB` was set too
    [M: E15].
  - **No decoded picture buffer, only when the parameter sets prove it is not needed.** `DISABLE_DPB` (`0x990b04`)
    set to 1 removes the POC type 0 hold. NVIDIA documents it for single-reference streams, so the verdict
    (`AccessUnitInfo::dpb == DpbVerdict::skippable`, taken over every SPS the held AU carries and, for H.265, every
    PPS) needs both decode order and one reference, and a SPS that is sound:
    - *Sound* means the whole SPS is read to its `rbsp_trailing_bits` with nothing after them, its emulation
      prevention is valid, and every range the parser meets holds: scaling-list deltas, VUI chroma location, timing
      fields, HRD counts, restriction fields, `max_dec_frame_buffering >= max_num_ref_frames` for H.264, and for H.265
      the sub-layer ordering values (each in range, none shrinking towards the higher sub-layers) and no SPS
      extension. It also means nothing reserved, unknown or self-contradicting: a "shall" of the specification that
      the SPS breaks gives `unproven`, never a verdict. H.264: `reserved_zero_2bits` behind the constraint flags 0,
      a `profile_idc` the parser knows, a `level_idc` of Table A-1 whose MaxDpbFrames at this picture size covers
      `max_num_ref_frames` and `max_dec_frame_buffering`, `aspect_ratio_idc` 0-16 or 255, `video_format` 0-5. H.265:
      `general_profile_space` 0, `general_profile_idc` 1-11 with the reserved bits of profiles 1-3 clear, reserved
      sub-layer bits 0, `sps_temporal_id_nesting_flag` 1 with one sub-layer, a known `general_level_idc` whose
      MaxLumaPs holds the picture and whose MaxDpbSize (A-2) holds `sps_max_dec_pic_buffering_minus1 + 1`, coding
      and transform block sizes in range with the picture a multiple of the minimum coding block, PCM fields in
      range, and every reference picture set within the buffer (below). Geometry and colour parse as before; a
      damaged tail, or any of these, only leaves the verdict `unproven`.
    - *Decode order*: H.264 `pic_order_cnt_type` 2, or a VUI `max_num_reorder_frames` of 0. A baseline `profile_idc`
      is **not** proof: it bars B slices, but POC types 0 and 1 can still put I and P pictures out of decode order
      (an all-I Constrained Baseline stream in POC order 0, 4, 2 is displayed 0, 2, 4). H.265: `sps_max_num_reorder_pics`
      0 at **every** signalled sub-layer.
    - *One reference*: H.264 `max_num_ref_frames` at most 1. H.265 `sps_max_dec_pic_buffering_minus1` at most 1 at
      every signalled sub-layer, no short-term reference picture set naming more than one picture (inter-predicted sets
      are derived by equations 7-61 and 7-62, where an entry whose shifted POC is 0 drops out; a set longer than
      `sps_max_dec_pic_buffering_minus1`, which could not be held beside the current picture, is malformed:
      `unproven`), no long-term pictures, and every PPS of the AU with default active reference counts of one (`num_ref_idx_l0/l1_default_active_minus1`
      0). Slice headers can override the counts and carry their own sets, but a conforming slice cannot name more
      pictures than the buffer holds, which the first rule bounds. x265 zerolatency states a buffer of three, so its
      streams keep the buffer; complete frames alone gave them no hold in the measured clips.
    - Anything else keeps the buffer: `may_reorder`, `several_references` or `unproven` (any doubt). A B-frame
      stream with `DISABLE_DPB` comes out in decode order (wrong pictures, no error flag).
    - POC type 2 streams have no hold with complete frames alone, so the stricter rule costs little there; it
      matters for POC type 0 (the baseline fixture and, if its SPS says so, a phone).
  - **One whole picture per OUTPUT buffer, enforced at ingress.** In complete-frame mode a picture split over two
    buffers decodes into wrong pixels with no error, and two pictures in one buffer share one timestamp and one
    in-flight record. The receiver forwards each media body with any cached codec headers in front, and the AU
    contract alone does not guarantee that a body is one picture. `ZeroCopySession::submit()` therefore inspects
    every unit (`PictureFraming`): bytes that do not start at a start code (the rest of a NAL), a unit whose first
    picture has no slice at macroblock 0 (`first_mb_in_slice` 0; H.265 `first_slice_segment_in_pic_flag`) or has an
    unreadable first header, a second picture, or any slice behind an access unit delimiter that followed a picture.
    A new H.264 picture is found by H.264 §7.4.1.2.4, not by `first_mb_in_slice`: a change of `frame_num`,
    `pic_parameter_set_id`, `nal_ref_idc` being 0, `pic_order_cnt_lsb` or the delta POC fields, IDR-ness or
    `idr_pic_id`, or (without redundant slices) a second slice at macroblock 0. So Baseline arbitrary slice order
    (slices 40 then 0, or 1 then 0, of one picture) is one picture and is accepted. Reading `frame_num` and the POC
    fields needs the SPS and PPS, which a P unit does not carry: the session keeps a `SliceContext` (the slice-header
    fields of every SPS and PPS the stream defined) and gives it to every inspection. A unit whose slice headers
    still cannot be followed falls back to macroblock 0: a second slice there starts a picture. H.265 uses
    `first_slice_segment_in_pic_flag`, which is exact. Several slices of one picture, parameter sets alone, or a
    delimiter alone are fine. A unit that fails is **refused
    with a typed fault, never reassembled**: it does not reach the decoder, the path stops with
    `codec_unsupported` (cause `access_unit:split_picture` or `access_unit:several_pictures`; the display exits,
    as for an unsupported colour), and the report's `last_refusal` names it. Reassembly could not be bounded
    without waiting for the next unit, which would bring the hold back; switching the session to byte-stream mode
    would rely on decoder timestamp behaviour that has not been measured, and the old mode did not decode such
    streams either (the continuation's record never matched a picture, so the handle faulted). The
    first half of a split picture (slices from macroblock 0 on, the rest in the next unit) is indistinguishable from a
    whole picture: where a slice ends is known only by decoding it. So it is decoded and may be shown, damaged or
    concealed by the decoder, before its continuation shows the split (that unit has no slice at macroblock 0, or
    starts a new picture); at most that one picture was shown wrong, and the stream stops. `queue_output()`
    still copies each unit into exactly one buffer and refuses a unit that does not fit, never splitting it.
  - **A slice must name a parameter set its handle knows (#316).** A handle knows only the sets of the unit it
    opened from (a change reopens, so never those of the handle it replaced). The handle that would decode a unit
    is the current one, or for a unit that brings new sets the one reopened from that unit's sets alone. A unit
    with a slice naming a PPS outside them, or a PPS whose SPS (H.265: whose VPS) is outside them, never reaches
    the decoder: the owner drops it, logs one `gpu_access_unit_dropped` line (cause `unknown_parameter_set`),
    counts it in `lost_unknown_parameter_set` and raises the usual loss (`awaiting_idr`, `ipc_consumer_rejected`
    from `pump()`), so the caller requests an IDR as for any lost unit. **Recovery always uses a fresh handle:** the
    current one drains and retires at once, and the next self-configuring IDR opens a new one through the normal
    open path, from that IDR's own sets alone. No definition of the old handle's, nor of the dropped unit's,
    survives the episode, even when the recovery IDR carries only a subset of the old sets. Units between the drop
    and that IDR are lost to the reopen (`lost_stream_change`). An IDR already queued behind the dropped unit is
    that recovery: the open clears `awaiting_idr` again unless a unit was refused since. The third episode within
    `timing.unknown_set_window` (`kUnknownParameterSetWindow`, 10 s) stops the path with `codec_unsupported` (cause
    `access_unit:unknown_parameter_set`). A healthy stream has no episodes. One that keeps naming sets it never sent
    has one per recovery, and an IDR request is answered in well under a second, so three come within a few
    seconds; isolated damage, minutes apart, never adds up.
  - **The built-in picture runs under the same mode.** The controls last for the handle, and the built-in known IDR
    (§8 "Opening a qualified-layout handle") is decoded on it before the stream's first access unit. So
    `DISABLE_DPB` is asked only when the stream's SPS **and** the known IDR's own SPS prove it
    (`inspect_access_unit()` of the known access unit, `skippable`); otherwise the handle opens with the buffer kept.
    The built-in H.264 IDRs are `skippable`; the built-in H.265 ones state a buffer of three (`several_references`),
    so a single-reference H.265 stream keeps the buffer until H.265 pictures with a single-reference SPS are
    built in. The alternative, a handle opened with the buffer kept for qualification and switched afterwards, does
    not exist: the control is set before the buffers are requested and is not changed on a running decoder. The
    qualification semantics (same decoder, same restart, no reopening) stay as they were.
  - **Refused controls are not a fault.** The open goes on with what the decoder keeps. Each refused control is
    logged as `gpu_decoder_control_refused` with `control`, `errno`, the settings that are in effect
    (`complete_frames`, `disable_dpb`: `applied`, `refused` or `not_requested`) and `input_mode`, and counted in the
    report. Three outcomes besides both applied:
    - `held`: complete frames refused, `DISABLE_DPB` refused or not asked. The default mode, today's hold.
    - `held_dpb_off`: complete frames refused but `DISABLE_DPB` asked and taken. The hold is still there, with the
      buffer off: pictures arrive in decode order, which the verdict showed to be the output order. This is not the
      default mode.
    - `partial`: complete frames taken, `DISABLE_DPB` refused. The decoded picture buffer is kept, so pictures stay in
      output order and safe, and a POC type 0 stream keeps the reorder hold. A stream with no reordering (POC type 2,
      or none stated) MAY come out before the next access unit, but this is not promised: measurement E15 (a POC
      type 0 Baseline stream with zero reorder frames) still showed up to one AU of hold with the buffer retained.
      The refusal is logged (`gpu_decoder_control_refused`, `input_mode: partial`) and the handle is not
      qualified in that mode. The code does not change the mode of a refusal, or leave `automatic`'s path for it.
  - `gpu_open` logs `complete_frames` and `disable_dpb`, and the SPS facts and verdict: `profile_idc`, `poc_type`,
    `max_num_reorder`, `max_references` (-1 when not stated) and `dpb_gate` (`skippable`, `several_references`,
    `may_reorder` or `unproven`).
  - `MAX_PERFORMANCE` is left out: it does not help latency and it changes `MIN_BUFFERS_FOR_CAPTURE`.
  - A changed SPS reopens the handle (a parameter set the handle does not run with), and the new open decides its
    own mode: a stream that starts to reorder goes from `DISABLE_DPB` applied to not requested. A test pins it.
  - With both controls, every non-reordering clip measured returns picture N before AU N+1 is queued, 6-22 ms after
    `QBUF`, against 105-200 ms before. Pixels and the capture layout are unchanged [M: E15]. The phone streams' POC type, reorder depth and reference count still need a
    live run (#79): the new `gpu_open` fields record them, and a phone SPS that is POC type 0 without a
    `bitstream_restriction` of 0 keeps the buffer, so keeps one picture of hold.
- **Left for PR 4b-2:** the presenter (import cache, fences, `ContextFinished`), the display decode session and
  `--video-path=gpu_zero_copy`.

**As implemented in PR 4b-2 (presentation and wiring).**
- **Presenter** (`src/display/gpu_import/ZeroCopyPresenter.hpp`, no Qt): one pending picture, latest wins; the
  displayed lease is marked submitted before every pass that samples it; after the pass, one native fence
  (`EGL_SYNC_NATIVE_FENCE_ANDROID`, flush, dup, destroy) or, without the extension, a `glFinish` proof; a failed
  fence voids the earlier one and the replacement falls back to `glFinish`. Imports are cached per
  `(graphics generation, capture generation, allocation)`, rebound for each new picture of an allocation, and
  destroyed after `glFinish` when their generation is detached. Detach, hide and clear release the displayed lease
  on the render thread, woken by a render job even without a new frame. A live context going away finishes and
  retires; a lost one keeps only covered leases and quarantines the rest.
- **Render acknowledgement.** While it holds an import of a capture generation, the presenter holds that pool: the
  decode owner cannot reclaim it or close its exports. The hold is released only when every EGLImage and texture of
  the generation is gone. An image is destroyed on the display that owns it; a texture name only under its own share
  group, or it went with that group. Under a replacement context that shares nothing with it the hold stays, and the
  teardown deadline decides.
- **Shutdown.** Decode owners and the presenter reach telemetry only through an endpoint that is disabled before the
  writer goes. A render fault latches restart-required there as it is raised, also from the window's teardown after
  the event loop returned. If an owner is still running 1.5 s after teardown, or the renderer or decoder path requires
  a restart, the run exits restart-required and its log has no `telemetry_complete`.
- **A window that cannot render** runs no render job (Qt deletes it) and may keep its scene graph. A stop,
  disconnect or minimize then invalidates the scene graph, which releases on the render thread. Scene-graph
  persistence is turned off only for that, and restored once the window is exposed again (or the item leaves it).
  Qt reports no change of the setting, so a host that sets it off while the item has it off is overwritten.
- **Retried releases.** The item's 100 ms check tries a release still owed again (a detach whose `glFinish` gave no
  proof, with or without another frame) once per tick through the window still attached to the scene. A queued
  release job checks that its window is still attached before it runs. Attaching to a different window faults the
  scene and disables further attachments and release jobs until restart. The original window still cleans up its own
  node. For a window that cannot render, retries run only while the item has a node there, for at most 10 ticks,
  until something new is owed.
- **Qt Quick** (`ZeroCopyNode`, in the shared `VideoItem`): a `QSGRenderNode` with `samplerExternalOES` on an OpenGL ES
  context. GL calls run under the call watchdog; a stuck call, a visible picture no pass takes for 500 ms, a frame
  the node rendered in that Qt has not submitted and swapped within 500 ms, a blocked window teardown (500 ms),
  or a move to a different window (`video_window_changed`) is a render fault (`restart_required`, exit as `gpu_upload`).
- **Selection.** `--video-path=gpu_zero_copy`, the same choice in the control API, or the API's `automatic` (§10;
  the display's own `--video-path=automatic` keeps today's CPU rule). Without `AA_ENABLE_GPU_V4L2` it is refused
  `not_built`. Otherwise it needs EGL on X11 (`QT_XCB_GL_INTEGRATION=xcb_egl`, set if unset), libv4l2, the decoder,
  the platform fingerprint and an allowlist entry for every offered profile; any failure is a typed refusal before
  start, and the platform fingerprint is printed with it. The default allowlist is the shipped one (§3, "Shipped entries"):
  the 8 approved classes on their exact platform. Anything else is refused `layout_unqualified`, with its cause.
- **Qualification runs.** `--gpu-qualification-allowlist=FILE` (only with this path) uses the file's provisional
  entries instead, with the harness's admission; the run says `QUALIFICATION RUN` on stderr and
  `"admission":"qualification_harness"` in telemetry. A file cannot carry approval, and nothing reads one without the
  flag. Older provisional files with fingerprints that lack the module and decoder library identity are deliberately
  refused as `fingerprint_changed`. Regenerate them on the target Jetson in its desktop session with the updated
  `aa_gpu_hw_test` hardware exporter from a test build configured with `-DAA_ENABLE_GPU_V4L2=ON`. Set
  `AA_GPU_HW_TESTS=1` and `AA_GPU_HW_ALLOWLIST_OUT=FILE`, and run the test with
  `--gtest_filter=Hardware.WritesTheEvidenceEntriesAsAQualificationAllowlist`.
- **Telemetry.** `video_decode_completed` (copies 0) at the decoder, for every decoded picture; `video_presented` at
  the queued swap with `drawn_ns`; `video_zero_copy_disposition` for every picture not presented, from the decoder
  side (mailbox, credits, retirement) or the presenter; `video_fence_seen` when the fence of the first pass that drew
  a picture is observed signalled (polled by the decode owner), or at its `glFinish` proof. Each carries `stream_id`
  and `capture_generation`. `video_fence_seen` is best effort and its absence has no record of its own: it is
  missing when that first pass got no fence or proof (a later redraw is never reported instead), when the watched
  fence could not be duplicated, ended in an error, was pushed out by the 16-fence bound, or was still pending when
  the pool stopped being polled. A picture gets one terminal record: a failed import or draw that a later pass makes
  good is only counted, and `failed` is its disposition only if it retires without a swap. The session's `gpu_open`,
  `gpu_drain`, `gpu_fault` and pool records go with them.
  With a display pacing log set, every picture the presenter was given also gets its §12 record.
  A deadline rejection before presenter handoff ends in a single `video_zero_copy_disposition` with
  `disposition=withheld` and `cause=presentation_deadline` (or `missing_deadline` after eviction).
  Software and GPU upload use `video_withheld`. Both records include the controller's cumulative
  `frames_withheld`. Withheld pictures count as drops in perf and never as paints in drive smoke.
  **Not implemented:** the HUD beyond the frame rate.
- **Held decoder, live (2026-12-05, wireless 720p30) [M].** The "Measured limitation" hold also costs A/V: signed A/V was 57 ms at
  p50 and 120 ms at p99 (19 and 34 ms on the CPU path), and submit-to-decoded 44 ms at p50 (6 ms). That hold fix
  (`DISABLE_COMPLETE_FRAME_INPUT` + `DISABLE_DPB`, #315) subsequently landed and is documented in §9 above and §A E15. Releasing each unit early at the receiver was also tried live and is not in
  the code: on audio pairs covering 43% of the run, -2 ms at p50 and 35 ms at p99, but 7 pairs above 90 ms (up to
  173 ms), each where the next unit arrived late just after the phone started audio.
- **Presenter pickup.** On the measured setup (Qt 6.4) Qt holds a window update request for 5 ms before the render
  pass; other versions and screens differ. When two pictures leave the decoder close together, the 5 ms pump offers
  them one tick apart and the one-picture presenter replaces the first before any pass takes it: 66 pictures in the 300
  s run above, and 332 in the early-release trial, where pairs were common. On this path the display sets
  `QT_QPA_UPDATE_IDLE_TIME=0` if unset (`update_idle_ms` in `gpu_zero_copy_runtime` is the configured override, `null`
  when the variable holds no number). The presenter, its one pending picture, leases and fences are unchanged. With the
  setting, a later run of that trial lost 2 pictures, with a minimum painted rate of 28.5 fps. It has not been run live
  without the early release.
- **Sampling.** Nearest when the picture is drawn 1:1 (as the known-frame check samples it), linear when scaled.
- **Not yet covered** (§16): gate 2 (copy harness; the path makes no application copy by construction but that is
  not measured), gate 4's blocked-detach and healthy-teardown timings in the display, gate 5 in full (resizes,
  reordered pictures, the §8 change matrix), gate 7 measured over a run, the real scene of §10, live phone runs, and
  PR 8-10.

## 10. Presentation modes and default eligibility [P]

Each path maps to one of #85's modes. The three GPU paths use the same Qt Quick item.

| Path (#85 mode) | What runs | Copies |
|---|---|---|
| `software` (A) | OpenH264, CPU conversion, raster paint. Today's qualified baseline | today's CPU copies |
| `nvdec_cpu` (B) | NVDEC → system memory, CPU conversion, raster paint. Today's `nvidia` backend | today's CPU copies |
| `gpu_upload` (C) | NVDEC → `nvvidconv` → system memory → GL texture upload; YUV→RGB in a shader. It samples no decoder allocation, so it needs **no layout, no DMA-BUF import and no §15 decision** | every CPU copy and every GL upload, counted per frame |
| `gpu_zero_copy`, presented `direct` (D) | `QSGRenderNode` samples the decoder's exported allocation | zero decoded-pixel maps, CPU copies, uploads and readbacks **of real stream frames**. The known-frame readback at each open (§8) is recorded separately, with its latency |
| `gpu_blit` (D with a GPU copy) | Samples the **same** allocation as direct, so it needs the same layout and import, writes an RGBA8 target, which a `QSGSimpleTextureNode` draws | one GPU copy per blit performed, **including a blit discarded before swap**; reported by unique frame and reason |

- **`gpu_blit` is not #85's mode C.** It exists for Qt compositing. `gpu_upload` is the issue's comparator, and the GPU
  presentation left when the DMA-BUF layout or import is not qualified.
- **Delay of `nvdec_cpu` (#493).** Measured before the change, 1080p60 from the A26 over Wi-Fi,
  600 s, median per picture from `video.sock` to the paint: 29.7 ms on `nvdec_cpu`, 11.0 ms on zero copy.
  - NVDEC, `nvvidconv` and their threads take 8.9 ms (push to the **appsink's** pad; `sink_pad_observed_arrival_ns`
    is not the decoder's). It is the same however long the next picture takes to come, so neither `h264parse` nor
    the decoder waits for it. The whole zero-copy decode takes 5.4 ms.
  - The decoded picture then waits 5.3 ms for the GUI thread's next pump, and 14.1 ms pass from the copy to the end
    of the paint, mostly on that same thread. The raster conversion is therefore vectorised and reuses its image.
  - `disable-dpb` on `nvv4l2decoder` is not set on this path, so a stream the decoder holds back (for example POC
    type 0) keeps that hold. The measured A26 stream had none.
  - Leave `enable-full-frame` alone: in a public copy of NVIDIA's plugin source the element always asks for complete
    frames, and that property turns it off.
- **`gpu_upload` rules.** Planes are uploaded as separate 2D textures, with stride handled on upload. The shader uses
  the delivered frame's `matrix` and `range` (§3, "Colour"). Frames come from the CPU adapter, so §4's fence rules apply only to
  its textures and upload buffers: none is rewritten until its last draw is covered. The pixel, telemetry and
  scene gates are the same as for the other GPU paths. 8-bit only in v1; 10-bit is refused (`codec_unsupported`).
  - The CPU worker hands off immutable, strided system-memory I420. Copy counters count application row
    copies and their visible bytes, and upload counters count texel-bearing GL calls, including failed attempts.
    Internal plugin and graphics-driver copies are outside these counters and require the §16 harness.
  - On OpenGL contexts without EGL native-fence export, the upload path covers each pass with a checked
    `glFinish` completion proof. An attempted native fence that fails faults the renderer.
  - The H.264 SPS VUI takes precedence, followed by parser caps. Decoder caps fill remaining fields. The
    NVDEC BT.601 defaults leave unspecified matrix and limited range to the §3 fallback. Decoder disagreements
    with signalled values emit one `video_colour` record per decode session and use the stream values.
    On the NVIDIA path, `nvvidconv` converts NVMM surfaces to limited-range BT.601 system-memory I420 for any
    stream with a signalled matrix or full range, while leaving streams with no matrix and non-full range
    unchanged (#474); `UploadFrame::matrix` and `range` publish the delivered pixels' colour rather than the
    pre-conversion stream colour.
    A midstream change that affects rendering is refused as `colour_unsupported` until the CPU adapter can
    associate colour metadata with reordered output.
- **Flags.** `--video-path=automatic|gpu_zero_copy|gpu_blit|gpu_upload|nvdec_cpu|software`, one value per row.
  `--gpu-qualification-allowlist=FILE` accompanies `gpu_zero_copy` in hardware tests only (§9, "As implemented in
  PR 4b-2").
  - The existing `--decoder-backend` keeps its meaning when `--video-path` is absent: `software` is A, `nvidia` is B,
    and `automatic` is today's rule. The control API's `automatic` is the separate choice described below.
  - Giving both with conflicting values is a usage error.
  - Every log, report and telemetry record carries the effective path, so a comparison never mixes rows. When no path runs (before an API-planned display opens a decoder, or after a refused open) the reference display's records carry `"video_path":null` (#348).
- **Environment.** All three GPU paths need the OpenGL RHI; `gpu_zero_copy` and `gpu_blit` also need EGL on
  X11 [M: the import failed under GLX in the tested configuration, E11].
- **Qt builds.** 6.4.2 for the reference display; 6.8.3 or 6.11.3 for infotainment. The spike ran standalone builds
  of all three (E11).
- **`automatic` uses `gpu_zero_copy` with 1080p60 (owner decision, 2026-12-11, #186).** The owner decided to switch the
  control API's `automatic` from software with a 720p30/480p30 offer to this path with 1080p60 offered, once the
  2-hour Wi-Fi qualification passed. That soak passed at 720p30. The decision replaces the rule below for this one path.
  - **When.** The backend is built (`AA_ENABLE_GPU_V4L2`), its runtime is present, and the exact platform, codec
    and size have an approved layout entry (§3) for 1080p60, 720p30 and 480p30. The reference display checks this
    before projection and reports it (`ReportVideoSupport`). Anything else plans `software` and the baseline offer,
    with the cause. So does a failure to open, which also replaces a phone session that was offered 1080p60.
    [Automatic video](INTEGRATION-CONTRACT.md#automatic-video) has the rules.
  - **`nvdec_cpu` is not `automatic`.** A display that reports it usable and has it chosen explicitly gets the same
    1080p60 offer (#483), but `automatic` never plans it. It works live with an A26, but the reference display's
    `nvdec_cpu` path is not qualified at 1080p60 (#493).
  - **Not run at the time of the decision.** None of these is claimed as passed: any live 1080p60 phone run, on USB
    or Wi-Fi (A/V, 1800 s and 7200 s soaks included); the synthetic gates and targets of §16; and the real-scene
    gates below.
  - **Builds.** `AA_ENABLE_GPU_V4L2` is still OFF by default. The package for the owner's own Jetson is built with it
    ON (owner decision, 2026-12-28, #191). What is shipped to anyone else is still open (§15). A build without it
    reports `not_built` and stays on software.
  - **Baseline.** `software` stays the operator baseline and can be chosen explicitly.
- **Becoming the default.** For every other mode, and as the outstanding evidence for `gpu_zero_copy`: a mode becomes
  eligible for `automatic` only after the synthetic gates (§16), the real-scene gates below, and the live gates that
  apply. The real scene is the infotainment app with MapLibre animating, at 1080p60. It must pass:
  - the pixel gate on the item's region;
  - clip, opacity, stacking and scaling;
  - hide and show; context recreation;
  - the touch rectangle; the effects the mode supports;
  - the map's cadence within 10% of a reproducible animation baseline under the same workload;
  - one hour with fd, import and quarantine counters back at their baseline.
  If `gpu_zero_copy` fails something `gpu_blit` passes, `gpu_blit` is the candidate; the same holds for `gpu_upload` after
  `gpu_blit`.

## 11. Telemetry and presentation identity [P]

- **Identity.** Every point carries the AU's frame, sequence, schedule, `stream_id` and generation.

| Point | Definition |
|---|---|
| `submitted_ns` | AU handed to the decoder (QBUF or push returned) |
| `decoded_ns` | Decoder handed the frame out (DQBUF or pull returned). This is `video_decode_completed` for GPU paths |
| `drawn_ns` | First successful scene draw of that frame: the render pass that samples it (direct) or draws its blit target. Blit issue and completion are recorded separately |
| `queued_ns` | `QQuickWindow::frameSwapped` after that draw: the swap is **queued**, not on screen |
| `fence_seen_ns` | Fence observed signalled. It includes polling delay, and its order relative to `queued_ns` is not fixed. The line itself is written by the render thread at the next swap or context release, never by the watchdog, and each write runs under its own 500 ms deadline (`telemetry_delivery_timeout`). If telemetry stalls, at most 32 observations wait; `observations_lost` on the next line counts the ones dropped, and the log is incomplete |
| scanout | Unmeasured under X11 compositing [M: E11] |

- **One presentation per frame.** It is emitted once for each frame that was drawn successfully and queued.
  Redraws, hidden frames, failed frames and unrelated swaps are excluded. Every matched frame has ordered timestamps
  for the stages it reached. A frame missing a stage is accounted for by its disposition: superseded, dropped,
  failed or hidden.
- **Today's raster endpoint.** `video_presented` is taken right after `QPainter::end()` in `paintEvent`
  (`src/display/qt_adapter/ProjectionWidget.cpp`) [M].
- **Dual instrumentation.** Qualification runs the raster paint-end endpoint and the GPU `drawn`/`queued`/`fence`
  endpoints under the same input schedule, with the definitions named in the evidence. The A/V gate uses one
  endpoint; the owner approves which, after the dual comparison.
- Events go through the telemetry writer, off the GUI and render threads (#84).

## 12. Pacing [P]

- **#256 is a code dependency of PR 7.** The receiver's content-time release is the only jitter hold. The consumer
  adds none: the GPU mailbox is one slot, and the presenter draws the newest frame at its next pass.
- **Staleness** is judged against the frame's scheduled content deadline, not its arrival.
- **Supersession** is measured by cause. Counts alone cannot show a vsync phase collision.
- **Swap-wait yield policy** (`__GL_YIELD`) is a deployment configuration. It is measured in the real scene before
  it is chosen [M: one default-yield run fell to 46.26 fps, E11].
- **PR 7 tests:** schedule replay, clock discontinuity, late bursts and video smoothness, with the A/V gates
  unchanged.

**As implemented in PR 7.** It records pacing evidence; it changes no presentation, release or A/V behaviour, and
with the pacing logs off (the default) no output of the receiver or the display changes.
- **No consumer hold.** The presenter keeps one pending frame and draws the newest at its next pass; nothing is
  delayed or dropped by pacing. The CPU raster path (`ProjectionWidget`) already behaved this way.
- **Zero-copy passes never overlap (#490).** The GUI thread reads `video.sock`, and under Qt's threaded render loop
  every window update makes it wait until the render thread has finished the pass before, swap included. With a full
  swap queue that is a whole refresh. On the A26 at 1080p60, 382 of the 409 pictures read over 7 ms after they were
  sent were read within 1.5 ms of a swap's end. Each such wait could also add a pass that redrew the old picture, and
  the pictures around it replaced each other. `PassGate` holds the window's updates back while a pass is in flight
  and asks for one when it ends. The presenter still keeps one pending picture and draws the newest.
  - While pictures flow, the HUD's 500 ms refresh is drawn with the next picture. On its own it took two refreshes a
    second, more than 60 Hz has at 60 pictures a second.
  - A swap queue that has filled does not drain at one picture per refresh, and shows every later picture up to two
    refreshes later in the simulated screen. After about half a second of mostly blocked swaps, passes stop for
    one refresh and until the next picture after it, two refreshes at most. The newest picture is then drawn; the one
    or two it replaced are the cost. If the first pass after that still blocks, the next try waits twice as long, up
    to about 16 s.
  - No picture is held otherwise, and no queue is added. `gpu_upload` shares the window code but not the gate.
- **Opt-in, isolated evidence.** `AA_RECEIVER_PACING_LOG=PATH` and `AA_DISPLAY_PACING_LOG=PATH` each open a separate
  file written by its own bounded ring and writer thread (`include/aa/diagnostics/PacingLog.hpp`). The hot path
  copies a small fixed record under a short lock, with no I/O, formatting or allocation, and never waits: a full
  ring drops and counts. Each file ends with `pacing_log_end`, its drop count and `io_errors` (records whose write
  failed and failed flushes, sticky: a later good write does not clear it). A file without that line, or with
  `io_errors` or `dropped` above 0, is incomplete. Nothing goes to stdout, the
  receiver's media log or the display's telemetry writer. Unset, there are no records and no pacing work.
- **Receiver records** (`video_release`, `tools/wired-receiver/VideoOutlet.hpp`): for each held frame, the AU id that
  crosses the video socket, the wire timestamp, `stream_epoch`, the slot it computed (#256: content time + hold),
  arrival and release. No IPC field is added and the A/V correlation stamp is unchanged.
- **Display records** (`video_outcome`, `include/aa/display/PresentationPacing.hpp`): exactly one per frame the
  presenter was given, tied to its own pending frame: `presented` (the paint that drew it), `superseded` (replaced
  before any pass drew it, with the replacement) or `discarded` (dropped at a stream end). Each carries the AU id,
  wire timestamp, stream generation at offer (`DisplayController` numbers decode sessions through
  `FrameTarget::on_video_stream`; a frame pending across a profile reopen keeps its generation and is still
  painted), mailbox entry, the oldest frame owed a pass, the last pass and the screen's refresh at that moment
  (`null` when unknown). The last pass is the phase anchor: a refresh change (to unknown too), a stream boundary,
  idle or a discard forgets it until a pass at the current period. A frame still pending when the widget is
  destroyed (quit, SIGTERM) is recorded as `discarded` before the file ends. Timestamps stay unsigned end to end.
- **Judged afterwards** by `tools/perf/aa_video_pacing.py` (report only). A display record joins a receiver record
  only when the AU id and the wire timestamp both match; a missing record is `unjoined`, never matched to another
  stream. Lateness = paint − slot (it includes socket and decode); **late** = over two of that paint's refreshes
  (one for socket and decode, one for the next pass); spacing error = |paint spacing − slot spacing|; one cause per
  lost frame, the first that applies: `discarded`, `stream_change`, `presenter_stall` (no pass for 1.5 refreshes
  since the oldest frame owed one), `unjoined`, `late` (entered the mailbox over a refresh after its slot),
  `source_burst` (slots under half a refresh apart), `phase_collision` (both on time, the replacement at most a
  refresh after its slot, and the presenter's next expected pass after the first fell before the second arrived, from
  an anchor at most 4 periods old), otherwise `indeterminate`. `complete` is false unless both files end cleanly
  with no I/O errors and no dropped records. A backlog draining slowly stays late; a longer receiver hold is not lateness.
- **GPU presenters** (PR 5 integration, #279) record the same way: `offer()` when a frame enters the item's mailbox,
  `pass()` with the pass that drew it, `discard()` where the item drops a pending frame, into the same opt-in log.
  As implemented for `--video-path=gpu_upload` (#282, `include/aa/display/UploadPacing.hpp`):
  - The upload scene decides each frame's fate on its render thread. Each publication therefore carries its own token
    through `UploadEvent`, and the outcome is built from timestamped facts rather than from the order reports arrive
    in.
  - The observer hands each publication's terminal report (`queued`, `superseded` with the publication that actually
    replaced it and when, or `hidden`/`dropped`/`failed`) to a lock-free ring. It never waits on the GUI thread.
    A mailbox replacement is timed at the exchange itself (#290). With no pacing log set, publications carry no
    token and the scene takes no pacing-only timestamps.
  - The GUI thread drains the ring on publish, on stream and idle changes, on the 500 ms HUD timer, at teardown, at a
    log swap and on destruction.
  - An outcome reads the last pass before it unless a phase reset (stream boundary, idle, refresh change, discard)
    came between, and it uses the refresh period in effect at its own time.
  - `owed_since_ns` is built from that chronology, not from write order. It is the older of two times: the oldest
    offer after the last pass or drop before the outcome, and the start of the frame's own replacement chain. A
    publication inherits the debt of each one it replaced, and a pass clears only the chain it drew.
  - The refresh period is recorded when the upload window's screen or refresh-change signal fires, not when reports
    are drained. A drawn report carries the period the render side saw. If that disagrees with the history at the
    draw (including a change between the draw and the swap, when the period is read), the draw is untrusted. Its
    refresh and phase are `null`, which makes it `indeterminate`, and it resets the phase rather than anchoring
    later outcomes.
  - Outcomes are written in publish order. At teardown or a log swap, reports already received are written as they
    are and only unreported publications end as `discarded`.
  - Reports lost in a full handoff ring, and publications a full window ends unresolved, are counted into the
    display log's `dropped`, so that file is never complete without them.
  - With no log, the observer reads one flag and does nothing else.
  For `--video-path=gpu_zero_copy` the presenter gives each publication its token and names the replacement and the
  time of the exchange; the display builds and writes the records exactly as for `gpu_upload`. With no log it hands
  out no token and times no exchange. A picture the decode session drops before the presenter has it (mailbox,
  credits, retirement) has only its telemetry disposition.
- **Replay** of the A26 Wi-Fi capture (the #256 fixture, receiver release simplified, 200 ms hold, 60 Hz passes):
  phone pacing leaves 1 of 2,159 frames superseded and a p99 of 8.4 ms between a drawn frame's spacing and the
  phone's, with paint within two refreshes of its slot at p99; arrival pacing gives 390 superseded (about 325
  `source_burst` against its slots) and 116.6 ms.
- **`__GL_YIELD`.** Nothing in this repository sets it. It belongs to the environment of the process that owns
  the GL context (the infotainment app, or the reference display's launcher), for example `__GL_YIELD=USLEEP`
  in that service's environment. Qualification records the value with the run (`env` of the display process).
  Until the real-scene comparison of §12 picks one, runs state which value they used; a run without it is not
  comparable to E11.

## 13. Large access units: PR 3 rules [P]

- **Limits that stay.** Existing framing and the negotiated maximum AU are unchanged. 16 KiB is a datagram payload
  limit. 256 KiB is the transport's nominal budget; kernel grants are not payload capacity [M: E12].
- **What PR 3 publishes.** Its replay profile, and the AU sizes supported per profile.
- **Fixture.** The current largest keyframes, estimated from Annex-B, are 485 KiB (1080p) and 575 KiB (1440p).
  The fixture must contain decodable keyframes of at least **728 KiB at 1080p and 863 KiB at 1440p** (50% headroom).
  It also contains 600 KiB cases, the negotiated boundary and over-limit AUs.
  - Sizes are made exact by padding real keyframes with filler-data NAL units, then verified by parsing.
- **Harness.** The real outlet and consumer, a reproducible constrained socket grant, EAGAIN before and after
  fragments, and drain resuming within the existing 50 ms hold window.
  - Pass: AUs arrive byte-identical, in order and complete.
  - Beyond the deadline: loss is bounded and resync happens on the next eligible key.
  - Also covered: repeated large recovery keys, fragment expiry, disconnect and reconnect, and stale-key credit (#259).
- **The outlet's pending byte budget must admit one maximum AU of the active profile.** Landed in PR 3 (#263):
  `recommended_backpressure_budget()` (`src/ipc/video/VideoCodec.cpp`) scales multi-AU byte budgets to 1,024 KiB
  (1080p), 1,536 KiB (1440p), and 2,048 KiB (4K), and `VideoOutlet` admits one valid AU up to negotiated
  `max_access_unit_bytes` (≤ 4 MiB) on an empty pending queue (previously [M: E12], an AU exceeding the smaller
  budget on a full socket was dropped).
- **Decoder input size.** The decoder's compressed-input buffers are sized from the negotiated cap and the OUTPUT
  size actually granted. An incompatible cap is refused typed. PR 4 enforces the negotiated AU limit against its
  real input allocation.

## 14. Video preferences (#221)

Contract 1.4.0 implements the phase 3 controls. See [Video preferences](INTEGRATION-CONTRACT.md#video-preferences) for the wire fields, timing and command-line precedence. Contract 1.25.0 lets `automatic` plan `gpu_zero_copy` and offer 1080p60 H.264 first when the display reports support (§10). Without that report it keeps the software path and the 720p30 and 480p30 profiles. Other paths and higher profiles still need the qualification work below. The display reports its path and refusal over D-Bus. Encoded pictures stay on the video socket. A path-by-profile qualification matrix, bitstream details and rates from real-scene measurements can extend the recommendations as evidence lands.

## 15. Dependency and licensing boundary (the owner decides)

Facts [M]:
- **Route A (V4L2).** Public Linux V4L2 and DRM interfaces at build time, plus libv4l2. No NVIDIA SDK headers and no
  direct NvBufSurface calls. The owner approved defining two NVIDIA decoder control numbers in our source (§8
  "Decoder input mode"), named after NVIDIA's public decoder documentation, still with no NVIDIA header.
  - At run time on this image it relies on NVIDIA's user-space media stack: libv4l2 is NVIDIA's LGPL-2.1 build, and
    it loads NVIDIA's proprietary decoder plugin. It also relies on NVIDIA's EGL driver.
  - It also relies on conventions that were observed but not documented: the plane offset and the layout (§3,
    E3, E13).
- **Route B (descriptor).** It compiles against the installed NVIDIA header (`LicenseRef-NvidiaProprietary`). It
  has no direct NvBufSurface symbol and no `DT_NEEDED` entry for it.
  - The compiled reader carries struct offsets, sizes and ten colour constants from that header.
  - At run time it uses NVIDIA's GStreamer decoder plugin (LGPL, source published), which links `libnvbufsurface`.
  - Its in-stream size change stalls (E10).
- **Route C.** It calls the vendor library directly, needing both header and library. Only the spike used it.
- **The NVIDIA agreement in the R39.2.2 multimedia API.**
  - §1.1(d) permits distributing the software for use with OSI-licensed kernels, provided the binaries are
    unmodified and the agreement is given to each recipient.
  - §2.4 forbids distributing modified header files. Component-specific notices also apply.
- Today's CPU `nvidia` backend has no NVIDIA build input and uses NVIDIA's GStreamer plugins at run time.

Requirements for any route [P]:
- Record the actual linked sonames, resolved libraries and packages, the loader and plugin trace, and transitive
  dependencies.
- Record the notices for the exact header, library, plugin, libv4l2 build and any extension header used.
- A named path never falls back to a different route at run time.

Open questions, not answered here: GPLv3 permissions for each shipment form (source only, binaries, image),
including the System Library exception and Corresponding Source. A difference in direct linkage is a technical
fact. It settles no licensing question.

**Recommendation [P]:** route A, gated by §3's allowlist and per-pool validation, with route B as an alternative to
investigate if the owner prefers a reported layout. **The owner decides:**
1. Which dependency is allowed: header at build time (B), library (C), or neither (A).
2. Whether NVIDIA's BSD-3 V4L2 extensions header may be used. Its map-buffer ioctl did not give a layout here (E3).
3. Whether A's reliance on observed conventions is acceptable under an allowlist the owner approves.
4. What is shipped (source, binaries or an image), once the terms are assessed.

## 16. Acceptance [P]

**Hard correctness gates.** Any failure fails the PR or the run.

1. **Pixels.**
   - The fixture identity, expected output count and expected colour are fixed **before** the run; the reference
     matrix is not chosen by best match.
   - Patterns are asymmetric, and the frame counter must fit portrait frames.
   - Thresholds: whole frame ≥ 50 dB and edge strips ≥ 50 dB for 8-bit SDR. For 10-bit, ≥ 44 dB, which is only an
     SDR agreement check against RGBA8; 10-bit precision is verified separately if it is advertised.
   - Crop, rotation and colour follow the stream. One import failure fails the run.
2. **Copies.** Same-harness positive controls must detect:
   - a decoded-pixel map;
   - split and row-wise copies;
   - CPU uploads and PBO uploads, through real GL dispatch.
   The qualification harness also records:
   - capture fd, inode and plane identity;
   - map address, length and result.
   Pixel readback stays in separate correctness runs. Direct presentation of real stream frames must show no application
   decoded-pixel map, copy, upload or readback: the per-frame CPU-copy counter is reported and is 0, and EMC load under
   matched conditions is consistent with that. §8's known-frame readback is recorded apart. Blit and upload count
   as in §10. Driver and engine evidence, and matched EMC/VIC/GPU load where
   readable, are recorded.
3. **Lifetime, with injected faults.**
   - Injected cases: unused drop; bind or draw failure after submission; destruction without retirement; fence
     creation or duplication failing after a good earlier draw; pending, errored and invalid sync files; context
     loss; redraw after the last new AU.
   - Pass criteria observe the actual requeue, and forbid a second return.
4. **Stalls.**
   - A paced 5 s pause of the render consumer, with a healthy decoder and the proven reserve: at least 95% of the
     fixture's expected outputs are decoded meanwhile.
   - A pending fence or a blocked detach: one typed fault within 1 s, no reuse, bounded resources.
   - Healthy teardown in ≤ 1 s. The report says which case ran.
5. **Reopens.** 100 same-size reopens and every §8 change case, with §8's validation running in each.
   The first frame of each successful open passes gate 1. A case whose
   expected outcome is a refusal passes on the expected typed fault and zero publication from the refused pool. The
   resource counters return to their baseline.
6. **Choices.** An explicit path or profile that cannot run is refused with its typed reason and never falls back.
7. **Telemetry.** Ordered stages for every matched frame, and a disposition for every frame that misses a stage
   (§11).

**Qualification targets.**
- Synthetic 60 fps input over the real IPC, at **1080p60 and 1440p60, whatever the phone sends**, for every offered
  codec, profile and bit depth that NVDEC decodes.
- Pinned: warm-up, input window, drain, window and percentile definitions, sampling of CPU, RSS and power, and the
  display and driver builds.
- All five paths of §10 are compared under matched conditions, at each rate the path can run.
- A miss is reported with its cause. These targets block `automatic` eligibility, not a merge. The owner's decision of
  2026-12-11 made `gpu_zero_copy` eligible without them (§10).

| Target | Value |
|---|---|
| presented fps | ≥ 59.5 in every 60 s window |
| superseded | ≤ 0.5% median of 3 runs, ≤ 1.5% worst |
| decode p50 / p99 | ≤ 15 / ≤ 30 ms |
| submit → `queued_ns` p99 | ≤ 50 ms |
| consumer CPU at 1080p60 | ≤ 35% of one core |
| VDD_IN at 1080p60 | ≤ 7.5 W |
| fence observation p99 after the drawing pass | ≤ 33 ms |
| 30-minute run | no errored fence, quarantine or import failure; RSS stable over a defined post-warm-up window |

**#85 comparison matrix (mandatory before the issue closes; additional to the 60 fps targets, not replaced by them).**

| Rows (H.264, like for like) | `software` (A, baseline) | `nvdec_cpu` (B) | `gpu_upload` (C) | `gpu_zero_copy` (D) | `gpu_blit` |
|---|---|---|---|---|---|
| 720p30 synthetic, 1800 s | required | required | required | required | required |
| 1080p30 synthetic, 1800 s | required | required | required | required | required |
| 720p30 live phone, 1800 s | required | required | required | required | required |
| 1080p30 live phone, 1800 s | required | required | required | required | required |

- **Each cell ends as one of three outcomes:** `PASS`; `FAIL` with the failed gate and its measured cause; or `BLOCKED`
  with the reason and the evidence. There are no empty cells.
  - `BLOCKED` means the path is not implemented, or cannot run on the platform, or the phone refused the profile
    (`phone_rejected`). "Not run" is not an outcome.
  - A live 1080p30 cell blocked by the phone does not excuse its synthetic cell. It stays open until a phone that
    accepts the profile is available, or the owner accepts it as blocked.
  - Every implemented path must have a live 1800 s `PASS` or `FAIL` at 720p30. That is #85's acceptance, and it cannot
    be blocked by the phone.
- **Conditions.** Within a row, all cells use the same build commit, input (the same stream for synthetic rows; the same
  phone, tone and screen content for live rows), Qt, display, power mode and warm-up. A is run first and again last, so
  drift shows. Live cells run under #85's unchanged gates (A/V, audio latency, receiver CPU, RSS and growth, crashes),
  as tightened by the live contract below.
- **Recorded per cell:** decode p50/p95/max; schedule-to-present p50/p99/max on the dual endpoints of §11; received,
  painted and dropped frames; display CPU per thread and RSS; GPU, NVDEC, VIC and EMC load where readable; CPU copies,
  copied bytes and GL uploads per frame; VDD_IN and peak temperature.
- **Also required.** The display test suites pass for each implemented path, with the result in the table. #76's fix (no
  silent loss on a slow first decode; closed) must hold on every path, and PR 8's cold-start results must be in
  before B, C or D qualifies. 1080p60 live is added when the phone is offered it and accepts it.
- **Who runs it.** PR 9 fills the synthetic rows; PR 10 fills the live rows. Their results and the recommendation go to
  #85 as one table. #79's further profiles add rows; they remove none.
- **The synthetic rows' tool.** `tools/perf/aa_synthetic_matrix.py` runs them on the Jetson, and with `--targets PATH`
  the 60 fps targets above; its header lists the gates. A 30 fps cell is gated on the correctness the telemetry can
  show, on 59.5/60 of its own rate in every 60 s window, on at most 1.5% of frames not presented, on #85's RSS
  growth, and on a GPU path on an observed fence for every presented frame. Latency, CPU and power are recorded there
  and gated only at 60 fps. Pixels, driver-level copies, injected faults, stalls and reopens stay with the hardware
  suites.

**Live gates (#79).** The existing signed A/V contract (`tools/perf/aa_av_contract.py`) applies unchanged, on the
approved endpoint (§11):
- every 5 s window mean within ±40 ms; p99 ≤ 50 ms;
- excursion threshold 90 ms: a drive allows one episode of at most 3 pairs, a soak floor(active s / 1800) pairs;
- hard cap 150 ms, on drives and soaks;
- 90% coverage.
Also the #79 drive, 1800 s and 7200 s stages, with receiver CPU, RSS, audio latency (wired ≤200 ms; wireless ≤300 ms
max write lateness, zero lost audio, and pro-rata playout underruns per #417 / `tools/perf/aa_audio_gate.py`) and
crash gates.

Reported alongside: actual received source cadence, unique painted against received, per-stage losses, missed slots
and the longest gap, against a stated gap and late-frame limit. Plus a replay of #259's stale burst.

**Release gate.** The default changes only in PR 10, from the final qualification results. The CPU baseline and the
operator flags stay.

## 17. PR order [P]

| # | PR | Depends on |
|---|---|---|
| 1 | This contract and the dependency probe | — |
| 2 | Decode worker on the existing CPU path (§7) | 1 |
| 3 | Large AUs over the real IPC (§13) | 1 |
| 4 | GPU backend, descriptor, layout qualification, leases and faults (§3-§9) | 1, 2, the owner's §15 decision |
| 5 | Shared Qt Quick item; prototype on a mocked lease, then `gpu_upload`, then integrate the GPU backend, in the reference display and the real scene (§5, §10, §11) | prototype: 1; `gpu_upload`: 2; integration: 4 |
| 6 | Profile negotiation and user settings (#79, #221, §14) | control-API contract: 1; implementation: 4, 5 |
| 7 | Pacing (§12) | 1, #256 |
| 8 | Cold start on the GPU path (#76/#77 behaviour unchanged unless the owner changes it). Measures first eligible key, first valid decode and scene presentation, warm controls and genuinely cold conditions, separately from startup wait and IDR expiry | 4 |
| 9 | Synthetic qualification (§16), including the matrix's synthetic rows, against an explicit provisional offer manifest | 3, 4, 5, 7, 8 |
| 10 | Phone runs, including the matrix's live rows. The qualified path becomes `automatic`'s choice, from final capability and qualification results. The owner made `gpu_zero_copy` that choice on 2026-12-11, ahead of these runs (§10) | 6, 9 |

Status on main: 1 to 4 and 7 have landed. 5 has landed in the reference display (prototype, `gpu_upload`, then
route A presentation). 6's control API landed as receiver contract 1.4.0 (§14). 8 has the decoder open pre-warm
(#309). 10's `automatic` switch landed with receiver contract 1.25.0 on the owner's decision (§10). 9 and 10's
phone runs remain.

## A. Evidence appendix [M]

Provenance: probe 2026-11-29 (with a fix-round addition the same day), `~/aa-research/issue85-probe-2026-11-29/`
(`README.md`, `src/`, `raw/NN-*.txt`); spike 2026-11-28, `~/aa-research/issue85-spike-2026-11-28.md` and
`issue85-spike-results/`. The archives are local to the bench Jetson; every claim is restated here. Fixtures are
synthetic clips (`clipgen`) with no B-frames and BT.709 limited range in the VUI; hashes are in `raw/clips-sha256*.txt`.

**E1. Platform.** Jetson Orin Nano Super Developer Kit; L4T R39.2.2 (GCID 48648412); kernel 6.8.12-1029-tegra;
nvidia-l4t-multimedia 39.2.2 (OpenRM); GStreamer 1.24.2; libv4l 1.26.1; EGL 1.5 / OpenGL ES 3.2 NVIDIA 595.113 on
X11 `:0`, with a pbuffer and an FBO.

**E2. GStreamer export** (`raw/02`).
- `nvv4l2decoder` outputs `memory:NVMM` only. Each buffer is one 72-byte `V4l2Memory` with
  `gst_is_dmabuf_memory` = 0 and `gst_is_fd_memory` = 0.
- `capture-io-mode` mmap behaves the same; other values fail.
- `nvvidconv` to `memory:DMABuf`, with or without `DMA_DRM`, fails negotiation.
- `glupload` refuses NVMM. GLMemory arrived only through `nvvidconv` to system NV12, then `GLMemoryPBO`.
- `nvegltransform` into appsink fails.

**E3. V4L2 route and layout** (`raw/01`, `03`, `04`, `07`, `15`, `16`, `18`).
- **Device.** `/dev/v4l2-nvdec` is char 1:3; plain `ioctl(QUERYCAP)` gives ENOTTY. `v4l2_open`/`v4l2_ioctl` work.
  `libv4l2.so.0` resolves to NVIDIA's `libnvv4l2.so`; its notice says LGPL-2.1 with published source.
- **Formats.** OUTPUT offers H264, H265 (fourcc `H265`), VP90, AV10 and others. CAPTURE gives NM12, or PM10 for
  Main10.
- **Bitstream buffers.** `v4l2_mmap` on OUTPUT buffers fails with ENODEV; EXPBUF plus a plain `mmap` works. The
  probe mapped six 4 MiB OUTPUT buffers.
- **Capture buffers.**
  - `G_CROP` gives the visible size; `G_SELECTION` is unsupported. `MIN_BUFFERS_FOR_CAPTURE` is 6 (H.264), 7 (H.265),
    5 (H.264 720x1280).
  - EXPBUF returns the same fd and inode for both planes.
  - Import offset = `data_offset` (0) + QUERYBUF `mem_offset`: 2,211,840 at 1080p. That value is an mmap cookie in
    UAPI; it equals the descriptor's plane-1 offset by convention only.
  - PM10 reports `bytesperline` 1920 for a 3,840-byte row. Import with 1920 still gave correct pixels, which shows
    importer tolerance, not a valid pitch.
- **Modifier sweep** (1080p H.264, `DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0,1,2,0x06,h)`): no modifier, LINEAR and
  h5 fail to import. h0-h3 import and score 9-11 dB. h4 (`0x0300000000606014`) passes. Other V4L2 fixtures reused h4.
- **Layout queries** (fix round, 1080p H.264, 1440p H.265, Main10). No authoritative layout source was found:
  - `fdinfo` shows only size, count and `exp_name: nvmap_dmabuf`;
  - the EGL driver offers `EGL_MESA_image_dma_buf_export`, but its query echoed whatever modifier the import used
    (h0, h2 or h4);
  - NVIDIA's `V4L2_IPC_MAP_BUFFER` (BSD-3 header) failed on capture buffers (rc -1);
  - V4L2 and libv4l2 expose nothing more.
- **EGL inventory.** `eglQueryDmaBufModifiersEXT` lists the NVIDIA modifiers as external-only for NV12 and P010
  (spike). That says what the importer accepts, not how a buffer was allocated.

**E4. Descriptor route** (`raw/05`, `09`).
- The descriptor reports the dmabuf fd, two planes, offsets, pitches, block-linear layout and modifier
  `0x0300000000606014` at every tested size.
- `DT_NEEDED`: GStreamer, GLib, EGL, GLESv2, X11, libv4l2 (for the probe's V4L2 mode) and the C/C++ runtime. No
  proprietary NVIDIA library; no imported `Nv*` or `nvbuf*` symbol.
- The reader object defines one symbol and has no external relocation. The header has no inline functions or
  function-like macros.
- Not recorded: transitive dependencies, or which proprietary DSOs were loaded in each mode.

**E5. Pixels** (`raw/05-08`, `15`, `16`).
- Method: explicit BT.709 limited hints. Readback of a 1:1 nearest-sampled RGBA8 FBO, against a software decode of
  the same AU. Edge strips are the bottom and right 8 pixels. The probe did `glFinish` or readback before every
  requeue.
- **H.264 CBP and H.265 Main, 1080p60 and 1440p60, 120 frames each, both routes:**
  - worst frame 59.17-59.23 dB, mean 59.25-59.31 dB;
  - lowest edge minimum 58.74 dB;
  - every frame counter matched.
- **Other fixtures:**
  - The nine H.264 protocol sizes, 12 frames each, on the descriptor route: all ≥ 59.2 dB. The counter is clipped
    in portrait, so frame identity there rests on PSNR only.
  - V4L2 H.264 also covered 720x1280 (PSNR only); V4L2 H.265 also covered 2160p.
  - Descriptor route also: H.264 High 59.34 dB, VP9 profile 0 59.37 dB, AV1 8-bit 59.36 dB.
- **10-bit (P010):**
  - H.265 Main10 on **both** routes: 46.16 dB minimum, 46.51 mean.
  - VP9 profile 2 and AV1 10-bit on the descriptor route only: minima 46.15 and 46.13 dB.
  - The cause of the gap is not attributed.
- **Orientation:** a flipped comparison scores 8-10 dB. **Crop:** 1080p is coded 1088 high with crop origin (0, 0);
  the bottom strip passes.

**E6. Colour** (`raw/05`). Without hints the sampler matched a BT.601 limited reference (59.3 dB) and scored
30-31 dB against BT.709 limited. The harness picked the best of four matrices on the first frame. The descriptor's
colour field gave NVIDIA's BT.601 NV12 value for these BT.709 streams, and a different value at 800x480.

**E7. Copy trace** (`raw/10`, `11`). An LD_PRELOAD shim counted memcpy and memmove through the PLT, dmabuf `mmap`
calls with their caller, and non-null `glTexImage2D`/`glTexSubImage2D`. 120 frames, no readback:

| Run | Intercepted copies ≥ 1 MiB | Largest intercepted copy | dmabuf mmaps |
|---|---|---|---|
| Descriptor route, 1080p H.264 | 0 | 327,303 B | 34, all from `libnvrm_mem.so`, at most 2,101,248 B |
| V4L2 route, 1080p H.264 | 0 | 327,350 B | 46: the same set, plus six 4 MiB OUTPUT maps by the probe and six by NVIDIA |
| Both routes, 1440p H.265 | 0 | 532,578 / 539,850 B | 41 / 53 |
| Control: `nvvidconv` to I420 + application memcpy | 120 | 3,110,400 B | 34 |
| Control: software decode + application memcpy | 120 | 3,110,400 B | 0 |
| Control: `nvvidconv` to NV12 + `glupload` (PBO) | 241 | 2,073,600 B | 298 |

- **Limits of the hook.** Every run, the PBO control included, reported **zero** texel uploads, so the upload hook
  did not validate. The tracer also:
  - does not attribute copies to AUs;
  - counts mmap attempts by size and caller only;
  - misses split, inlined, static and direct-syscall copies, and engine work;
  - initialises lazily without synchronisation.
- **Mapping counts** did not change when 12 capture buffers were requested instead of 8.
- **Aliasing.** Pixels stayed correct through 7-9 cached EGLImages per 120-frame run. The cached images therefore
  alias the sampled backing across refills, in this fixture. The probe rebinds the image every draw, so per-bind
  staging is not excluded.

**E8. Codecs and tuples** (`raw/08`, `15`).
- **NVDEC decodes:** H.264 CBP and High; H.265 Main and Main10; VP9 profiles 0 and 2; AV1 8- and 10-bit.
- **Not decoded:** H.264 High 10 (no output on either route).
- **Protocol.** No bit-depth field. The vocabulary is 9 sizes × 2 rates × 4 codecs = 72 tuples; the default offer is
  `1280x720@30:h264, 800x480@30:h264` (`include/aa/config/VideoProfiles.hpp`).
- **Exercised for decode and pixels only:** H.264 at all nine sizes; H.265 at 1080p, 1440p and 2160p; VP9 and AV1
  at 1080p. Decode rate was not measured in the probe.
- In `raw/08`, the separate fakesink count printed 0 even for cases that decoded. The appsink pixel rows are the
  evidence.

**E9. Pools** (`raw/05`, `08`; spike `p2/hold*`).
- Distinct buffers seen on the descriptor route, appsink queue of 2: 7 (H.264), 8 (H.265), 13 (VP9), 12 (AV1).
- V4L2 granted the requested `MIN_BUFFERS_FOR_CAPTURE` + 2.
- Spike, one H.264 1080p configuration, pool of 6:
  - presenter holding 5: 1,161 of 1,536 submitted decoded, decode p99 about 8 s;
  - holding up to 6: no output in the window (the process exited normally);
  - with 8 extra surfaces: 1,536 of 1,536 at 60.00 fps.

**E10. Size changes** (`raw/12`-`14`, `17`, `switch-logs/`). 1080p and 1440p clips concatenated in one stream.
- **Descriptor route, headless**, appsink taking NVMM, every sample released at once:
  - 120 frames, then nothing. Same with fixed or dynamic appsrc caps, appsink max-buffers 2 or 10, last sample on or
    off, H.264 and H.265.
  - EOS was not seen within 5 s, and `set_state(NULL)` stayed stuck for more than 10 s.
  - The decoder log ends in its own source-pool deactivation; root cause unresolved.
  - Through `nvvidconv` to I420, 240 of 240 frames.
- **V4L2 route, readback off:** H.264 1080p→1440p and 1440p→1080p, H.265 1080p→1440p and 1440p→1080p.
  - Each: 240 of 240 frames, reallocation 10.5-21.8 ms, all imports and fds dropped first.
  - New buffers reused old fd numbers: 10-11 distinct numbers for 16-18 images.
  - Not tested: retained nodes, reorder drain, end-to-end reopen.

**E11. Spike references** (standalone prototype, 1080p window under xfwm4, 60 s windows, single runs).
- **1080p60 H.264, 8.7 Mbit/s:**
  - CPU path (OpenH264 + raster): 56.99 fps.
  - Qt Quick OES with `__GL_YIELD=USLEEP`: 60.00 fps, submit→`frameSwapped` p50 19.7 ms, 21.6% of a core,
    7.06 W VDD_IN (idle 5.30 W).
  - Same with default yield: 46.26 fps, 831 of 3,633 superseded, p99 46.64 ms.
- **Decode p50:** H.264 13 ms at both sizes; H.265 9 ms at 1080p and 13 ms at 1440p.
- **Other runs:** zero-copy GPU modes with `USLEEP` 59.21-60.00 fps; at 1440p60 both CPU paths about 36 fps.
- **Import under GLX** (`xcb_glx`) failed with EGL_BAD_DISPLAY. NVMM RGBA as `GL_TEXTURE_2D` failed.
- **Qt:** standalone builds against 6.4.2, 6.8.3 and 6.11.3 ran.
- **Not measured:** scanout.

**E12. IPC** (code and spike).
- `include/aa/ipc/VideoSocket.hpp`: 16 KiB maximum datagram payload, 4 MiB maximum AU, 256 KiB nominal socket
  budget.
- `ipc::recommended_backpressure_budget`: about 486 KB at 1080p60 and 864 KB at 1440p60. It is enforced in
  `tools/wired-receiver/VideoOutlet.hpp`, which drops an AU that finds the socket full and exceeds the budget.
- Spike keyframes, estimated from Annex-B: 485 KiB (1080p60 H.265, 18.3 Mbit/s) and 575 KiB (1440p60 H.264,
  15.5 Mbit/s).
- The V4L2 OUTPUT queue granted 4 MiB; no 4 MiB AU was queued.

**E13. Licences** (installed notices).
- `nvbufsurface.h` is `LicenseRef-NvidiaProprietary`. The decoder plugin `libv4l2_nvcuvidvideocodec.so` is
  proprietary (nvidia-l4t-multimedia-openrm).
- `gst-nvvideo4linux2` is LGPLv2; `libnvv4l2` is LGPL-2.1; `v4l2_nv_extensions.h` is BSD-3-Clause.
- Agreement: `/usr/src/jetson_multimedia_api/Tegra_Software_License_Agreement-Tegra-Linux.txt`, §1.1(d) and §2.4.

**E14. Layout probe and drain** (probe `probefix-9`, #299 and #300, 2026-12-02/03; H.264 and H.265 at 800x480,
1280x720, 1920x1080 and 2560x1440).
- `V4L2_DEC_CMD_STOP` with CAPTURE streaming returned success but did not flush: 69 of 70 pictures, no LAST, no EOS.
  An empty OUTPUT buffer flushed all 70 and returned every OUTPUT buffer; `V4L2_EVENT_EOS` was raised, with up to one
  picture after it. `V4L2_BUF_FLAG_LAST` never appeared.
- STREAMOFF then STREAMON without `REQBUFS` into an IDR with other parameter sets kept every per-index identity,
  raised no `SOURCE_CHANGE`, and gave correct pixels.
- Modifier `0x0300000000606014` gave reference-matching pixels in every row. At 800x480 the plane-1 offset (442,368)
  follows no row alignment.

**E15. Route A backend on the Jetson** (PR 4b-1 hardware tests `aa_gpu_hw_test`, 2026-12-03, the platform of E14;
provisional entries derived from E14).
- All 8 classes: open with the known IDR (0 mismatched pixels, largest error 2 levels), LAST-less drain, restart
  without `REQBUFS`, then 30 clip pictures each with whole-frame PSNR ≥ 70.7 dB and edge strips ≥ 67.3 dB against a
  software decode. `MIN_BUFFERS_FOR_CAPTURE` with the known IDRs: 5 for H.264 (9 granted), 7 for H.265 (11 granted).
- The repository's 720p baseline fixture (no colour description, POC type 0): 90 of 90 pictures, PSNR ≥ 79.7 dB.
  With earlier all-intra known IDRs (no reference frame, `MIN_BUFFERS` 7) its held AU raised `SOURCE_CHANGE`.
- Opens took 147-206 ms (490 ms for the first of one process: checker context creation). 100 reopens at 1080p H.264:
  163-199 ms, of which the drain took 110-120 ms, 100 ms of that being the idle bound.
- Longest silence inside a drain: 29 ms (2560x1440 H.264, end of stream). With a 2 s bound, ten runs each at 1080p
  H.264 and 1440p H.265 saw 20.3 ms at most.
- A lone known IDR raised no `SOURCE_CHANGE` within 1.5 s. With the empty buffer behind it, `SOURCE_CHANGE` came after
  3-4 ms and the picture and EOS after 23-32 ms. With an access-unit delimiter appended, `SOURCE_CHANGE` came but the
  picture waited for the flush. `CMD_STOP` could not be issued on a lone IDR (CAPTURE is never set up).
- Pictures of access units sent 100 ms apart, without the input-mode controls: one AU behind for x264 clips (median
  latency 105-113 ms), two for the baseline fixture. Delimiters, a delimiter in its own buffer, an end-of-sequence
  NAL (development run only) and `V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY(_ENABLE)`, which the decoder refused, did not
  change it.
- **Input mode** (2026-12-05, same platform; §8 "Decoder input mode"). Clips through `StatefulDecoder`, 30 AUs
  100 ms apart, latency from `QBUF` to `DQBUF`, p50 / max:

  | Clip | SPS | Without controls | Complete frames + gate |
  |---|---|---|---|
  | x264 720p | POC 2, reorder 0 | hold 1, 111 / 119 ms | hold 0, 12.0 / 12.2 ms (DPB off) |
  | x264 1080p | POC 2, reorder 0 | hold 1, 120 / 121 ms | hold 0, 22.0 / 22.5 ms (DPB off) |
  | x265 720p | reorder 0 | hold 1, 106 / 106 ms | hold 0, 5.9 / 6.3 ms (DPB off) |
  | x265 1080p | reorder 0 | hold 1, 112 / 115 ms | hold 0, 12.2 / 13.8 ms (DPB off) |
  | baseline fixture 720p | profile 66, POC 0, reorder 0, 1 reference | hold 2, 201 / 206 ms | hold 0, 8.9 / 9.0 ms (DPB off) |
  | x264 720p, 4 references | POC 2, reorder 0 | hold 1, 113 / 117 ms | hold 0, 12.8 / 19.9 ms (DPB off) |
  | x264 720p, B-frames | POC 0, reorder 2 | hold 5 | hold 4 (DPB kept, by the gate) |

  These rows were measured when the gate also accepted `profile_idc` 66 and any H.265 stream with reorder 0 (the
  earlier PR head). Under the current rule (§8 "Decoder input mode") the baseline fixture keeps `DISABLE_DPB`, and the
  x264 720p and 1080p rows do if their SPS states one reference (not recorded then); the x265 rows (buffer of three)
  and the 4-reference row keep the buffer. Complete frames
  alone gave the generated x264 and x265 clips hold 0 and the baseline fixture at most 1; the 4-reference clip and the
  committed x265 clips with the buffer kept are not measured yet. The new `Mode::complete_frames` run of
  `MeasuresTheHoldOfClipFiles` measures them.

  - Complete frames alone (DPB kept) gave hold 0 for the generated x264/x265 clips, and hold at most 1 for the
    baseline fixture.
  - EOS came 0.31-0.32 ms after the flush with both controls, against 6-20 ms without. LAST was never set.
  - All 8 known-IDR classes: `MIN_BUFFERS_FOR_CAPTURE` (5 for H.264, 7 for H.265), the granted count, pitch, plane-1
    offset and allocation size were the same with and without the controls.
  - A lone known IDR now raises `SOURCE_CHANGE` and decodes in 12-25 ms without a flush. EOS still needs the
    flush, so the open sequence still queues it.
  - The research behind this (gst `nvv4l2decoder` ioctl trace, refused alternatives, PSNR of each mode, split AUs)
    is outside the repository. With the B-frame clip, `DISABLE_DPB` gave 15 dB, and an AU split over two buffers
    gave 17 dB.
- A 5 s presenter pause holding its three credits: 150 of 150 paced AUs decoded (H.264 and H.265 720p).
- A wrong modifier (`0x0300000000606010`) was refused as `known_frame_mismatch` before anything was published.
- One open took 1015 ms (`drain_incomplete`; device open 359 ms, capture setup 558 ms) while the test harness held
  every class's reference clips in memory; it was not seen after the harness stopped doing that.
