#!/usr/bin/env python3
"""Generate the two stage-2 panels: the frozen e754 frame, identical inside the ROI, differing only in the
out-of-ROI marker band.

These are synthetic PNGs (no screenshot pixels).  The animation in ws_anim_scaled is a magenta band that sweeps
left -> right at image y=1430..1510.  p1 has it at x=0, p2 at x=1000.  Because the band never touches the fixed
ROI (1024,544,512,512) or the phx_e754_pattern bar sample rows (y=200/1300), the two panels satisfy both:

    imgdiff p1 p2 --roi 1024,544,512,512      -> IDENTICAL   (frozen ROI unchanged)
    imgdiff p1 p2 --roi 0,0,2560,1600         -> DIFF        (the marker band actually changed)

That pair is the positive pixel control the stage-2 runbook asserts; it does not claim a real capture.
"""
from pathlib import Path
import hashlib
import struct
import zlib

ROOT = Path(__file__).resolve().parent
W, H = 2560, 1600
RX, RY, RW, RH = 1024, 544, 512, 512
BAND_Y, BAND_H, MARKER_W = 1430, 80, 240


def chunk(tag: bytes, data: bytes) -> bytes:
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))


def write_png(path: Path, rgb: bytes) -> str:
    raw = bytearray()
    stride = W * 3
    for y in range(H):
        raw.append(0)
        raw += rgb[y * stride:(y + 1) * stride]
    blob = (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b""))
    path.write_bytes(blob)
    return hashlib.sha256(blob).hexdigest()


def rect(rgb: bytearray, x0: int, y0: int, x1: int, y1: int, color) -> None:
    row = bytes(color) * max(0, x1 - x0)
    for y in range(max(0, y0), min(H, y1)):
        off = (y * W + max(0, x0)) * 3
        rgb[off:off + len(row)] = row


def build(marker_x: int) -> bytes:
    rgb = bytearray(W * H * 3)
    for i in range(8):
        color = (242 if i & 1 else 26, 230 if i & 2 else 38, 217 if i & 4 else 51)
        rect(rgb, (i * W) // 8, 0, ((i + 1) * W) // 8, H, color)
    for cy in range(RH // 16):
        for cx in range(RW // 16):
            white = ((cx + cy) & 1) != 0
            rect(rgb, RX + cx * 16, RY + cy * 16, RX + (cx + 1) * 16, RY + (cy + 1) * 16,
                 (255, 255, 255) if white else (0, 0, 0))
    m = 8
    rect(rgb, RX, RY, RX + RW, RY + m, (255, 0, 0))
    rect(rgb, RX + RW - m, RY, RX + RW, RY + RH, (0, 255, 0))
    rect(rgb, RX, RY + RH - m, RX + RW, RY + RH, (0, 0, 255))
    rect(rgb, RX, RY, RX + m, RY + RH, (255, 255, 255))
    rect(rgb, marker_x, BAND_Y, marker_x + MARKER_W, BAND_Y + BAND_H, (255, 0, 255))
    return bytes(rgb)


def main() -> None:
    ROOT.mkdir(parents=True, exist_ok=True)
    for name, x in (("anim-p1.png", 0), ("anim-p2.png", 1000)):
        digest = write_png(ROOT / name, build(x))
        print("%s  %s marker_x=%d" % (digest, name, x))


if __name__ == "__main__":
    main()
