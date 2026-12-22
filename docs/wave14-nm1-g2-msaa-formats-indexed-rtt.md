# Wave 14 W14-NM1 (Item 249) — G2 formats + Depth16, indexed/instanced draws, same-CB RTT, and Wave 14C 4x MSAA fail-closed

Status: **offline implementation and offline verification only.** No live GPU probe, no `sudo`, no
system/kext/AuxKC/EFI/NVRAM/`nvrm610.conf` mutation. `kKextBuild` remains **36**
(`src/phxbringup/v2/PhxV2Tables.h` untouched) and `libnullarc_air_nir.dylib` is **unchanged**
(exact 6 exports, exact 3 `/usr/lib` dependencies).

> **Wave 14C fix #1 (Item 254) supersedes the native 4x MSAA resolve attempt described in Wave 14B.**
> The native 4x MSAA path caused a 780M GFX ring hang in Stage S2-3b (`msaa4x_resolve`). Root cause
> and the full GFX11 hardware-boundary proof are in
> [`docs/wave14c-fix-g2-msaa4x-resolve-hang.md`](wave14c-fix-g2-msaa4x-resolve-hang.md).
> G2 now rejects every MSAA pass fail-closed to RADV (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`;
> `msaa4x_resolve` falls back with `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` = `0x800`, the exact Wave
> 12/13 live-proven 4096/4096, 0-fault RADV path). All other Wave 14 features stay native.

---

## 1. Root cause of Wave 11B `msaa4x_resolve` `2016/4096`

Wave 11B's resolve suffix called `nvmtl_gfx11_ext_emit_resolve()`, which only rebound `CB_COLOR0` to
the resolve target, set a fullscreen viewport and issued a 3-vertex `DRAW_INDEX_AUTO`. It bound **no
resolve PS, no NGG-VS and no T#/S# descriptors**. Whatever pixel shader the application had last bound
(the solid-fill PS) ran with stale `USER_DATA_PS` values and painted a flat colour over the resolve
target. The reported first mismatch `(63,0) got 128,64,191,255 want 255,0,0,255` is such a stale
constant; the `2016/4096` match count was the stale background left where the draw did not cover. The
4x source was never sampled at all.

## 2. Wave 14 4x MSAA resolve attempt → Wave 14C fail-closed boundary

Wave 14B tried to restore a native 4x→1x resolve by treating linear MSAA as four sample-split planes
(`base + sample * pitch_bytes * height`) and reading them through four `SW_LINEAR` 2D T# descriptors
from an embedded AIR resolve PS. That assumption does not match GFX11 hardware and caused a GPUVM
fault/hang in live Stage S2-3b:

- **Shadow-diff BO under-allocation (immediate fault).** `nvmtl_vk_native_render_g2_shadow_diff_start()`
  allocated the shadow color0 BO as `pitch * height` = **16384 bytes** for the 64×64 RGBA8 target,
  regardless of sample count, and `nvmtl_g2_runtime_capture_override_color0_va()` redirected only
  `color[0].gpu_va` without a size check. The four sample-plane T#s therefore pointed at
  `shadow_va + {0, 16384, 32768, 49152}`; planes 1–3 fell into the unmapped 48 KiB gap before the
  next VMID-B BO (the BO allocator maps exactly 16 KiB with 4 KiB GPUVM pages and advances the bump
  cursor to `+64 KiB`). The shader image loads hit unmapped PTEs → GPUVM fault → IP_GFX ring hang →
  `debug.phx_hang_kills` escalation, RADV completion witness timeout, `command_buffer_status_5`.
- **Hardware layout boundary (why native 4x MSAA cannot be kept on linear G2).** GFX11 has no
  FMASK/CMASK; MSAA color is stored in a tiled addrlib surface (`SW_64KB_R_X` / `SW_64KB_S_X` /
  `SW_64KB_D_X`, or smaller tile swizzles) whose swizzle bits interleave samples, and is sampled via
  an `SQ_RSRC_IMG_2D_MSAA` T# (`TYPE=14`, `LAST_LEVEL=log2(samples)`), not four `SW_LINEAR` 2D T#s.
  G2 only models 1x `SW_LINEAR` 2D surfaces and has no `ac_surface`/addrlib MSAA pitch, slice,
  epitch, or sample-interleaving geometry. This is **Case B**: do not guess or hack the MSAA layout.

**Wave 14C fix.**

- `nvmtl_g2_classify_pass()` rejects any `sample_count != 1` with `NVMTL_G2_REJECT_MSAA_UNSUPPORTED`;
  `g2_rt_encode_pass_internal()` fails closed before shader compile / ISA registration / Set-0 work
  with `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` (`0x800`) for 4x MSAA + resolve and
  `NVMTL_G2_FB_UNSUPPORTED_MSAA` (`0x400`) otherwise.
- `nvmtl_g2_validate_ib()` is now strictly 1x: any 4x `PA_SC_AA_CONFIG`, sample-loc pattern,
  `CB_COLORi_ATTRIB.NUM_FRAGMENTS`, or `DB_Z_INFO.NUM_SAMPLES` is rejected.
- `nvmtl_g2_runtime_plan_surface_backing()` refuses all 4x MSAA color/depth backing; the embedded
  `nvmtl_g2_resolve_air.h` shaders and `g2_resolve_{vs,ps}.ll` fixtures are removed.
- Shared shadow-diff fix: `nvmtl_g2_runtime_capture_color0_shadow_span()` computes the required
  1x `pitch * height` span and refuses MSAA/resolve targets; `nvmtl_g2_runtime_capture_override_color0_va()`
  now takes `shadow_bytes` and requires `shadow_bytes >= need` (matching the G1 contract).
- Generic `nvmtl_g2_emit_interpass_barrier()`, `nvmtl_g2_emit_pass_ex()` and `nvmtl_g2_validate_ib_ex()`
  primitives are retained and unit-tested for future tiled-MSAA/continuation work, but the runtime
  never emits a 4x MSAA or resolve IB.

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
RADV. `msaa4x_resolve` is now also fail-closed to RADV (Wave 14C) and is reported in the plan as
`unsupported_msaa=1 fail_closed_to_radv=1`.

Wave 14C adds `--scene <name[,name...]>` and `--skip-scene <name[,...]>` (repeatable) to isolate
individual scenes in `--live` and `--dry-run`, with offline `--self-test` coverage and exit code 2
for unknown/empty scene names before any Metal call.

Offline verification (all under `nice -n 15 -j2`, zero GPU submissions, zero live mutations):

- `make test-native-render-g2` — core G2 emitter/validator tests including Wave 14 formats, D16,
  barrier, continuation primitives and 1x-only validator tamper rejection.
- `make test-native-render-g2-runtime` — ASan/UBSan mock suite + real Graphics ABI v2 dylib suite
  (including Wave 14C 4x MSAA resolve fail-closed + shadow span checks).
- `make test-native-render-multipass` — G2→G2 RTT, G2→G1 chains, feedback loop and invariant tests.
- `make test-native-render-g2-probe` — standalone pure-C probe tests.
- `make test-metal-native-render-g2-probe` — probe source contract, zero-warning compile, offline modes,
  and `--scene`/`--skip-scene` filtering tests.
- `make test-wave14-nm1` — the Wave 14 + Wave 14C contract suite.
- `make test-native-iosurface-vmidb-shadowdiff` — IOSurface VMID-B + `shadow-diff[g2]` suite,
  including shadow span / undersized / MSAA refusal checks.
- `tools/nullarc_offline_ci.py --jobs 1` — full offline CI.
- `.github/scripts/privacy_audit.py` — 0 violations.

## 7. Files changed

- `src/nmplugin/nvmtl_native_render_g2.h/.c` — new formats, D16, generic barrier/continuation emitter
  primitives, 1x-only classifier/validator (Wave 14C MSAA fail-closed).
- `src/nmplugin/nvmtl_native_render_g2_runtime.h/.c` — formats, D16 support/planner/clear, resolve
  fail-closed, sampled-texture surface usage, shadow-diff color0 span/override size validation.
- `src/nmplugin/nvmtl_pm4_gfx11_render.h/.c` — `nvmtl_gfx11_emit_preamble_ex` (continuation preamble).
- `src/nmplugin/nvmtl_native_render_g1_runtime.c` — allow only the exact 0-buffer NGG-VS prologue
  `0xBFB50003` emitted by ACO for the resolve VS; every other 0-buffer prologue still fails closed,
  and the classic ring_offsets prefix remains required for 1-buffer VS.
- `src/nmplugin/nvmtl_native_render_multipass.c` — G2 sampled texture feedback-loop and RT-to-texture
  dependency tracking; shadow-diff override forwards `shadow_bytes`.
- `src/nmplugin/nvmtl_vk.c` — shadow-diff[g2] allocates the full shadow span and refuses MSAA/resolve.
- `tools/metal_native_render_g2_probe.m`, `tests/test_native_render_g2*.c`,
  `tests/test_native_render_multipass.c`, `tests/test_native_iosurface_vmidb_shadowdiff.c`,
  `tests/test_metal_native_render_g2_probe.py`,
  `tests/test_wave14_nm1_g2_msaa_formats_indexed_rtt.py`,
  `docs/wave14-nm1-g2-msaa-formats-indexed-rtt.md`, `docs/wave14c-fix-g2-msaa4x-resolve-hang.md`,
  `Makefile`.

No `src/phxbringup/` change (`kKextBuild` stays 36); no live GPU probe; no `sudo` or system mutation.
