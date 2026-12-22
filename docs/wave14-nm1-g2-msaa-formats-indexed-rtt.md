# Wave 14 W14-NM1 (Item 249) — G2 native 4x MSAA resolve, expanded formats + Depth16, indexed/instanced draws, and same-CB RTT

Status: **offline implementation and offline verification only.** No live GPU probe, no `sudo`, no
system/kext/AuxKC/EFI/NVRAM/`nvrm610.conf` mutation. `kKextBuild` remains **36**
(`src/phxbringup/v2/PhxV2Tables.h` untouched) and `libnullarc_air_nir.dylib` is **unchanged**
(exact 6 exports, exact 3 `/usr/lib` dependencies). The new MSAA resolve shaders are compiled through
the existing Graphics ABI v2 AIR → NIR → ACO compiler path at runtime; no new dylib capability is
required.

---

## 1. Root cause of Wave 11B `msaa4x_resolve` `2016/4096`

Wave 11B's resolve suffix called `nvmtl_gfx11_ext_emit_resolve()`, which only rebound `CB_COLOR0` to
the resolve target, set a fullscreen viewport and issued a 3-vertex `DRAW_INDEX_AUTO`. It bound **no
resolve PS, no NGG-VS and no T#/S# descriptors**. Whatever pixel shader the application had last bound
(the solid-fill PS) ran with stale `USER_DATA_PS` values and painted a flat colour over the resolve
target. The reported first mismatch `(63,0) got 128,64,191,255 want 255,0,0,255` is such a stale
constant; the `2016/4096` match count was the stale background left where the draw did not cover. The
4x source was never sampled at all.

## 2. GFX11 native 4x MSAA render + resolve

GFX11 has **no FMASK/CMASK**. G2 color targets use the linear color path (`SW_LINEAR`); linear MSAA
color is sample-split: the four samples of a pixel live in four planes at
`base + sample * pitch_bytes * height`, each a valid 2D linear image. The 4x attachment's backing span
is therefore `pitch_bytes * height * 4` (already the W11 backing plan).

The Wave 14 resolve is a **second 1x continuation pass inside the same IB**:

1. **Main 4x pass** (`nvmtl_g2_emit_pass`): full 4x state (`PA_SC_AA_CONFIG = 0x2020C002`,
   `PA_SC_MODE_CNTL_0 = 0x23`, standard 4x sample locations `0x622AE6AE`, centroid priority
   `0x32103210`, `DB_EQAA = 0x00132202`, `DB_ALPHA_TO_MASK = 0x00018700`,
   `CB_COLOR0_ATTRIB.NUM_FRAGMENTS = 2`, `DB_Z_INFO.NUM_SAMPLES = 2` for D32F depth).
2. **Inter-pass barrier** (`nvmtl_g2_emit_interpass_barrier`):
   - `EVENT_WRITE(VGT_FLUSH)` (+ `FLUSH_AND_INV_CB_META` when color-only),
   - PWS `RELEASE_MEM` with `FLUSH_AND_INV_CB_DATA_TS` (or `CACHE_FLUSH_AND_INV_TS` when depth active),
     `GLM/GLV/GL1/GL2 WB+INV`, `SEQ_FORWARD`, `PWS_ENABLE=1` and **`w2..w7 = 0`** (never merged with a
     64-bit fence),
   - PWS `ACQUIRE_MEM` waiting in `CP_ME` on `TS_SELECT` with `GCR_CNTL = GLI_INV | GLK_INV | GLV_INV |
     GL1_INV | GL2_INV | SEQ_FORWARD` so the resolve PS's texture unit reads fresh CB output,
   - cold-state reset: `PA_SC_VRS_OVERRIDE_CNTL = 0`, `GE_VRS_RATE = 0`, `DB_DEPTH_CONTROL = 0`,
     `DB_Z_INFO = 0`, `DB_STENCIL_INFO = 0`, `DB_STENCIL_CONTROL = 0`, `CB_BLEND0/1_CONTROL = 0`,
     `CB_COLOR_CONTROL = CB_NORMAL | ROP3_COPY`, `CB_TARGET_MASK = 0xF`, generic scissor to the
     resolve target bounds, `SPI_BARYC_CNTL = 0x00020000`.
