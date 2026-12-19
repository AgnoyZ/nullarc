# Native Render G1 Desktop-Grade 2D Compositor Expansion & Shadow Pixel Diff (Item 173 / P5-2)

## Overview

Item 173 (P5-2) expands the strictly opt-in Native Render G1 runtime (`src/nmplugin/nvmtl_native_render_g1_runtime.h/.c`) to handle WindowServer-style 2D compositing workloads and introduces a reusable, default-OFF offscreen shadow pixel diff framework (`src/nmplugin/nvmtl_native_render_shadow_diff.h/.c`).

All new behavior is strictly **opt-in and fail-closed**:
- Default (`NVMTL_RENDER_BACKEND` unset or `radv`) and existing G1a/G2 paths remain 100% unchanged.
- Shadow pixel comparison is controlled by `NVMTL_RENDER_SHADOW_DIFF=1` (default OFF = single acquire atomic check, zero extra GPU work, zero CPU overhead).

---

## 1. WindowServer-Style 2D Compositing Expansion

### Supported Blend Modes & Per-Channel `writeMask`

`nvmtl_g1_runtime_encode_blend_state()` encodes exact GFX11 `CB_BLEND0_CONTROL` (`0x28780`), `CB_COLOR_CONTROL` (`0x28808` = `MODE(CB_NORMAL=1) | ROP3(0xCC) = 0x00CC0010`), `SX_MRT0_BLEND_OPT` (`0x28760`), and `CB_TARGET_MASK` (`0x28238`) for the 2D compositor hot subset:

| Mode | Metal Blend State (RGB / Alpha, Op) | `CB_BLEND0_CONTROL` | `CB_COLOR_CONTROL` |
| --- | --- | --- | --- |
| Replace | `blendingEnabled = NO` | `0x00000000` | `0x00CC0010` |
| Premultiplied SrcOver | `(ONE, ONE_MINUS_SRC_ALPHA, ADD)` / `(ONE, ONE_MINUS_SRC_ALPHA, ADD)` | `0x65010501` | `0x00CC0010` |
| Straight Alpha (A=One) | `(SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD)` / `(ONE, ONE_MINUS_SRC_ALPHA, ADD)` | `0x65010504` | `0x00CC0010` |
| Straight Alpha (A=SrcAlpha) | `(SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD)` / `(SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD)` | `0x65040504` | `0x00CC0010` |
| Additive | `(ONE, ONE, ADD)` / `(ONE, ONE, ADD)` | `0x61010101` | `0x00CC0010` |

- **Metal `MTLColorWriteMask` mapping**: Metal encodes `Alpha=1, Blue=2, Green=4, Red=8`; GFX11 `CB_TARGET_MASK` nibble 0 encodes `Red=1, Green=2, Blue=4, Alpha=8` (`nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask()`).
- **Fail-closed rejections**: Dual-source blend factors (`Source1*`), `MIN` / `MAX` / `Subtract` / `ReverseSubtract` operations, constant blend color factors, logic ops, and invalid `writeMask` bits fail closed cleanly with `NVMTL_G1_FB_UNSUPPORTED_BLEND` and zero GPU submissions.

### Dynamic Scissor & Multi-Layer Textured Quad Compositing

- `nvmtl_g1_runtime_encode_scissor_regs()` clamps `MTLScissorRect` safely to `[0, rt_w] x [0, rt_h]` using 64-bit arithmetic (preventing 32-bit overflow) and encodes `PA_SC_GENERIC_SCISSOR_TL` (`0x28240`, with `WINDOW_OFFSET_DISABLE=1`) and `PA_SC_GENERIC_SCISSOR_BR` (`0x28244`).
- Zero-area / empty clamped scissors are handled cleanly as no-op draws (skipped when other active draws exist; fail-closed if all draws in a pass are empty).
- Multi-draw / multi-layer passes (e.g., opaque wallpaper + translucent window + badge overlay + additive highlight) switch texture/sampler Set-0 slots, scissor rects, `CB_BLEND0_CONTROL`, `SX_MRT0_BLEND_OPT`, and `CB_TARGET_MASK` per draw while preserving cold VRS 1x1 reset (`PA_SC_VRS_OVERRIDE_CNTL=0`, `GE_VRS_RATE=0`), 1x sample-locs, and GFX11 CB coherency.

### Color Target Format Parity (`NUMBER_UNORM` vs `NUMBER_SRGB`)

