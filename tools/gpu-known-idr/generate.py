#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""The built-in known IDRs of docs/gpu-video.md §8 (#85 PR 4b).

    python3 -I tools/gpu-known-idr/generate.py --out src/consumer/gpu/known_idr
    python3 -I tools/gpu-known-idr/generate.py --verify src/consumer/gpu/known_idr

Each class (codec x visible size, 8 bit) is one IDR access unit of a fixed
pattern: five patches of pseudo-random flat 16x16 cells (corners and centre) on
flat grey, BT.709 limited range in the VUI. The encoders are given a long GOP so
the sequence has one reference frame, as real streams do: an all-intra IDR
(max_dec_frame_buffering 0) makes the Jetson decoder allocate a larger pool than
a real stream's parameter sets need, and the held AU then replaces it. The pattern function is the same as
`known_cell`/`known_patches` in src/consumer/gpu/KnownFrame.cpp.

--out encodes with the host's GStreamer x264enc/x265enc, then drops SEI NAL
units (the encoder's version banner) and repeated parameter sets. --verify decodes each committed file with
a software decoder and checks every cell interior against the pattern (exit 77
when GStreamer or a decoder is missing). The committed bytes are the product;
re-encoding with another encoder version need not give identical bytes.
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SIZES = ((800, 480), (1280, 720), (1920, 1080), (2560, 1440))
CODECS = ("h264", "h265")
CELL, PATCH_CELLS, PATCH = 16, 12, 192
# Largest decoded error of a cell interior sample accepted by --verify.
CODING_TOLERANCE = 3


def patches(width: int, height: int) -> list[tuple[int, int]]:
    def align(value: int) -> int:
        return value // CELL * CELL

    right = align(width - PATCH)
    bottom = align(height - PATCH)
    return [(0, 0), (right, 0), (0, bottom), (right, bottom), (align(right // 2), align(bottom // 2))]


def cell(patch: int, column: int, row: int) -> tuple[int, int, int]:
    def value(channel: int) -> int:
        h = 0x811C9DC5
        for part in (patch, column, row, channel):
            h ^= part + 1
            h = (h * 0x01000193) & 0xFFFFFFFF
        h ^= h >> 13
        h = (h * 0x5BD1E995) & 0xFFFFFFFF
        h ^= h >> 15
        return h

    return 48 + value(0) % 153, 96 + value(1) % 65, 96 + value(2) % 65


def i420(width: int, height: int) -> bytes:
    luma = bytearray([126]) * (width * height)
    cw, ch = width // 2, height // 2
    u = bytearray([128]) * (cw * ch)
    v = bytearray([128]) * (cw * ch)
    for index, (px, py) in enumerate(patches(width, height)):
        for row in range(PATCH_CELLS):
            for column in range(PATCH_CELLS):
                y_value, u_value, v_value = cell(index, column, row)
                x0, y0 = px + column * CELL, py + row * CELL
                for y in range(y0, y0 + CELL):
                    luma[y * width + x0:y * width + x0 + CELL] = bytes([y_value]) * CELL
                for y in range(y0 // 2, (y0 + CELL) // 2):
                    start = y * cw + x0 // 2
                    u[start:start + CELL // 2] = bytes([u_value]) * (CELL // 2)
                    v[start:start + CELL // 2] = bytes([v_value]) * (CELL // 2)
    return bytes(luma) + bytes(u) + bytes(v)


def have(element: str) -> bool:
    return shutil.which("gst-inspect-1.0") is not None and subprocess.run(
        ["gst-inspect-1.0", element], capture_output=True, check=False).returncode == 0


def gst(arguments: list[str]) -> None:
    subprocess.run(["gst-launch-1.0", "-q", *arguments], check=True, capture_output=True, timeout=120)


def nal_units(data: bytes) -> list[bytes]:
    starts = []
    at = data.find(b"\x00\x00\x01")
    while at >= 0:
        starts.append(at + 3)
        at = data.find(b"\x00\x00\x01", at + 3)
    units = []
    for number, start in enumerate(starts):
        end = starts[number + 1] - 3 if number + 1 < len(starts) else len(data)
        units.append(data[start:end].rstrip(b"\x00"))
    return units


def clean(codec: str, data: bytes) -> bytes:
    """Drops SEI and delimiter NAL units and exact repeats of a parameter set
    (x265 writes its headers twice)."""
    kept = bytearray()
    seen: set[bytes] = set()
    for nal in nal_units(data):
        kind = nal[0] & 0x1F if codec == "h264" else (nal[0] >> 1) & 0x3F
        if kind in ((6, 9) if codec == "h264" else (35, 39, 40)):
            continue
        if kind in ((7, 8) if codec == "h264" else (32, 33, 34)):
            if nal in seen:
                continue
            seen.add(nal)
        kept += b"\x00\x00\x00\x01" + nal
    return bytes(kept)


def encode(codec: str, width: int, height: int, scratch: Path) -> bytes:
    raw = scratch / "pattern.i420"
    raw.write_bytes(i420(width, height))
    out = scratch / f"idr.{codec}"
    source = ["filesrc", f"location={raw}", "!",
              "rawvideoparse", "format=i420", f"width={width}", f"height={height}", "framerate=30/1",
              "colorimetry=bt709", "!"]
    if codec == "h264":
        encoder = ["x264enc", "pass=quant", "quantizer=8", "speed-preset=slow", "ref=1", "bframes=0",
                   "key-int-max=60", "byte-stream=true", "aud=false", "!",
                   "video/x-h264,profile=constrained-baseline,stream-format=byte-stream,alignment=au", "!"]
    else:
        encoder = ["x265enc", "speed-preset=medium", "tune=psnr", "key-int-max=60",
                   "option-string=qp=8:bframes=0:ref=1:info=0:sao=0:no-open-gop=1", "!",
                   "video/x-h265,stream-format=byte-stream,alignment=au", "!"]
    gst([*source, *encoder, "filesink", f"location={out}"])
    return clean(codec, out.read_bytes())


def decoder_for(codec: str) -> list[str] | None:
    for element in (("avdec_h264", "openh264dec") if codec == "h264" else ("avdec_h265", "libde265dec")):
        if have(element):
            return [f"{codec}parse", "!", element]
    return None


def verify_file(codec: str, width: int, height: int, path: Path, scratch: Path) -> list[str]:
    decoder = decoder_for(codec)
    assert decoder is not None
    out = scratch / "decoded.i420"
    gst(["filesrc", f"location={path}", "!", *decoder, "!", "videoconvert", "!",
         "video/x-raw,format=I420", "!", "filesink", f"location={out}"])
    data = out.read_bytes()
    if len(data) != width * height * 3 // 2:
        return [f"{path.name}: decoded {len(data)} bytes, expected one {width}x{height} picture"]
    cw = width // 2
    u_at = width * height
    v_at = u_at + cw * (height // 2)
    worst = 0
    for index, (px, py) in enumerate(patches(width, height)):
        for row in range(PATCH_CELLS):
            for column in range(PATCH_CELLS):
                expected = cell(index, column, row)
                for y in range(py + row * CELL + 4, py + (row + 1) * CELL - 4):
                    for x in range(px + column * CELL + 4, px + (column + 1) * CELL - 4):
                        chroma = (y // 2) * cw + x // 2
                        got = (data[y * width + x], data[u_at + chroma], data[v_at + chroma])
                        worst = max(worst, max(abs(a - b) for a, b in zip(got, expected)))
    if worst > CODING_TOLERANCE:
        return [f"{path.name}: cell interiors differ from the pattern by up to {worst}"]
    print(f"{path.name}: ok, {path.stat().st_size} bytes, largest interior error {worst}")
    return []


def file_name(codec: str, width: int, height: int) -> str:
    return f"known-{width}x{height}.{codec}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--out", type=Path)
    group.add_argument("--verify", type=Path)
    args = parser.parse_args()
    if shutil.which("gst-launch-1.0") is None or any(decoder_for(codec) is None for codec in CODECS):
        print("skip: GStreamer or a software H.264/H.265 decoder is missing")
        return 77
    failures: list[str] = []
    with tempfile.TemporaryDirectory(prefix="known-idr-") as name:
        scratch = Path(name)
        for codec in CODECS:
            for width, height in SIZES:
                if args.out is not None:
                    if not have("x264enc" if codec == "h264" else "x265enc") or not have("rawvideoparse"):
                        print("skip: x264enc, x265enc or rawvideoparse is missing")
                        return 77
                    args.out.mkdir(parents=True, exist_ok=True)
                    path = args.out / file_name(codec, width, height)
                    path.write_bytes(encode(codec, width, height, scratch))
                else:
                    path = args.verify / file_name(codec, width, height)
                    if not path.is_file():
                        failures.append(f"{path.name}: missing")
                        continue
                failures += verify_file(codec, width, height, path, scratch)
    for failure in failures:
        print(failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
