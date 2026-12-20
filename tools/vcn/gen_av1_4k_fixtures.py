#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Generate deterministic, spec-valid 4K (3840x2160) AV1 Main 8-bit and 10-bit keyframe fixtures.

Produces:
  - tests/fixtures/av1/av1_4k_8bit_3840x2160.ivf   (1 keyframe, AV1 Main 8-bit 4:2:0, 2x1 tiles)
  - tests/fixtures/av1/av1_4k_10bit_3840x2160.ivf  (1 keyframe, AV1 Main 10-bit 4:2:0, 2x1 tiles)
  - tests/fixtures/av1/av1_keyframes_4k.inc        (embedded C header for offline tests & probe)

Every generated temporal unit is strictly spec-compliant (AV1 Bitstream & Decoding Process Spec):
  - OBU_TEMPORAL_DELIMITER (type 2, size 0)
  - OBU_SEQUENCE_HEADER (type 1, Profile 0, Level 5.1, 3840x2160, 128x128 SBs, 4:2:0, 8/10-bit,
    proper trailing_bits())
  - OBU_FRAME (type 6):
      * KEY_FRAME, show_frame=1, disable_cdf_update=1, 2x1 uniform tiles (15x17 128x128 SBs each),
        base_q_idx=1, loop_filter_level=0, CDEF/LR/segmentation/screen-content disabled,
        byte_alignment() zeros
      * tile_group_obu() with tile_size_minus_1 for tile 0 followed by tile 1
      * Each tile encoded with exact AV1 Section 8.2.1 Daala 15-bit multi-symbol arithmetic coding
        using the canonical AV1 default CDFs (from src/amd/ac_vcn_av1_default.h):
        PARTITION_NONE (128x128), skip=1 (context-dependent default_skip_cdfs[0..2]),
        Y=DC_PRED, UV=UV_DC_PRED -> decodes deterministically to flat mid-gray
        (Y=128/U=128/V=128 at 8-bit, Y=512/U=512/V=512 at 10-bit).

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
SB_SIZE = 128
SB_COLS = (WIDTH + SB_SIZE - 1) // SB_SIZE   # 30
SB_ROWS = (HEIGHT + SB_SIZE - 1) // SB_SIZE  # 17
TILE_COLS_LOG2 = 1                            # 2 tile columns (15 SBs = 1920px each)
TILE_ROWS_LOG2 = 0                            # 1 tile row (17 SBs)
TILE_COLS = 1 << TILE_COLS_LOG2
TILE_ROWS = 1 << TILE_ROWS_LOG2

# Exact AV1 spec default CDFs (from src/amd/ac_vcn_av1_default.h), converted to AV1 spec
# inverse CDFs icdf[k] = 32768 - cdf[k], ending with 0.
ICDF_PARTITION_128_CTX0 = [32768 - x for x in (27899, 28219, 28529, 32484, 32539, 32619, 32639)] + [0]
ICDF_SKIP = [
    [32768 - 31671, 0],  # ctx 0: neither above nor left skipped
    [32768 - 16515, 0],  # ctx 1: one neighbor skipped
    [32768 - 4576, 0],   # ctx 2: both neighbors skipped
]
ICDF_KF_Y_MODE_DC_DC = [
    32768 - x
    for x in (15588, 17027, 19338, 20218, 20682, 21110, 21825, 23244, 24189, 28165, 29093, 30466)
] + [0]
ICDF_UV_MODE_NOCFL_DC = [
    32768 - x
    for x in (22631, 24152, 25378, 25661, 25986, 26520, 27055, 27923, 28244, 30059, 30941, 31961)
] + [0]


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

    def trailing_bits(self) -> None:
        self.bit(1)
        while (self._bits & 7) != 0:
            self.bit(0)

    def byte_align(self) -> None:
        while (self._bits & 7) != 0:
            self.bit(0)

    def append_bytes(self, data: bytes) -> None:
        self.byte_align()
        self._buf.extend(data)
        self._bits += len(data) * 8

    def to_bytes(self) -> bytes:
        return bytes(self._buf)


