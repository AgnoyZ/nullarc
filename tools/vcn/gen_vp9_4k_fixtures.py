#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Generate deterministic 4K (3840x2160) VP9 keyframe fixtures for the offline parser tests.

Produces:
  - tests/fixtures/vp9/vp9_4k_8bit_3840x2160.ivf   (Profile 0, 8-bit 4:2:0, one keyframe)
  - tests/fixtures/vp9/vp9_4k_10bit_3840x2160.ivf  (Profile 2, 10-bit 4:2:0, one keyframe)
  - tests/fixtures/vp9/vp9_keyframes_4k.inc        (embedded C header for offline tests)

Scope (exact, no overclaiming):
  Each sample is a complete, spec-shaped VP9 uncompressed frame header (VP9 bitstream spec
  section 6.2: frame_marker, profile, show_existing_frame, frame_type, show_frame,
  error_resilient_mode, the 0x49 0x83 0x42 sync code, color_config, 16-bit frame size, render
  size, refresh_frame_context/frame_parallel_decoding_mode, frame_context_idx, loop_filter_params,
  quantization_params, segmentation_params, tile_info with 2 tile columns, and the 16-bit
  compressed_header_size) followed by byte_alignment() and a deterministic tile payload.

  The tile payload is opaque filler: VP9 tile data is bool-coded with the spec's default
  probability tables, and this generator does not implement that entropy coder. The fixture is
  therefore NOT a decodable picture and must never be submitted to VCN hardware as a reference
  decode. It is exactly what the offline parser/DPB/stride/bounds tests consume (phx_vp9_parser
  reads only the uncompressed header; phx_vp9_decoder derives DPB pitch/height from the header
  geometry). Live acceptance uses real VP9 clips (see docs/VCN-BROWSER-MEDIA-TAKEOVER.md).

Strictly offline: never touches GPU, VCN, VideoToolbox, or system directories.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import sys
from typing import List, Sequence, Tuple

WIDTH = 3840
HEIGHT = 2160
LOG2_TILE_COLS = 1   # 2 tile columns (30 superblock columns each)
LOG2_TILE_ROWS = 0   # 1 tile row
COMPRESSED_HEADER_SIZE = 8
TILE_PAYLOAD_BYTES = 64


class BitWriter:
    def __init__(self) -> None:
        self._buf = bytearray()
        self._bits = 0

    def bit(self, v: int) -> None:
        if (self._bits & 7) == 0:
            self._buf.append(0)
        if v & 1:
            self._buf[-1] |= 1 << (7 - (self._bits & 7))
        self._bits += 1

    def bits(self, v: int, n: int) -> None:
        for i in range(n - 1, -1, -1):
            self.bit((v >> i) & 1)

    def byte_align(self) -> None:
        while (self._bits & 7) != 0:
            self.bit(0)

    def append_bytes(self, data: bytes) -> None:
        self.byte_align()
        self._buf.extend(data)
        self._bits += len(data) * 8

    def to_bytes(self) -> bytes:
        return bytes(self._buf)


def build_keyframe(profile: int, bit_depth: int) -> bytes:
    if profile not in (0, 2):
        raise ValueError("only VP9 profiles 0 and 2 are supported")
    if (profile == 0 and bit_depth != 8) or (profile == 2 and bit_depth != 10):
        raise ValueError("profile/bit-depth mismatch")

    w = BitWriter()
    w.bits(2, 2)                 # frame_marker (0b10)
    w.bit(profile & 1)           # profile_low_bit
    w.bit((profile >> 1) & 1)    # profile_high_bit
    if profile == 3:
        w.bit(0)                 # reserved_zero
    w.bit(0)                     # show_existing_frame = 0
    w.bit(0)                     # frame_type = KEY_FRAME
    w.bit(1)                     # show_frame = 1
    w.bit(0)                     # error_resilient_mode = 0

    w.bits(0x49, 8)              # frame_sync_code
    w.bits(0x83, 8)
    w.bits(0x42, 8)

    # color_config()
    if profile >= 2:
        w.bit(0)                 # ten_or_twelve_bit = 0 -> 10-bit
    w.bits(2, 3)                 # color_space = BT.709
    w.bit(0)                     # color_range = 0 (limited)
    if profile == 1 or profile == 3:
        w.bit(1)                 # subsampling_x
        w.bit(1)                 # subsampling_y
        w.bit(0)                 # reserved_zero

    w.bits(WIDTH - 1, 16)        # frame_width_minus_1
    w.bits(HEIGHT - 1, 16)       # frame_height_minus_1
    w.bit(0)                     # render_and_frame_size_different = 0

    w.bit(1)                     # refresh_frame_context
    w.bit(1)                     # frame_parallel_decoding_mode
    w.bits(0, 2)                 # frame_context_idx

    # loop_filter_params()
    w.bits(0, 6)                 # loop_filter_level
    w.bits(0, 3)                 # sharpness_level
    w.bit(0)                     # mode_ref_delta_enabled = 0

    # quantization_params()
    w.bits(0, 8)                 # base_q_idx = 0 (lossless)
    w.bit(0)                     # DeltaQYDc present = 0
    w.bit(0)                     # DeltaQUDc present = 0
    w.bit(0)                     # DeltaQUAc present = 0

    # segmentation_params()
    w.bit(0)                     # segmentation_enabled = 0

    # tile_info(): sbCols = 60 -> min_log2_cols = 0, max_log2_cols = 3.
    sb_cols = (WIDTH + 63) // 64
    min_log2 = 0
    while sb_cols > (64 << min_log2):
        min_log2 += 1
    max_log2 = 0
    while (sb_cols >> max_log2) >= 4:
        max_log2 += 1
    max_log2 = max_log2 - 1 if max_log2 > 0 else 0
    log2_cols = min_log2
    while max_log2 > log2_cols:
        if log2_cols < LOG2_TILE_COLS:
            w.bit(1)             # increment_tile_cols_log2
            log2_cols += 1
        else:
            w.bit(0)
            break
    # log2_tile_rows via decode_012
    if LOG2_TILE_ROWS == 0:
        w.bit(0)
    elif LOG2_TILE_ROWS == 1:
        w.bit(1)
        w.bit(0)
    else:
        w.bit(1)
        w.bit(1)

    w.bits(COMPRESSED_HEADER_SIZE, 16)
    w.byte_align()

    # Deterministic tile payload: one byte per 64x64 superblock, repeated to the payload size.
    sb_rows = (HEIGHT + 63) // 64
    seed = (profile << 4) | bit_depth
    tile = bytes(((seed * 37 + i * 11 + sb_rows) & 0xFF) for i in range(TILE_PAYLOAD_BYTES))
    w.append_bytes(tile)
    return w.to_bytes()