`nvmtl_g1_runtime_encode_cb0_format()` validates the 4 supported 8-bit 2D compositor formats and fails closed on unsupported formats (e.g., `RGBA16Float`, `BGR10A2Unorm`):

| Metal Format | `CB_COLOR0_INFO` | `NUMBER_TYPE` | `COMP_SWAP` | `SX_BLEND_OPT_EPSILON` (FP16 export) |
| --- | --- | --- | --- | --- |
| `RGBA8Unorm` | `0x0002800A` | `NUMBER_UNORM` (0) | `SWAP_STD` (0) | `6` |
| `BGRA8Unorm` | `0x0002880A` | `NUMBER_UNORM` (0) | `SWAP_ALT` (1) | `6` |
| `RGBA8Unorm_sRGB` | `0x0002860A` | `NUMBER_SRGB` (6) | `SWAP_STD` (0) | `0` |
| `BGRA8Unorm_sRGB` | `0x00028E0A` | `NUMBER_SRGB` (6) | `SWAP_ALT` (1) | `0` |

### Enforced GFX11 Hardware Invariants

All 5 live-proven GFX11 invariants remain enforced on every emitted IB (including multi-PS passes):
1. NGG-VS `s[0:1]` (`ring_offsets`) prefix (`0xBE8E010C`) so `USER_DATA_GS_0` lands at `s8`.
2. `ac_nir_lower_ps_early` `alpha_func = COMPARE_FUNC_ALWAYS` (`Z_ORDER=EARLY_Z_THEN_LATE_Z`, `KILL_ENABLE` iff `has_discard`, reject `0x917E7E7E`).
3. `GE_PC_ALLOC` `OVERSUB_EN`/`NUM_PC_LINES` derived from `vs.rsrc4` `LATE_ALLOC_GS`.
4. Split post-pass PWS flush `RELEASE_MEM` + `ACQUIRE_MEM` separate from 64-bit EOP fence `RELEASE_MEM`.
5. `SPI_PS_INPUT_ENA/ADDR` Mesa `radv_compute_spi_ps_input()` dual invariants + `SPI_BARYC_CNTL = 0x00020000`.

---

## 2. Opt-In Offscreen Shadow Pixel Diff Framework

Implemented in pure C11 (`src/nmplugin/nvmtl_native_render_shadow_diff.h/.c`):

- **Environment Gates (Default OFF)**:
  - `NVMTL_RENDER_SHADOW_DIFF=1`: enables shadow comparison (any other value or unset keeps it OFF with zero overhead).
  - `NVMTL_RENDER_SHADOW_DIFF_TOL=<0..255>`: per-channel `max_delta` pass threshold (default `1`).
- **Comparison Features**:
  - Compares two RGBA8/BGRA8 offscreen pixel buffers (including mixed BGRA8 vs RGBA8 canonicalization).
  - Supports arbitrary padded row strides (including 44800B WindowServer linear pitches; padding bytes beyond `width * 4` are never read).
  - Optional ROI/scissor rectangle masking with safe clamping to surface bounds.
  - Reports per-channel `channel_max_delta[4]` (R, G, B, A), overall `max_delta`, `total_pixels`, `exact_pixels`, `within_tol_pixels`, `mismatched_pixels`, mismatch bounding box (`bbox_min_x/y..bbox_max_x/y`), and up to 16 sanitized mismatch sample coordinates.
- **Telemetry**:
  - Thread-safe aggregate counters (`passes_compared`, `passes_exact`, `passes_within_tol`, `passes_mismatched`, `worst_max_delta`) and sanitized one-line formatters (`nvmtl_g1_shadow_diff_format_stats`, `nvmtl_g1_shadow_diff_format_result`).

---

## 3. Offline Probe & Verification Targets

All validation targets are strictly offline (zero live GPU submissions, zero system mutations):

```sh
nice -n 15 make -j2 check-native-render-g1-compositor-compile
nice -n 15 make -j2 test-native-render-g1-compositor
nice -n 15 make -j2 test-metal-native-render-g1-compositor-probe
nice -n 15 make -j2 test-native-render-g1-runtime
nice -n 15 make -j2 check-nmplugin-compile
```

`tools/metal_native_render_g1_compositor_probe.m` supports `--self-test`, `--dry-run`, and `--validate-source` offline with `gpu_calls=0`, and refuses `--live` without explicit `--i-understand-live-gpu` (exit code 3).