def encode_leb128(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            b |= 0x80
        out.append(b)
        if not n:
            break
    return bytes(out)


def wrap_obu(obu_type: int, payload: bytes) -> bytes:
    hdr = bytes([((obu_type & 0x0F) << 3) | 0x02])  # obu_has_size_field = 1
    return hdr + encode_leb128(len(payload)) + payload


class Av1SymbolEncoder:
    """Exact AV1 spec Section 8.2.1 Daala 15-bit range encoder."""

    def __init__(self) -> None:
        self.low = 0
        self.rng = 0x8000
        self.cnt = -9
        self.buf = bytearray()

    def _emit_byte(self, byte: int) -> None:
        if byte >= 256:
            pos = len(self.buf)
            while pos > 0:
                pos -= 1
                if self.buf[pos] == 0xFF:
                    self.buf[pos] = 0
                else:
                    self.buf[pos] += 1
                    break
            byte &= 0xFF
        self.buf.append(byte)

    def _normalize(self) -> None:
        while self.rng < 0x8000:
            self.rng <<= 1
            self.low <<= 1
            self.cnt += 1
            if self.cnt >= 0:
                self._emit_byte(self.low >> 16)
                self.low &= 0xFFFF
                self.cnt -= 8

    def write_symbol(self, sym: int, icdf: Sequence[int]) -> None:
        nsyms = len(icdf)
        fl = 32768 if sym == 0 else icdf[sym - 1]
        fh = icdf[sym]
        r = self.rng
        u = (((r >> 8) * (fl >> 6)) >> 1) + 4 * (nsyms - sym) if fl < 32768 else r
        v = (((r >> 8) * (fh >> 6)) >> 1) + 4 * (nsyms - sym - 1) if fh > 0 else 0
        self.low += r - u
        self.rng = u - v
        self._normalize()

    def finish(self) -> bytes:
        e = self.low + (self.rng >> 1)
        shift = -self.cnt
        e <<= shift
        bits_left = self.cnt + 24
        while bits_left > 0:
            self._emit_byte(e >> 16)
            e = (e & 0xFFFF) << 8
            bits_left -= 8
        self.buf.append(0x80)  # AV1 Section 8.2.2 exit_symbol() trailing stop bit
        return bytes(self.buf)


class Av1SymbolDecoder:
    """Exact AV1 spec Section 8.2.1 read_symbol() verifier."""

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.pos = 0
        self.bits_in = 0
        self.cur_byte = 0
        buf = self._read_bits(15)
        self.symbol_value = ((1 << 15) - 1) ^ buf
        self.symbol_range = 1 << 15

    def _read_bits(self, n: int) -> int:
        out = 0
        for _ in range(n):
            if self.bits_in == 0:
                self.cur_byte = self.data[self.pos] if self.pos < len(self.data) else 0
                self.pos += 1
                self.bits_in = 8
            self.bits_in -= 1
            out = (out << 1) | ((self.cur_byte >> self.bits_in) & 1)
        return out

    def read_symbol(self, icdf: Sequence[int]) -> int:
        nsyms = len(icdf)
        cur = self.symbol_range
        sym = -1
        while True:
            sym += 1
            prev = cur
            f = icdf[sym]
            if f == 0:
                cur = 0
            else:
                cur = (((self.symbol_range >> 8) * (f >> 6)) >> 1) + 4 * (nsyms - sym - 1)
            if self.symbol_value >= cur:
                break
        self.symbol_range = prev - cur
        self.symbol_value -= cur
        while self.symbol_range < (1 << 15):
            self.symbol_range <<= 1
            new_bit = self._read_bits(1)
            self.symbol_value = ((self.symbol_value << 1) | (1 ^ new_bit)) & 0xFFFF
        return sym


def tile_log2(blk_size: int, target: int) -> int:
    k = 0
    while (blk_size << k) < target:
        k += 1
    return k


def encode_solid_gray_tile(tile_sb_cols: int, tile_sb_rows: int) -> bytes:
    """Encode a tile of 128x128 SBs with PARTITION_NONE, skip=1, DC_PRED, UV_DC_PRED."""
    enc = Av1SymbolEncoder()
    expected: List[Tuple[int, Sequence[int]]] = []
    for r in range(tile_sb_rows):
        for c in range(tile_sb_cols):
            skip_ctx = (1 if r > 0 else 0) + (1 if c > 0 else 0)
            for sym, icdf in (
                (0, ICDF_PARTITION_128_CTX0),
                (1, ICDF_SKIP[skip_ctx]),
                (0, ICDF_KF_Y_MODE_DC_DC),
                (0, ICDF_UV_MODE_NOCFL_DC),
            ):
                enc.write_symbol(sym, icdf)
                expected.append((sym, icdf))
    payload = enc.finish()

    # Self-verify exact round-trip through Section 8.2.1 decoder before emitting!
    dec = Av1SymbolDecoder(payload)
    for idx, (sym, icdf) in enumerate(expected):
        got = dec.read_symbol(icdf)
        if got != sym:
            raise AssertionError(f"AV1 EC self-check mismatch at symbol {idx}: got {got}, want {sym}")
    return payload


def build_sequence_header_obu(bit_depth: int) -> bytes:
    if bit_depth not in (8, 10):
        raise ValueError(f"unsupported bit_depth: {bit_depth}")
    bw = BitWriter()
    bw.bits(0, 3)            # seq_profile = 0 (Main)
    bw.bit(0)                # still_picture = 0
    bw.bit(0)                # reduced_still_picture_header = 0
    bw.bit(0)                # timing_info_present_flag = 0
    bw.bit(0)                # initial_display_delay_present_flag = 0
    bw.bits(0, 5)            # operating_points_cnt_minus_1 = 0
    bw.bits(0, 12)           # operating_point_idc[0] = 0
    bw.bits(13, 5)           # seq_level_idx[0] = 13 (Level 5.1: 4K@60)
    bw.bit(0)                # seq_tier[0] = 0
    bw.bits(15, 4)           # frame_width_bits_minus_1 = 15 (16-bit width)
    bw.bits(15, 4)           # frame_height_bits_minus_1 = 15 (16-bit height)
    bw.bits(WIDTH - 1, 16)   # max_frame_width_minus_1 = 3839
    bw.bits(HEIGHT - 1, 16)  # max_frame_height_minus_1 = 2159
    bw.bit(0)                # frame_id_numbers_present_flag = 0
    bw.bit(1)                # use_128x128_superblock = 1
    bw.bit(0)                # enable_filter_intra = 0
    bw.bit(0)                # enable_intra_edge_filter = 0
    bw.bit(0)                # enable_interintra_compound = 0
    bw.bit(0)                # enable_masked_compound = 0
    bw.bit(0)                # enable_warped_motion = 0
    bw.bit(0)                # enable_dual_filter = 0
    bw.bit(0)                # enable_order_hint = 0
    bw.bit(0)                # seq_choose_screen_content_tools = 0
    bw.bit(0)                # seq_force_screen_content_tools = 0 (SELECT_SCREEN_CONTENT_TOOLS off)
    bw.bit(0)                # enable_superres = 0
    bw.bit(0)                # enable_cdef = 0
    bw.bit(0)                # enable_restoration = 0
    # color_config() for Main profile (0):
    bw.bit(1 if bit_depth == 10 else 0)  # high_bitdepth
    bw.bit(0)                # mono_chrome = 0
    bw.bit(1)                # color_description_present_flag = 1
    bw.bits(1, 8)            # color_primaries = CP_BT_709
    bw.bits(1, 8)            # transfer_characteristics = TC_BT_709
    bw.bits(1, 8)            # matrix_coefficients = MC_BT_709
    bw.bit(0)                # color_range = 0 (video/limited range)
    bw.bits(0, 2)            # chroma_sample_position = CSP_UNKNOWN
    bw.bit(0)                # separate_uv_delta_q = 0
    bw.bit(0)                # film_grain_params_present = 0
    bw.trailing_bits()
    return wrap_obu(1, bw.to_bytes())


def build_frame_obu(tile_payloads: Sequence[bytes]) -> bytes:
    if len(tile_payloads) != TILE_COLS * TILE_ROWS:
        raise ValueError("tile count mismatch")
    bw = BitWriter()
    # uncompressed_header():
    bw.bit(0)                # show_existing_frame = 0
    bw.bits(0, 2)            # frame_type = KEY_FRAME (0)
    bw.bit(1)                # show_frame = 1
    bw.bit(1)                # disable_cdf_update = 1 (keep default CDFs exact)
    # allow_screen_content_tools is forced 0 by seq_force_screen_content_tools=0 (not coded)
    bw.bit(0)                # frame_size_override_flag = 0 (uses 3840x2160)
    # enable_order_hint == 0 -> no order_hint
    # isKeyShown -> no primary_ref_frame, no refresh_frame_flags (implicit 0xff)
    # frame_size() -> frame_size_override_flag=0, enable_superres=0 -> no bits
    bw.bit(0)                # render_and_frame_size_different = 0
    # disable_cdf_update == 1 -> disable_frame_end_update_cdf is NOT coded (implicit 1)

    # tile_info(): 30x17 128x128 SBs, uniform spacing, 2x1 tiles
    max_tile_width_sb = 4096 // SB_SIZE              # 32
    max_tile_area_sb = (4096 * 2304) // (SB_SIZE * SB_SIZE)  # 576
    min_log2_cols = tile_log2(max_tile_width_sb, SB_COLS)    # 0
    max_log2_cols = tile_log2(1, min(SB_COLS, 64))           # 5
    min_log2_tiles = max(min_log2_cols, tile_log2(max_tile_area_sb, SB_COLS * SB_ROWS))  # 0
    max_log2_rows = tile_log2(1, min(SB_ROWS, 64))           # 5

    bw.bit(1)  # uniform_tile_spacing_flag = 1
    c_log2 = min_log2_cols
    while c_log2 < max_log2_cols:
        if c_log2 < TILE_COLS_LOG2:
            bw.bit(1)
            c_log2 += 1
        else:
            bw.bit(0)
            break
    min_log2_rows = max(min_log2_tiles - TILE_COLS_LOG2, 0)
    r_log2 = min_log2_rows
    while r_log2 < max_log2_rows:
        if r_log2 < TILE_ROWS_LOG2:
            bw.bit(1)
            r_log2 += 1
        else:
            bw.bit(0)
            break
    # Multiple tiles (2 > 1): context_update_tile_id + tile_size_bytes_minus_1
    bw.bits(0, TILE_COLS_LOG2 + TILE_ROWS_LOG2)  # context_update_tile_id = 0
    tile_size_bytes = 2                           # 16-bit LE tile_size_minus_1
    bw.bits(tile_size_bytes - 1, 2)

    # quantization_params(): base_q_idx = 1 (non-lossless, skip=1 legal), all deltas 0
    bw.bits(1, 8)            # base_q_idx = 1
    bw.bit(0)                # DeltaQYDc present = 0
    bw.bit(0)                # DeltaQUDc present = 0
    bw.bit(0)                # DeltaQUAc present = 0
    bw.bit(0)                # using_qmatrix = 0

    # segmentation_params(): disabled
    bw.bit(0)                # segmentation_enabled = 0

    # delta_q_params(): base_q_idx > 0 -> delta_q_present = 0
    bw.bit(0)
    # delta_lf_params(): skipped when delta_q_present == 0

    # loop_filter_params(): level 0, sharpness 0, delta disabled
    bw.bits(0, 6)            # loop_filter_level[0] = 0
    bw.bits(0, 6)            # loop_filter_level[1] = 0
    bw.bits(0, 3)            # loop_filter_sharpness = 0
    bw.bit(0)                # loop_filter_delta_enabled = 0

    # cdef_params(): skipped because enable_cdef == 0
    # lr_params(): skipped because enable_restoration == 0

    # read_tx_mode(): coded_lossless == 0 -> tx_mode_select = 0 (TX_MODE_LARGEST)
    bw.bit(0)

    # frame_reference_mode(): skipped for intra
    # skip_mode_params(): skipped for intra
    # allow_warped_motion: skipped for intra
    bw.bit(0)                # reduced_tx_set = 0
    # global_motion_params(): skipped for intra
    # film_grain_params(): skipped because film_grain_params_present == 0

    # byte_alignment() before tile_group_obu()
    bw.byte_align()

    # tile_group_obu(): num_tiles = 2 > 1 -> tile_start_and_end_present_flag = 0 (covers 0..1)
    bw.bit(0)
    bw.byte_align()

    # Tile 0 preceded by 2-byte LE (size - 1); final tile (Tile 1) consumes remaining bytes.
    t0 = tile_payloads[0]
    t1 = tile_payloads[1]
    bw.append_bytes(struct.pack("<H", len(t0) - 1))
    bw.append_bytes(t0)
    bw.append_bytes(t1)
    return wrap_obu(6, bw.to_bytes())


def build_4k_keyframe_tu(bit_depth: int) -> bytes:
    td = wrap_obu(2, b"")  # OBU_TEMPORAL_DELIMITER
    seq = build_sequence_header_obu(bit_depth)
    # 2x1 uniform tiles: each tile is 15 x 17 128x128 superblocks (1920x2160)
    tile0 = encode_solid_gray_tile(SB_COLS // 2, SB_ROWS)
    tile1 = encode_solid_gray_tile(SB_COLS - (SB_COLS // 2), SB_ROWS)
    frame = build_frame_obu([tile0, tile1])
    return td + seq + frame


def write_ivf(path: Path, frames: Sequence[bytes]) -> None:
    hdr = bytearray()
    hdr.extend(b"DKIF")
    hdr.extend(struct.pack("<HH", 0, 32))
    hdr.extend(b"AV01")
    hdr.extend(struct.pack("<HH", WIDTH, HEIGHT))
    hdr.extend(struct.pack("<IIII", 30, 1, len(frames), 0))
    for idx, frame in enumerate(frames):
        hdr.extend(struct.pack("<IQ", len(frame), idx))
        hdr.extend(frame)
    path.write_bytes(bytes(hdr))


def write_inc_header(path: Path, kf8: bytes, kf10: bytes) -> None:
    lines = [
        "// SPDX-License-Identifier: MIT",
        "//",
        "// av1_keyframes_4k.inc — deterministic spec-valid 3840x2160 (4K) AV1 Main 8-bit and",
        "// 10-bit 4:2:0 key temporal units (2x1 uniform tiles, 128x128 superblocks, flat mid-gray",
        "// DC_PRED + skip=1, exact AV1 Section 8.2.1 Daala EC entropy and sequence trailing_bits()).",
        "// Mirrors tests/fixtures/av1/av1_4k_{8,10}bit_3840x2160.ivf frame 0.",
        "// Regenerate via tools/vcn/gen_av1_4k_fixtures.py (strictly offline, never touches GPU/VT).",
        "#ifndef PHX_AV1_KEYFRAMES_4K_INC",
        "#define PHX_AV1_KEYFRAMES_4K_INC",
        "",
        "#include <stdint.h>",
    ]
    for depth, data in ((8, kf8), (10, kf10)):
        sym = f"kAv1Keyframe4k{depth}"
        lines += ["", f"static const uint8_t {sym}[{len(data)}] = {{"]
        for i in range(0, len(data), 12):
            lines.append("    " + ", ".join(f"0x{b:02x}" for b in data[i : i + 12]) + ",")
        lines += ["};", f"#define {sym}Size {len(data)}u"]
    lines += ["", "#endif  // PHX_AV1_KEYFRAMES_4K_INC", ""]
    path.write_text("\n".join(lines), encoding="utf-8")


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=Path(__file__).resolve().parents[2] / "tests/fixtures/av1",
        help="Destination directory for 4K AV1 IVF fixtures and C header",
    )
    args = parser.parse_args(argv)
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    kf8 = build_4k_keyframe_tu(8)
    kf10 = build_4k_keyframe_tu(10)
    write_ivf(out_dir / "av1_4k_8bit_3840x2160.ivf", [kf8])
    write_ivf(out_dir / "av1_4k_10bit_3840x2160.ivf", [kf10])
    write_inc_header(out_dir / "av1_keyframes_4k.inc", kf8, kf10)

    print(
        f"gen_av1_4k_fixtures: OK ({out_dir}) "
        f"4k-8bit={len(kf8)}B 4k-10bit={len(kf10)}B (3840x2160, 2x1 tiles, 128x128 SBs)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