3. **Resolve continuation pass** (`nvmtl_g2_emit_pass_ex(..., emit_context_control=0)`): no second
   `PKT3_CONTEXT_CONTROL`; 1x MSAA state restore, `CB_COLOR0` rebound to the 1x resolve target, full
   viewport/scissor, NGG-VS + resolve PS, 3-vertex `DRAW_INDEX_AUTO`, post-pass PWS flush and the
   final separate non-PWS 64-bit EOP fence `RELEASE_MEM` when `fence_va != 0`.

The resolve VS/PS are built-in AIR (`src/nmplugin/nvmtl_g2_resolve_air.h`, byte-identical to
`tests/fixtures/stage3_air_nir/g2_resolve_{vs,ps}.ll`):

- `g2_resolve_vs`: fullscreen triangle from `[[vertex_id]]`, exports `[[position]]` and a normalized
  UV varying through the GFX11 NGG-VS attribute ring (0 vertex buffers, 1 exported varying).
- `g2_resolve_ps`: reads the four sample planes with `air.read_texture_2d` (texelFetch) using four
  Set-0 2D T# descriptors at offsets `+0/+32/+64/+96`, sums them and multiplies by `0.25` (exact 1/4
  box filter). sRGB T# descriptors decode to linear so the average is in linear space and the sRGB
  resolve target re-encodes on CB write.

T# descriptors are 2D `SW_LINEAR` with the source format's exact `V_008F0C_GFX11_FORMAT_*` and the
source row pitch (`DEPTH_GFX10`/`PITCH_MSB`). Source backing must cover `pitch * height * 4`; resolve
target must be 1x, same dimensions/format, non-aliasing, and backed by VMID-B memory. The resolve
compiles through `g2_rt_compile_resolve_air()` (same injectable hook / `NVMTL_RENDER_G2_AIR_NIR=1`
bridge selection as application shaders) and is registered/validated like any other G2 pass.

### Fail-closed MSAA boundaries retained

- `sample_count` other than 1 or 4 → `UNSUPPORTED_MSAA` (2x/8x rejected).
- 4x resolve with MRT1 resolve target, 2x source, missing `resolveTexture`, mismatched format or
  dimensions, unaligned resolve VA, invalid pitch, aliased ranges, missing/undersized source native
  span, missing/undersized resolve backing, missing Set-0 staging slot, or depth/stencil resolve →
  `UNSUPPORTED_RESOLVE` / `UNSUPPORTED_MSAA`.
- 4x depth is D32F only; Depth16/D24S8 4x fail closed.
- Resolve shape is fixed to 4 T#s, 0 samplers, 1x RT, no depth; any other shape is rejected.

## 3. Expanded color formats and Depth16Unorm

Added `BGRA8Unorm_sRGB`, `R8Unorm`, and `RG8Unorm` to the G2 color format table alongside the
existing RGBA8/BGRA8/sRGB/RGBA16F/RGBA32F formats:

| Format | `CB_COLOR0_INFO` FORMAT | NUMBER_TYPE | COMP_SWAP | SX downconvert | FORCE_DST_ALPHA_1 |
| --- | --- | --- | --- | --- | --- |
| `BGRA8Unorm_sRGB` | `COLOR_8_8_8_8` (10) | `SRGB` (6) | `SWAP_ALT` (1) | `8_8_8_8` (5), eps 0 | 0 |
| `R8Unorm` | `COLOR_8` (1) | `UNORM` (0) | `SWAP_STD` (0) | `8_8_8_8` (5), eps `8BIT` (6) | 1 |
| `RG8Unorm` | `COLOR_8_8` (3) | `UNORM` (0) | `SWAP_STD` (0) | `8_8_8_8` (5), eps `8BIT` (6) | 1 |