def write_ivf(path: Path, frames: Sequence[bytes]) -> None:
    out = bytearray()
    out.extend(b"DKIF")
    out.extend(struct.pack("<HH", 0, 32))
    out.extend(b"VP90")
    out.extend(struct.pack("<HH", WIDTH, HEIGHT))
    out.extend(struct.pack("<IIII", 30, 1, len(frames), 0))
    for idx, frame in enumerate(frames):
        out.extend(struct.pack("<IQ", len(frame), idx))
        out.extend(frame)
    path.write_bytes(bytes(out))


def write_inc_header(path: Path, kf8: bytes, kf10: bytes) -> None:
    lines = [
        "// SPDX-License-Identifier: MIT",
        "//",
        "// vp9_keyframes_4k.inc — deterministic 3840x2160 (4K) VP9 Profile 0 (8-bit) and",
        "// Profile 2 (10-bit) keyframe samples with a complete spec-shaped uncompressed header",
        "// (2 tile columns, 16-bit compressed_header_size, byte_alignment()). The tile payload is",
        "// deterministic filler, not bool-coded picture data: the offline parser/DPB tests consume",
        "// only the header. Never submit these samples to VCN hardware as a reference decode.",
        "// Mirrors tests/fixtures/vp9/vp9_4k_{8,10}bit_3840x2160.ivf frame 0.",
        "// Regenerate via tools/vcn/gen_vp9_4k_fixtures.py (strictly offline).",
        "#ifndef PHX_VP9_KEYFRAMES_4K_INC",
        "#define PHX_VP9_KEYFRAMES_4K_INC",
        "",
        "#include <stdint.h>",
    ]
    for depth, data in ((8, kf8), (10, kf10)):
        sym = f"kVp9Keyframe4k{depth}"
        lines += ["", f"static const uint8_t {sym}[{len(data)}] = {{"]
        for i in range(0, len(data), 12):
            lines.append("    " + ", ".join(f"0x{b:02x}" for b in data[i : i + 12]) + ",")
        lines += ["};", f"#define {sym}Size {len(data)}u"]
    lines += ["", "#endif  // PHX_VP9_KEYFRAMES_4K_INC", ""]
    path.write_text("\n".join(lines), encoding="utf-8")


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=Path(__file__).resolve().parents[2] / "tests/fixtures/vp9",
        help="Destination directory for the 4K VP9 IVF fixtures and C header",
    )
    args = parser.parse_args(argv)
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    kf8 = build_keyframe(0, 8)
    kf10 = build_keyframe(2, 10)
    write_ivf(out_dir / "vp9_4k_8bit_3840x2160.ivf", [kf8])
    write_ivf(out_dir / "vp9_4k_10bit_3840x2160.ivf", [kf10])
    write_inc_header(out_dir / "vp9_keyframes_4k.inc", kf8, kf10)

    print(
        f"gen_vp9_4k_fixtures: OK ({out_dir}) "
        f"4k-8bit={len(kf8)}B 4k-10bit={len(kf10)}B (3840x2160, 2 tile cols)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
