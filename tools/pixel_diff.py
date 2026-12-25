#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Deterministic CPU-only PNG pixel comparison for SceneKit RADV-control evidence (Item 291).

Strictly offline: stdlib only, no Metal/GPU, no network, no host state. Reads two PNG snapshots
(written by ``metal_realapp_scenekit_probe --live --snapshot-out``) and verifies that every pixel
matches within an LSB tolerance.

Supported PNG encoding: 8-bit RGB (color type 2) or RGBA (color type 6), non-interlaced, filters
0..4, with CRC validation. Format and dimension mismatches are explicit errors (never silently
coerced). Tolerance is a per-channel absolute LSB bound: a pixel is within tolerance when the
largest delta across every compared channel is <= tolerance.

Exit codes: 0 pass (all pixels within tolerance), 1 over-tolerance mismatch, 2 usage / IO /
format / dimension / malformed input.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import struct
import sys
from typing import Optional, Tuple
import zlib

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
MAX_DIMENSION = 16384
MAX_PIXELS = 64_000_000

# Structured error kinds surfaced by the CLI as reason=<kind>.
KIND_MALFORMED = "malformed"
KIND_UNSUPPORTED_FORMAT = "unsupported_format"
KIND_FORMAT_MISMATCH = "format_mismatch"
KIND_DIMENSION_MISMATCH = "dimension_mismatch"
KIND_IO = "io_error"
KIND_USAGE = "usage"


class PixelDiffError(ValueError):
    """Raised when an input cannot be decoded or compared."""

    def __init__(self, message: str, *, kind: str = KIND_MALFORMED) -> None:
        super().__init__(message)
        self.kind = kind


@dataclass(frozen=True)
class PngImage:
    """Decoded 8-bit RGB/RGBA image with tightly packed row-major pixels."""

    width: int
    height: int
    channels: int
    format: str
    pixels: bytes


@dataclass(frozen=True)
class Mismatch:
    """First pixel outside tolerance, in row-major scan order."""

    x: int
    y: int
    reference: Tuple[int, ...]
    candidate: Tuple[int, ...]
    max_delta: int


@dataclass(frozen=True)
class DiffResult:
    """Deterministic comparison summary for one reference/candidate pair."""

    format: str
    width: int
    height: int
    tolerance: int
    pixels: int
    exact: int
    within_tol: int
    over_tol: int
    max_delta: int
    channel_max: Tuple[int, ...]
    first_mismatch: Optional[Mismatch]

    @property
    def passed(self) -> bool:
        return self.over_tol == 0