`RGBA16Float`/`RGBA32Float` now also set `ROUND_MODE = 1` matching the verified extended format
table. Every supported format has exact linear 2D T# SRV parity (`FORMAT`, channel swizzle,
`BC_SWIZZLE`, custom pitch); sRGB T# reads decode to linear.

`MTLPixelFormatDepth16Unorm` is supported as a 1x depth-only attachment:

- `DB_Z_INFO` = `FORMAT(Z_16) | SW_MODE(24 = SW_64KB_Z_X) | ITERATE_256`; `DB_STENCIL_INFO` is
  `STENCIL_INVALID | ITERATE_256` (no stencil plane).
- `DB_RENDER_CONTROL` stays `0x60` (`DEPTH/STENCIL_COMPRESS_DISABLE`), never the GFX11 clear-pass
  bits; `MTLLoadActionClear` fills the host-mapped Z plane with 16-bit quantized elements
  (`round(clamp(depth,0,1) * 65535)`, `elem_bytes = 2`). A cleared plane is one repeated element, so
  the fill is invariant under the `SW_64KB_Z_X` permutation.
- Backing planner accepts 2D 1x Depth16Unorm with `SW_MODE = 24`, 64 KiB alignment, and a
  conservative 256×256 element (128 KiB) tile footprint that covers either 16-bit 64 KiB Z_X tile
  orientation.
- Depth16Unorm with a stencil attachment, 4x Depth16Unorm, `Depth24Unorm_Stencil8`, combined unsplit
  depth/stencil, and `Stencil8` standalone remain fail-closed.

## 4. Indexed and instanced draws

The existing GFX11 G2 draw path is retained and extended with explicit coverage:

- Indexed draws use `SET_UCONFIG_REG_INDEX idx=2` `VGT_INDEX_TYPE` (`VGT_INDEX_16` / `VGT_INDEX_32`),
  `PKT3_NUM_INSTANCES`, `PKT3_DRAW_INDEX_2` (`max_size`, 64-bit IBO VA, count, `DI_SRC_SEL_DMA`),
  `GE_INDX_OFFSET = base_vertex`, `VGT_INSTANCE_BASE_ID = base_instance`, and the trailing VS
  `USER_DATA_GS` `{base_vertex, first_instance}` pair. Both `MTLIndexTypeUInt16` and
  `MTLIndexTypeUInt32` and `baseVertex`/`baseInstance` are wired through the Metal encoder capture.
- Non-indexed draws use `PKT3_DRAW_INDEX_AUTO` + `PKT3_NUM_INSTANCES` with
  `GE_INDX_OFFSET = vertex_start` and `VGT_INSTANCE_BASE_ID = base_instance`.
- `instanceCount > 1` is covered by unit tests and new probe scenes (`instanced_draw` uses
  `[[instance_id]]` for three vertical thirds; `indexed_u16_u32_draw` draws left/right halves with
  UInt16 and UInt32 IBOs and `baseVertex = 1`).
- Index buffer bounds/alignment, zero counts, and indirect draws still fail closed before submission.

## 5. Same-command-buffer render-to-texture

The unified multi-pass coordinator now inspects G2 sampled fragment textures as well as G2 color/depth
attachments:

- `nvmtl_g2_runtime_capture_surface_usage()` reports sampled VMID-B ranges (`sampled_va/bytes`).
- The pre-flight scan rejects a G2 pass that samples its own active color, depth, or stencil target
  (feedback loop) and marks `rt_to_texture_edge` when a G2 pass samples an RT written by an earlier
  pass in the same command buffer.
- The existing inter-pass barrier emits the CB/DB PWS flush `RELEASE_MEM` (w2..w7 = 0) + full
  `ACQUIRE_MEM` invalidation (GLV/TCP, GL1, GL2, GLK, GLI, forward) + cold-state reset, preserving the
  split PWS vs separate 64-bit EOP fence rule. Pass A's CB target and Pass B's SRV use matching
  linear VMID-B layouts and exact T# format/pitch metadata.
