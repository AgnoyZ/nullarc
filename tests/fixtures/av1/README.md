# AV1 / VP9 1080p decode fixtures (Item #79)

Small, deterministic, genuine bitstreams used by `tools/vcn/vcn_media_probe.mm --input` and
`tools/bench/nullarc_bench.sh`:

| File | Codec | Frames | Luma mean | Notes |
| --- | --- | --- | --- | --- |
| `av1_pattern_8_1080p.ivf` | AV1 Main 8-bit 4:2:0 | 3 | 119.25 | lossless, keyframe + 2 inter frames |
| `av1_pattern_10_1080p.ivf` | AV1 Main 10-bit 4:2:0 | 3 | 477.0 | lossless, keyframe + 2 inter frames |
| `vp9_pattern_8_1080p.ivf` | VP9 Profile 0 8-bit | 3 | 119.25 | lossless; broker diagnostic input |
| `av1_4k_8bit_3840x2160.ivf` | AV1 Main 8-bit 4:2:0 (4K) | 1 | 128.0 | spec-valid 2x1 tiles, 128x128 SBs, DC_PRED skip=1 |
| `av1_4k_10bit_3840x2160.ivf` | AV1 Main 10-bit 4:2:0 (4K) | 1 | 512.0 | spec-valid 2x1 tiles, 128x128 SBs, DC_PRED skip=1 |

Each 1080p frame is four luma quadrants (235/81/16/145, chroma 128) with the quadrant values rotated
per frame, so decoded luma must be min=16, max=235, mean=119.25 at 8 bits (min=64, max=940,
mean=477.0 after the probe's 10-bit shift). Lossless encoding means a correct decoder reproduces
the source bytes exactly.

The 4K (`3840x2160`, Level 5.1) fixtures and `av1_keyframes_4k.inc` are generated deterministically
with exact AV1 Section 8.2.1 Daala arithmetic coding (using the default CDFs) and proper
`sequence_header_obu()` trailing bits, requiring dynamic GPUVM (`debug.phx_vcn_gpuvm=1`) on live
hardware (`162.0 MiB` 8-bit / `287.4 MiB` 10-bit).

Regenerate with:

```sh
FFMPEG=/path/to/ffmpeg tools/vcn/gen_av1_pattern_fixtures.sh
python3 -B tools/vcn/gen_av1_4k_fixtures.py
```