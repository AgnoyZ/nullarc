# VP9 fixtures

Deterministic VP9 samples used by the offline VCN 4.0.2 VP9 tests. Nothing here is ever
submitted to hardware by a test: `make test-vcn` / `tools/nullarc_offline_ci.py` are strictly CPU.

| File | Codec | Frames | Notes |
| --- | --- | --- | --- |
| `vp9_4k_8bit_3840x2160.ivf` | VP9 Profile 0, 8-bit 4:2:0 | 1 keyframe | 3840x2160, 2 tile columns, complete uncompressed header |
| `vp9_4k_10bit_3840x2160.ivf` | VP9 Profile 2, 10-bit 4:2:0 | 1 keyframe | 3840x2160, 2 tile columns, complete uncompressed header |
| `vp9_keyframes_4k.inc` | both | — | embedded C header mirroring frame 0 of each IVF |

The samples carry a complete, spec-shaped VP9 uncompressed frame header (VP9 bitstream spec
section 6.2): frame marker, profile, key-frame flags, the `0x49 0x83 0x42` sync code, color
config, 16-bit frame size, render size, refresh/parallel flags, frame context index, loop-filter
and quantization parameters, segmentation off, tile info (2 tile columns, 1 tile row) and the
16-bit `compressed_header_size`, followed by `byte_alignment()` and a deterministic tile payload.

**The tile payload is deterministic filler, not bool-coded picture data** — this generator does
not implement the VP9 default-probability entropy coder, so the samples are not decodable
pictures. They exist for the offline parser / DPB / stride / bounds tests, which read only the
uncompressed header (`phx_vp9_parser`) and derive surface pitch/height from the header geometry
(`phx_vp9_decoder`). Never submit them to VCN hardware as a reference decode; live acceptance
uses real VP9 clips.

Regenerate with:

```sh
python3 -B tools/vcn/gen_vp9_4k_fixtures.py
```
