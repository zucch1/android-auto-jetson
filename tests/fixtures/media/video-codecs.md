# Synthetic codec fixtures

The three `*_480p30_gray_1f` files are one synthetic gray 800x480 frame at
30 fps, generated locally with FFmpeg. No captured phone or third-party media.
IVF contains a 32-byte file header and one 12-byte frame header; the decoder
test strips those and submits the encoded frame payload. HEVC is Annex B.

```
ffmpeg -f lavfi -i color=gray:size=800x480:rate=30 -frames:v 1 -c:v libx265 -threads 1 -x265-params pools=1:frame-threads=1:log-level=error -f hevc h265_480p30_gray_1f.hevc
ffmpeg -f lavfi -i color=gray:size=800x480:rate=30 -frames:v 1 -c:v libvpx-vp9 -threads 1 -f ivf vp9_480p30_gray_1f.ivf
ffmpeg -f lavfi -i color=gray:size=800x480:rate=30 -frames:v 1 -c:v libaom-av1 -cpu-used 8 -threads 1 -f ivf av1_480p30_gray_1f.ivf
```

The two high-resolution single-frame Annex-B keyframes (`h264_1080p60_gray_1f.h264`,
`h265_1440p60_gray_1f.hevc`) are synthetic gray frames used as compact bases for
deterministic filler-data NAL padding in the #85 PR 3 large-AU IPC tests:

```
ffmpeg -f lavfi -i color=gray:size=1920x1080:rate=60 -frames:v 1 -c:v libx264 -profile:v baseline -pix_fmt yuv420p -x264-params "cabac=0:ref=1:deblock=0:0:analyse=0:0:me=dia:subme=0:psy=0:rc-lookahead=0:bframes=0:scenecut=0:qp=40" -f h264 h264_1080p60_gray_1f.h264
ffmpeg -f lavfi -i color=gray:size=2560x1440:rate=60 -frames:v 1 -c:v libx265 -pix_fmt yuv420p -x265-params "pools=1:frame-threads=1:qp=40:log-level=error" -f hevc h265_1440p60_gray_1f.hevc
```

These verify software parsing, decoding and I420 delivery when the respective
runtime elements are installed. They do not qualify phone interoperability,
higher-resolution performance or hardware decode.

`h264_480p30_full_left_1f.h264` is a synthetic gray frame. Its SPS VUI signals full range
and left-sited chroma, with unspecified matrix, transfer, and primaries.

```sh
ffmpeg -f lavfi -i color=gray:size=800x480:rate=30 -frames:v 1 \
  -pix_fmt yuv420p -c:v libx264 -profile:v baseline -x264-params aud=1 \
  -bsf:v 'h264_metadata=video_full_range_flag=1:colour_primaries=2:transfer_characteristics=2:matrix_coefficients=2:chroma_sample_loc_type=0,filter_units=remove_types=6' \
  -f h264 h264_480p30_full_left_1f.h264
```

This directory also holds `h264_720p30_baseline_90f.h264` (22,158 bytes,
90-frame 1280x720 Constrained Baseline H.264 fixture used by decode-probe and
replay QA; see `THIRD_PARTY_NOTICES.md` and `tools/aa-decode-probe/README.md`).
