# VCN 4.0.2 AV1, VP9 Broker and Live Benchmark Report (Item #79)

Status: **AV1 live decode PASS; VP9 `-12906` root cause definitive; benchmark dry-run and live baseline PASS.**

Baseline host: ThinkBook 16 G6 AHP, Ryzen 7 8845H, Radeon 780M (`gfx1103`), 2560x1600 120 Hz,
macOS Tahoe 26.7.2 (`25G332`), strict AMFI via `NMTrust.kext` + `NMTrustList.kext`. All live
runs used `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` with the Wave32 token, and
`taskpolicy -b nice -n 15` for builds.

Live stack under test (no kext or plugin was replaced by this item):

| Component | Live evidence |
| --- | --- |
| `PhxBringup` | `phx-build = 36`, VCN arena pool `134217728` bytes, backing `uma-wb-chunk` |
| `PhxAccel`, `NMTrust`, `NVMTLDriver` | loaded (`kextstat`), NMTrust `hashes=7`, `elsewhere=0` |
| `libphxvcnvt.dylib` | `/Library/GPUBundles/nvmtl/libphxvcnvt.dylib`, 594272 bytes, mtime 2026-12-14 22:55 |
| VCN routing | `debug.phx_vcn_vt = 1` |

The AV1 and VP9 results below are against the **running live plugin**, not a Stage 2 rebuild.
Stage 2 (rebuilding/redeploying `libphxvcnvt` and a kext candidate) was not performed.

## 1. Part A: real AV1 decode on VCN 4.0.2

### 1.1 Deterministic fixtures

`tools/vcn/gen_av1_pattern_fixtures.sh` builds a three-frame 1920x1080 YUV420 pattern (luma
quadrants 235/81/16/145, chroma 128; the quadrant order rotates per frame so every frame has the
same mean). It encodes with libaom-av1 (`-crf 0 -b:v 0 -aom-params lossless=1:cpu-used=8`) and
libvpx-vp9 (`-lossless 1`), then decodes each IVF with ffmpeg and requires `cmp` byte equality with
the source. The first frame is an intra keyframe; frames 2-3 use inter prediction.

| Fixture | Bytes | SHA-256 | Expected luma |
| --- | ---: | --- | --- |
| `tests/fixtures/av1/av1_pattern_8_1080p.ivf` | 1817 | `48f38ddd…50c274` | mean 119.25, min 16, max 235 |
| `tests/fixtures/av1/av1_pattern_10_1080p.ivf` | 1938 | `71bcd17c…790cf2` | mean 477.0, min 64, max 940 |
| `tests/fixtures/av1/vp9_pattern_8_1080p.ivf` | 2103 | `aa318416…d10b83` | mean 119.25 (VP9 control) |

Regeneration is deterministic: the script decoded and compared both AV1 streams back to the exact
source YUV, and a second run produced byte-identical IVF files.

### 1.2 Live decode results

Command shape:

```sh
env NVMTL_VCN_VT=1 NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  taskpolicy -b nice -n 15 tools/vcn/vcn_media_probe --live --no-build --expect-pool-mib 128 \
  --input tests/fixtures/av1/av1_pattern_8_1080p.ivf \
  --input-expect-frames 3 --input-expect-mean 119.25
```

| Stream | Created / hw | Frames / errors | Pixel format | Luma mean / min / max | Luma hash | Plugin calls | `phx_vcn_decodes` |
| --- | --- | --- | --- | --- | --- | ---: | --- |
| AV1 8-bit | 1 / 1 | 3 / 0 | `0x34323076` (NV12) | 119.250 / 16 / 235 | `0xd75838c5` | 1 | 164 → 166 |
| AV1 10-bit | 1 / 1 | 3 / 0 | `0x78343230` (P010) | 477.000 / 64 / 940 | `0xc3f0d1c5` | 1 | 166 → 171 |

In both runs `debug.phx_vcn_errors` stayed 0, all five fault counters stayed 0, and the
WindowServer PID was unchanged. The probe also asserts the exact frame count and the expected luma
mean within tolerance; the observed mean equals the lossless source mean exactly.

This is a genuine end-to-end VCN decode: the AV1 parser, probability tables, VCN command stream,
128 MiB coherent arena path and NV12/P010 output all ran on hardware through `libphxvcnvt`, and the
decoded pixels match the source pattern (not merely a successful session creation). No AV1
firmware/decoder defect was found, so no `src/vcn/` change was needed. The 10-bit path produces
P010 and preserves the expected 10-bit range (64..940).

## 2. Part B: macOS x86_64 VP9 `-12906` root cause

### 2.1 Tool

`tools/vcn/vp9_broker_diag.sh` builds and runs `tools/vcn/vp9_broker_diag.mm`. It is read-only:
it `dlopen`s the live plugin, calls `NMXVT_Register(1500)` / `NVEncVT_Register(1500)` if needed,
queries the private SPIs, and creates sessions but never submits work to VCN. A `--list-only` mode
dumps `VTCopyVideoDecoderList` without creating sessions.