def _malformed(message: str) -> PixelDiffError:
    return PixelDiffError(f"malformed PNG: {message}", kind=KIND_MALFORMED)


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _unfilter_rows(raw: bytes, width: int, height: int, channels: int) -> bytes:
    stride = width * channels
    expected = height * (1 + stride)
    if len(raw) != expected:
        raise _malformed(f"decoded scanline length {len(raw)} != expected {expected}")
    out = bytearray(height * stride)
    prev = bytearray(stride)
    pos = 0
    for y in range(height):
        ftype = raw[pos]
        pos += 1
        row = bytearray(raw[pos:pos + stride])
        pos += stride
        if ftype == 0:
            pass
        elif ftype == 1:
            for i in range(channels, stride):
                row[i] = (row[i] + row[i - channels]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                up = prev[i]
                up_left = prev[i - channels] if i >= channels else 0
                row[i] = (row[i] + _paeth(left, up, up_left)) & 0xFF
        else:
            raise _malformed(f"invalid filter type {ftype} on row {y}")
        out[y * stride:(y + 1) * stride] = row
        prev = row
    return bytes(out)


def parse_png(data: bytes) -> PngImage:
    """Decode a deterministic 8-bit RGB/RGBA non-interlaced PNG from bytes."""
    if not isinstance(data, (bytes, bytearray)):
        raise PixelDiffError("PNG input must be bytes", kind=KIND_USAGE)
    data = bytes(data)
    if len(data) < len(PNG_SIGNATURE) or data[:len(PNG_SIGNATURE)] != PNG_SIGNATURE:
        raise _malformed("missing PNG signature")
    pos = len(PNG_SIGNATURE)
    ihdr: Optional[Tuple[int, int, int, int]] = None
    idat = bytearray()
    seen_iend = False
    while pos < len(data):
        if pos + 8 > len(data):
            raise _malformed("truncated chunk header")
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        ctype = data[pos + 4:pos + 8]
        if length > 0x7FFFFFFF:
            raise _malformed(f"chunk {ctype!r} length exceeds PNG limit")
        end = pos + 8 + length + 4
        if end > len(data):
            raise _malformed(f"truncated chunk {ctype!r}")
        cdata = data[pos + 8:pos + 8 + length]
        crc = struct.unpack(">I", data[pos + 8 + length:end])[0]
        if (zlib.crc32(ctype + cdata) & 0xFFFFFFFF) != crc:
            raise _malformed(f"bad CRC for chunk {ctype!r}")
        if ihdr is None:
            if ctype != b"IHDR":
                raise _malformed("first chunk must be IHDR")
            if length != 13:
                raise _malformed("IHDR length must be 13")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                ">IIBBBBB", cdata
            )
            if width == 0 or height == 0:
                raise _malformed("zero image dimension")
            if width > MAX_DIMENSION or height > MAX_DIMENSION or width * height > MAX_PIXELS:
                raise _malformed(f"image dimensions exceed safety limit: {width}x{height}")
            if bit_depth != 8:
                raise PixelDiffError(
                    f"unsupported PNG bit depth {bit_depth} (need 8)",
                    kind=KIND_UNSUPPORTED_FORMAT,
                )
            if color_type not in (2, 6):
                raise PixelDiffError(
                    f"unsupported PNG color type {color_type} (need RGB=2 or RGBA=6)",
                    kind=KIND_UNSUPPORTED_FORMAT,
                )
            if comp != 0 or filt != 0 or interlace != 0:
                raise PixelDiffError(
                    f"unsupported PNG flags compression={comp} filter={filt} interlace={interlace}",
                    kind=KIND_UNSUPPORTED_FORMAT,
                )
            ihdr = (width, height, color_type, 3 if color_type == 2 else 4)
        else:
            if ctype == b"IHDR":
                raise _malformed("duplicate IHDR chunk")
            if ctype == b"IDAT":
                idat.extend(cdata)
            elif ctype == b"IEND":
                if length != 0:
                    raise _malformed("IEND length must be 0")
                pos = end
                seen_iend = True
                break
            elif 65 <= ctype[0] <= 90:
                raise _malformed(f"unknown critical chunk {ctype!r}")
        pos = end
    if ihdr is None:
        raise _malformed("missing IHDR chunk")
    if not seen_iend:
        raise _malformed("missing IEND chunk")
    if pos != len(data):
        raise _malformed("trailing bytes after IEND")
    if not idat:
        raise _malformed("missing IDAT chunk")
    width, height, _color_type, channels = ihdr
    try:
        dec = zlib.decompressobj()
        raw = dec.decompress(bytes(idat))
        raw += dec.flush()
    except zlib.error as exc:
        raise _malformed(f"invalid zlib stream: {exc}") from exc
    if not dec.eof:
        raise _malformed("incomplete zlib stream")
    if dec.unused_data:
        raise _malformed("trailing bytes in IDAT zlib stream")
    pixels = _unfilter_rows(raw, width, height, channels)
    fmt = "RGBA8" if channels == 4 else "RGB8"
    return PngImage(width=width, height=height, channels=channels, format=fmt, pixels=pixels)


def load_png(path: Path) -> PngImage:
    """Read and decode a PNG file, mapping IO failures to PixelDiffError."""
    try:
        data = Path(path).read_bytes()
    except OSError as exc:
        raise PixelDiffError(f"cannot read PNG {path}: {exc}", kind=KIND_IO) from exc
    return parse_png(data)


