# AV1 / VP9 1080p decode fixtures (Item #79)

Small, deterministic, genuine bitstreams used by `tools/vcn/vcn_media_probe.mm --input` and
`tools/bench/nullarc_bench.sh`:

| File | Codec | Frames | Luma mean | Notes |
| --- | --- | --- | --- | --- |
| `av1_pattern_8_1080p.ivf` | AV1 Main 8-bit 4:2:0 | 3 | 119.25 | lossless, keyframe + 2 inter frames |
| `av1_pattern_10_1080p.ivf` | AV1 Main 10-bit 4:2:0 | 3 | 477.0 | lossless, keyframe + 2 inter frames |
| `vp9_pattern_8_1080p.ivf` | VP9 Profile 0 8-bit | 3 | 119.25 | lossless; broker diagnostic input |

Each frame is four luma quadrants (235/81/16/145, chroma 128) with the quadrant values rotated
per frame, so decoded luma must be min=16, max=235, mean=119.25 at 8 bits (min=64, max=940,
mean=477.0 after the probe's 10-bit shift). Lossless encoding means a correct decoder reproduces
the source bytes exactly.

Regenerate with an ffmpeg that has `libaom-av1` and `libvpx-vp9`:

```sh
FFMPEG=/path/to/ffmpeg tools/vcn/gen_av1_pattern_fixtures.sh
```