`VTCopyVideoDecoderList` was confirmed by disassembly/lldb to have the signature
`OSStatus (const CFAllocatorRef, CFArrayRef *)`; the out-array is the second argument.

### 2.2 Hypotheses and observations

| Hypothesis | Test | Result |
| --- | --- | --- |
| H1: registration dictionary keys / registration silently failing | `VTRegisterVideoDecoderWithInfo` return code, list before/after | `register_rc=0`; list contains `org.nullarc.phxvcnvt.vp9.vp09` with `hw=1`. Not the cause. |
| H2: session specification flags (`nil`, `EnableHW`, `RequireHW`) | three synthetic `vp09` format descriptions | all return `-12906`, `plugin_calls=0`, no session. Not the cause. |
| H3: `vpcC` box/content/format description | synthetic CM format description with a valid `vpcC`, plus a real VP9 MP4 demuxed through AVFoundation | synthetic and real `vp09` both `-12906`; the format is not the gate. |
| H4: decoder list visibility | `VTCopyVideoDecoderList` before/after registration | plugin entry is listed (`vp09` count rises with the stub/plugin); listing is not sufficient for selection. |

### 2.3 Decisive positive control

The same deliberately throwing stub factory was registered for both codecs through the same API:

| Registered factory | Codec | Factory invoked? | Session status |
| --- | --- | --- | --- |
| `org.nullarc.item79.stub.vp09` | `vp09` | **never** (`vp09_stub_factory_calls=0`) | `-12906` |
| `org.nullarc.item79.stub.av01` | `av01` | **once** (`av01_stub_factory_calls=1`) | 0 (stub path reached) |

The plugin's own `av01` synthetic sessions succeed (`status=0`, `hw=1`), while its `vp09` sessions
never reach the factory. Unknown codec types (`ZZZZ`, `VP90`, `vp08`) behave exactly like `vp09`:
`-12906` with zero factory calls. `VTIsHardwareDecodeSupported` returns 0 for both `vp09` and
`av01`, so it is **not** the differentiator.

### 2.4 Conclusion

VideoToolbox's decoder broker only consults dynamically registered factories for codec types that
belong to the platform's built-in codec set. On Intel macOS that set includes `av01` (the Apple
software AV1 decoder is listed) but has no `vp09` entry, so `VTDecompressionSessionCreate` rejects
`vp09` before looking at the registered plugin or any other factory. This is an OS framework
boundary, not a plugin registration, format-description or session-spec bug. There is no
plugin-side fix: the same code is reached for `av01`, and no public/private registration API tested
changes the outcome. A fix would require a platform VP9 decoder or an OS-level routing change
outside this plugin; the existing opt-out/`-12906` quirk path remains correct.

Regression command (uses the real VP9 fixture, expects the block):

```sh
env NVMTL_VCN_VT=1 NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  taskpolicy -b nice -n 15 tools/vcn/vcn_media_e2e.sh --live --no-build --expect-pool-mib 128 \
  --skip-encode --skip-decode --skip-vp9-av1 \
  --input tests/fixtures/av1/vp9_pattern_8_1080p.ivf --input-bit-depth 8 \
  --expect-vp9-broker-block
```

Observed: `created=0`, `status=-12906 (kVTCouldNotFindVideoDecoderErr)`, `plugin_calls=0`,
no decode work submitted (`decodes` unchanged), zero counter changes, WindowServer PID unchanged.
Diagnostic JSON:
`"vp09_create_status":-12906, "vp09_stub_factory_calls":0, "av01_stub_factory_calls":1,
"block_reproduced":true`.

## 3. Part C: live benchmark

### 3.1 Coverage and modes

`tools/bench/nullarc_bench.sh`:

| Mode | Behaviour |
| --- | --- |
| `--dry-run` | Offline only. Builds the Metal/Vulkan/VCN helpers with `-Werror`, runs the CPU-only surface self-test and the VCN probe offline self-test, writes JSON/Markdown, exits 0, 0 GPU submits. |
| `--live` | Requires the Wave32 interlock, checks all five Phx fault counters and `debug.phx_vcn_errors` before/after **every** stage, pins the WindowServer PID, and aborts with exit 3 on any change. |

Stages: Metal device + Wave32 compute + MPS, Metal ray tracing (API query only, see below),
Vulkan compute, VideoToolbox VCN (H.264/HEVC/HEVC-Main10 + AV1), IOSurface commit/scheduled
latency under `relaxed` and FaceTime `strict_sync`, 120 Hz display pacing, APU telemetry, and a
read-only app compatibility matrix. `tools/bench/surface_commit_bench.mm` is the IOSurface helper;
its `--self-test` is CPU-only.

### 3.2 Dry run

`tools/bench/nullarc_bench.sh --dry-run` → exit 0, `status: pass`, `gpu_submits: 0`. The surface
self-test passed (`p50=3`, `p95=5` synthetic samples) and the VCN offline suite reported 24 PASS.

### 3.3 Live baseline (Radeon 780M, 26.7.2)