def compare_images(reference: PngImage, candidate: PngImage, tolerance: int = 0) -> DiffResult:
    """Compare two decoded images pixel-by-pixel with a per-channel LSB tolerance."""
    if isinstance(tolerance, bool) or not isinstance(tolerance, int):
        raise PixelDiffError("tolerance must be an integer", kind=KIND_USAGE)
    if tolerance < 0 or tolerance > 255:
        raise PixelDiffError("tolerance must be in 0..255", kind=KIND_USAGE)
    if reference.format != candidate.format:
        raise PixelDiffError(
            f"format mismatch: reference={reference.format} candidate={candidate.format}",
            kind=KIND_FORMAT_MISMATCH,
        )
    if (reference.width, reference.height) != (candidate.width, candidate.height):
        raise PixelDiffError(
            f"dimension mismatch: reference={reference.width}x{reference.height} "
            f"candidate={candidate.width}x{candidate.height}",
            kind=KIND_DIMENSION_MISMATCH,
        )
    width, height, channels = reference.width, reference.height, reference.channels
    if (len(reference.pixels) != width * height * channels or
            len(candidate.pixels) != width * height * channels):
        raise _malformed("pixel buffer size does not match dimensions")
    pixels_total = width * height
    exact = 0
    within_tol = 0
    over_tol = 0
    max_delta = 0
    channel_max = [0] * channels
    first: Optional[Mismatch] = None
    ref_bytes = reference.pixels
    cand_bytes = candidate.pixels
    for y in range(height):
        row_base = y * width * channels
        for x in range(width):
            off = row_base + x * channels
            pixel_delta = 0
            for c in range(channels):
                d = abs(ref_bytes[off + c] - cand_bytes[off + c])
                if d > channel_max[c]:
                    channel_max[c] = d
                if d > pixel_delta:
                    pixel_delta = d
            if pixel_delta == 0:
                exact += 1
            if pixel_delta <= tolerance:
                within_tol += 1
            else:
                over_tol += 1
                if first is None:
                    first = Mismatch(
                        x=x,
                        y=y,
                        reference=tuple(ref_bytes[off:off + channels]),
                        candidate=tuple(cand_bytes[off:off + channels]),
                        max_delta=pixel_delta,
                    )
            if pixel_delta > max_delta:
                max_delta = pixel_delta
    return DiffResult(
        format=reference.format,
        width=width,
        height=height,
        tolerance=tolerance,
        pixels=pixels_total,
        exact=exact,
        within_tol=within_tol,
        over_tol=over_tol,
        max_delta=max_delta,
        channel_max=tuple(channel_max),
        first_mismatch=first,
    )


def compare_files(reference_path: Path, candidate_path: Path, tolerance: int = 0) -> DiffResult:
    """Decode two PNG files and compare them."""
    return compare_images(load_png(reference_path), load_png(candidate_path), tolerance)


def format_result(result: DiffResult) -> str:
    """Stable single-line PASS/FAIL summary (no paths, timestamps or host data)."""
    status = "PASS" if result.passed else "FAIL"
    reason = "" if result.passed else " reason=over_tolerance"
    parts = [
        f"pixel_diff: status={status}{reason}",
        f"format={result.format}",
        f"width={result.width}",
        f"height={result.height}",
        f"pixels={result.pixels}",
        f"exact={result.exact}",
        f"within_tol={result.within_tol}",
        f"over_tol={result.over_tol}",
        f"tolerance={result.tolerance}",
        f"max_delta={result.max_delta}",
        "channel_max=" + ",".join(str(v) for v in result.channel_max),
    ]
    if result.first_mismatch is not None:
        m = result.first_mismatch
        ref = ",".join(str(v) for v in m.reference)
        cand = ",".join(str(v) for v in m.candidate)
        parts.append(f"first_mismatch=x={m.x} y={m.y} ref={ref} got={cand} delta={m.max_delta}")
    return " ".join(parts)


def result_payload(result: DiffResult) -> dict:
    """JSON-serializable result payload."""
    payload = {
        "tool": "pixel_diff/1",
        "status": "PASS" if result.passed else "FAIL",
        "reason": None if result.passed else "over_tolerance",
        "format": result.format,
        "width": result.width,
        "height": result.height,
        "pixels": result.pixels,
        "exact": result.exact,
        "within_tol": result.within_tol,
        "over_tol": result.over_tol,
        "tolerance": result.tolerance,
        "max_delta": result.max_delta,
        "channel_max": list(result.channel_max),
        "first_mismatch": None,
    }
    if result.first_mismatch is not None:
        m = result.first_mismatch
        payload["first_mismatch"] = {
            "x": m.x,
            "y": m.y,
            "reference": list(m.reference),
            "candidate": list(m.candidate),
            "max_delta": m.max_delta,
        }
    return payload


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Deterministic CPU-only PNG pixel diff (SceneKit RADV-control evidence).",
    )
    parser.add_argument("--reference", required=True, type=Path,
                        help="reference PNG (e.g. RADV-control snapshot)")
    parser.add_argument("--candidate", required=True, type=Path,
                        help="candidate PNG (e.g. native 1x snapshot)")
    parser.add_argument("--tolerance", type=int, default=0,
                        help="per-channel absolute LSB tolerance (0..255, default 0)")
    parser.add_argument("--json", action="store_true", help="emit one deterministic JSON object")
    return parser


def main(argv: Optional[list] = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    try:
        result = compare_files(args.reference, args.candidate, args.tolerance)
    except PixelDiffError as exc:
        print(f"pixel_diff: status=ERROR reason={exc.kind} detail={exc}")
        return 2
    if args.json:
        print(json.dumps(result_payload(result), sort_keys=True, separators=(",", ":")))
    else:
        print(format_result(result))
    return 0 if result.passed else 1


if __name__ == "__main__":
    sys.exit(main())