- New multipass test covers G2→G2 RTT (Pass A D32F/indexed → Pass B textured) and verifies the
  transition, Set-0 T# contents, and all seven GFX11 invariants. New probe scene
  `multipass_rtt_same_cb` renders RGBA16Float offscreen in Pass A and samples it in Pass B in the same
  command buffer.

## 6. Probe and offline verification

`tools/metal_native_render_g2_probe.m` preserves the existing 13 checks and adds 8 scenes:
`depth_d16_overlap`, `indexed_u16_u32_draw`, `instanced_draw`, `srgb_and_rgba16f_formats`,
`r8_rg8_mask_sample`, `multipass_rtt_same_cb`, `failclosed_depth24s8`, and `failclosed_msaa2x`
(summary: `scenes=20 checks=21`). `failclosed_d16_depth` is now a native Depth16 path; the two new
`failclosed_*` scenes exercise genuinely unsupported depth format / 2x MSAA and must fall back to
RADV. `msaa4x_resolve` now uses the native 4x sample-split resolve.

Offline verification (all under `nice -n 15 -j2`, zero GPU submissions, zero live mutations):

- `make test-native-render-g2` — core G2 emitter/validator tests including Wave 14 formats, D16,
  barrier, resolve continuation and combined-IB validation.
- `make test-native-render-g2-runtime` — ASan/UBSan mock suite + real Graphics ABI v2 dylib suite
  (including real-dylib resolve AIR compile + full resolve IB encode).
- `make test-native-render-multipass` — G2→G2 RTT, G2→G1 chains, feedback loop and invariant tests.
- `make test-native-render-g2-probe` — standalone pure-C probe tests.
- `make test-metal-native-render-g2-probe` — probe source contract, zero-warning compile, offline modes.
- `make test-wave14-nm1` — the Wave 14 contract suite.
- `make test-native-iosurface-vmidb-shadowdiff` — IOSurface VMID-B + `shadow-diff[g2]` suite,
  including Wave 14 sRGB/R8/RG8 color-format resolution and shadow VA override checks.
- `tools/nullarc_offline_ci.py --jobs 2` — full offline CI.
- `.github/scripts/privacy_audit.py` — 0 violations.

## 7. Files changed

- `src/nmplugin/nvmtl_native_render_g2.h/.c` — new formats, D16, resolve continuation pass API,
  inter-pass barrier, continuation-aware validator, sample-loc tracking across passes.
- `src/nmplugin/nvmtl_g2_resolve_air.h` — embedded resolve VS/PS AIR.
- `src/nmplugin/nvmtl_native_render_g2_runtime.h/.c` — resolve shader compile/registration/pass,
  sample-plane T# table, D16 support/planner/clear, expanded format maps, resolve fail-closed checks,
  sampled-texture surface usage, `validate_ib_invariants_ex`.
- `src/nmplugin/nvmtl_pm4_gfx11_render.h/.c` — `nvmtl_gfx11_emit_preamble_ex` (continuation preamble).
- `src/nmplugin/nvmtl_native_render_g1_runtime.c` — allow only the exact 0-buffer NGG-VS prologue
  `0xBFB50003` emitted by ACO for the resolve VS; every other 0-buffer prologue still fails closed,
  and the classic ring_offsets prefix remains required for 1-buffer VS.
- `src/nmplugin/nvmtl_native_render_multipass.c` — G2 sampled texture feedback-loop and RT-to-texture
  dependency tracking.
- `tools/metal_native_render_g2_probe.m`, `tests/test_native_render_g2*.c`,
  `tests/test_native_render_multipass.c`, `tests/test_native_iosurface_vmidb_shadowdiff.c`,
  `tests/test_metal_native_render_g2_probe.py`,
  `tests/test_wave14_nm1_g2_msaa_formats_indexed_rtt.py`, `tests/fixtures/stage3_air_nir/g2_resolve_*.ll`,
  `Makefile`, `tools/nullarc_offline_ci.py`, `docs/wave14-nm1-g2-msaa-formats-indexed-rtt.md`.

No `src/phxbringup/` change (`kKextBuild` stays 36); no live GPU probe; no `sudo` or system mutation.
