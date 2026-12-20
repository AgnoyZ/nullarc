#!/bin/bash
#
# gen_av1_pattern_fixtures.sh — regenerate the deterministic 1080p AV1/VP9 IVF fixtures used by
# tools/vcn/vcn_media_probe.mm (--input) and tools/bench/nullarc_bench.sh.
#
# The fixtures are genuine, spec-compliant streams: three 1920x1080 frames of a four-quadrant
# luma pattern (Y = 235/81/16/145, chroma 128) encoded LOSSLESS, so a decoder must reproduce the
# source bytes exactly.  The first frame is an intra keyframe; frames 2-3 exercise inter
# prediction.  Expected luma mean is 119.25 for 8-bit and 477.0 for 10-bit (values scaled by 4).
#
# Requires an ffmpeg with libaom-av1 and libvpx-vp9 (e.g. FFMPEG=/path/to/ffmpeg).
# This script only writes fixtures; it never touches the GPU, VideoToolbox or the live stack.
#
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="${1:-$ROOT/tests/fixtures/av1}"
FFMPEG="${FFMPEG:-ffmpeg}"

command -v "$FFMPEG" >/dev/null 2>&1 || {
    echo "gen_av1_pattern_fixtures: ffmpeg not found (set FFMPEG=/path/to/ffmpeg)" >&2
    exit 2
}
command -v python3 >/dev/null 2>&1 || {
    echo "gen_av1_pattern_fixtures: python3 not found" >&2
    exit 2
}
"$FFMPEG" -hide_banner -encoders 2>/dev/null | grep -q 'libaom-av1' || {
    echo "gen_av1_pattern_fixtures: ffmpeg has no libaom-av1 encoder" >&2
    exit 2
}

mkdir -p "$OUT"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

python3 - "$TMP" <<'PY'
import struct
import sys

out = sys.argv[1]
W, H = 1920, 1080
base = [235, 81, 16, 145]  # TL, TR, BL, BR; identical mean every frame


def frame(values):
    tl, tr, bl, br = values
    y = bytearray(W * H)
    for row in range(H):
        top = row < H // 2
        line = bytearray(W)
        for x in range(W):
            left = x < W // 2
            line[x] = tl if (top and left) else tr if top else bl if left else br
        y[row * W:(row + 1) * W] = line
    u = bytes([128]) * ((W // 2) * (H // 2))
    return bytes(y) + u + u


frames = []
for shift in range(3):
    # Rotate the quadrant values so every frame still has mean 119.25.
    values = base[shift:] + base[:shift]
    frames.append(frame(values))

with open(out + "/pattern8.yuv", "wb") as f:
    f.write(b"".join(frames))
with open(out + "/pattern10.yuv", "wb") as f:
    for frame_bytes in frames:
        for value in frame_bytes:
            f.write(struct.pack("<H", value << 2))
print("pattern: 3 frames, 8-bit mean 119.25, 10-bit mean 477.0")
PY

"$FFMPEG" -hide_banner -loglevel error -y -f rawvideo -pix_fmt yuv420p -s 1920x1080 -r 30 \
    -i "$TMP/pattern8.yuv" -c:v libaom-av1 -crf 0 -b:v 0 \
    -aom-params lossless=1:cpu-used=8 -f ivf "$OUT/av1_pattern_8_1080p.ivf"
"$FFMPEG" -hide_banner -loglevel error -y -f rawvideo -pix_fmt yuv420p10le -s 1920x1080 -r 30 \
    -i "$TMP/pattern10.yuv" -c:v libaom-av1 -crf 0 -b:v 0 \
    -aom-params lossless=1:cpu-used=8 -profile:v 0 -f ivf "$OUT/av1_pattern_10_1080p.ivf"
"$FFMPEG" -hide_banner -loglevel error -y -f rawvideo -pix_fmt yuv420p -s 1920x1080 -r 30 \
    -i "$TMP/pattern8.yuv" -c:v libvpx-vp9 -lossless 1 -cpu-used 8 -row-mt 1 -f ivf \
    "$OUT/vp9_pattern_8_1080p.ivf"

"$FFMPEG" -hide_banner -loglevel error -y -i "$OUT/av1_pattern_8_1080p.ivf" \
    -f rawvideo -pix_fmt yuv420p "$TMP/dec8.yuv"
cmp "$TMP/pattern8.yuv" "$TMP/dec8.yuv"
"$FFMPEG" -hide_banner -loglevel error -y -i "$OUT/av1_pattern_10_1080p.ivf" \
    -f rawvideo -pix_fmt yuv420p10le "$TMP/dec10.yuv"
cmp "$TMP/pattern10.yuv" "$TMP/dec10.yuv"

# Emit the shared C header with the exact 1920x1080 frame-0 key temporal units embedded in
# tools/vcn/vcn_media_probe.mm and the offline AV1/VT tests (spec-valid trailing_bits + tiles).
python3 - "$OUT" <<'PY'
import struct
import sys
from pathlib import Path

out = Path(sys.argv[1])
lines = [
    "// SPDX-License-Identifier: MIT",
    "//",
    "// av1_keyframes_1080p.inc — generated deterministic 1920x1080 AV1 Main 8/10-bit lossless",
    "// key temporal units (frame 0 of tests/fixtures/av1/av1_pattern_{8,10}_1080p.ivf).",
    "// Each entry is a complete temporal unit: OBU_TEMPORAL_DELIMITER + OBU_SEQUENCE_HEADER",
    "// + OBU_FRAME, spec-valid with sequence_header_obu() trailing_bits() and libaom lossless",
    "// tile entropy. Shared by tools/vcn/vcn_media_probe.mm and the offline VT/AV1 tests.",
    "// Regenerate via tools/vcn/gen_av1_pattern_fixtures.sh (never touches GPU/VT).",
    "#ifndef PHX_AV1_KEYFRAMES_1080P_INC",
    "#define PHX_AV1_KEYFRAMES_1080P_INC",
]
for depth in (8, 10):
    data = (out / f"av1_pattern_{depth}_1080p.ivf").read_bytes()
    size, _pts = struct.unpack_from("<IQ", data, 32)
    frame = data[44:44 + size]
    assert len(frame) == size
    sym = f"kAv1Keyframe1080p{depth}"
    lines += ["", f"static const uint8_t {sym}[{len(frame)}] = {{"]
    for i in range(0, len(frame), 12):
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in frame[i:i + 12]) + ",")
    lines += ["};", f"#define {sym}Size {len(frame)}u"]
lines += ["", "#endif  // PHX_AV1_KEYFRAMES_1080P_INC", ""]
(out / "av1_keyframes_1080p.inc").write_text("\n".join(lines), encoding="utf-8")
PY

echo "gen_av1_pattern_fixtures: OK ($OUT)"
ls -l "$OUT"/av1_pattern_8_1080p.ivf "$OUT"/av1_pattern_10_1080p.ivf "$OUT"/vp9_pattern_8_1080p.ivf