Gate: all five fault counters 0 before/after, `debug.phx_vcn_errors=0`, WindowServer PID 204
before/after, `gate.all_counters_unchanged=true`. Artifacts: `build/bench/latest.json` /
`latest.md` and the timestamped `build/bench/nullarc_bench_20261215T011642Z.json` (build artifacts,
not committed).

| Area | Result |
| --- | --- |
| Metal | effective wave 32; MPS matmul max abs error `0.000e+00`; `PASS (Wave32, 0 phx faults)`; ray tracing supported by the device |
| Vulkan | RADV PHOENIX, Mesa `26.3.0-devel`, `wave32_ok=true`, effective wave 32, heaps 682 MiB + 1365 MiB local |
| VCN | arena pool 128 MiB; 42 PASS / 0 FAIL; `decodes 128→156 encodes 108→123 errors 0→0 resets 0→0`; AV1 fixture mean 119.25 |
| IOSurface `relaxed` | commit p50 `8.7 µs` / p95 `16.2 µs`; scheduled p50 `24.1 µs` / p95 `38.9 µs`; completed p50 `493.2 µs` / p95 `554.2 µs` |
| IOSurface `strict_sync` (FaceTime) | commit p50 `1516.3 µs` / p95 `4564.3 µs`; scheduled p50 `1369.5 µs` / p95 `4496.3 µs`; completed p50 `1514.7 µs` / p95 `4528.8 µs` |
| Display | 391 VBL in 3 s (130/s); zero-copy flips 44, presented 44, fallbacks 0; late-VBL avg 179 µs, max 503629 µs |
| Telemetry | GFXCLK 800 MHz, busy 7%, socket 29717 mW, APU 18941 mW, GFX temp 3937 m°C, VRAM 462909440 B |
| Trust | NMTrust hashes 7, allowed 700, passed 378199, elsewhere 0 |
| Apps | Safari 27.2, QuickTime 10.5, Geekbench 7 7.1.0, FaceTime 36, Photo Booth 13.1; Chrome and Zoom not installed |

The profile log confirmed `relaxed` and `strict_sync` were actually selected (`app profile: <name>
-> <profile>`); the strict run used a FaceTime-named helper so the real app profile matched.
`strict_sync` waits synchronously per commit, so commit p50 rises from single-digit microseconds to
~1.5 ms; that is the intended FaceTime-style trade-off, not a regression of the relaxed path.

Metal ray tracing was **not** dispatched. `docs/ITEM70-RT-VA-AI-MATRIX.md` and
`tools/rtprobe/README.md` document that the current descriptor path raises `debug.phx_hang_kills`
and instruct not to repeat Metal ray-query dispatch. The bench records the device capability only
and marks `rt.dispatch = "skipped: Item #70 descriptor bug makes ray-query dispatch unsafe"`.

## 4. Verification summary

| Check | Result |
| --- | --- |
| `taskpolicy -b nice -n 15 make -j2 test-vcn test-security` | PASS, `security hardening: 8319 checks, 0 failures` |
| `env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test-vt` | PASS |
| `tools/bench/nullarc_bench.sh --dry-run` | PASS, exit 0, 0 GPU submits |
| `tools/bench/nullarc_bench.sh --live` | PASS, counters unchanged, WS PID 204 |
| AV1 8-bit / 10-bit live probe | PASS, exact expected luma, 0 errors |
| VP9 real-IVF regression | PASS (block reproduced as expected) |

Every live run in this report kept `debug.phx_hang_kills`, `debug.phx_soft_resets`,
`debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_pm_errors` at 0 and
`debug.phx_vcn_errors` at 0 before and after.

## 5. Deliverables

| File | Purpose |
| --- | --- |
| `tests/fixtures/av1/av1_pattern_{8,10}_1080p.ivf`, `vp9_pattern_8_1080p.ivf` | Deterministic lossless fixtures |
| `tools/vcn/gen_av1_pattern_fixtures.sh` | Regenerates and self-verifies the fixtures |
| `tools/vcn/vcn_media_probe.mm` | `--input-expect-*`, `--expect-vp9-broker-block`, AV1 VP9 quirk handling |
| `tools/vcn/vp9_broker_diag.{mm,sh}` | VP9 broker diagnostic and reproduction |
| `tools/bench/nullarc_bench.sh` | Dry-run/live benchmark suite |
| `tools/bench/surface_commit_bench.mm` | IOSurface commit/scheduled latency helper |
| `docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` | This report |

## 6. Limitations

- Results are from one 780M machine and one live baseline run; the bench is repeatable but the
  numbers are not a cross-device guarantee.
- AV1 decoding was verified on the live plugin; a Stage 2 rebuilt plugin/kext was not deployed.
- The AV1 fixtures are short lossless streams (one keyframe + two inter frames). They prove the
  decode path and pixel integrity, not long-GOP or film-content stress.
- VP9 remains unavailable through VT on this platform by OS design; the plugin-side path is
  correct but unreachable from `VTDecompressionSessionCreate`.
- Metal ray-query dispatch stays skipped until the Item #70 descriptor bug is fixed.