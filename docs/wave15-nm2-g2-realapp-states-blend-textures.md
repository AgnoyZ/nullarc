# Wave 15 W15-NM2 (Item 263) — Native Render G2 Real-App Dynamic State, Full Blend & Multi-Texture/Sampler

Pure user-mode, 100% offline implementation in `src/nmplugin/` (no changes to `src/phxbringup/`,
`src/phxaccel/`, `src/smcphx/`, `src/phxcppc/`, `tools/stage3_air_nir_poc/` or EFI; `kKextBuild`
remains `36`).

## Audit of real-app G2 fallback gates (before this wave)

| Fallback mask | Cause found | W15-NM2 result |
|---|---|---|
| `NVMTL_G2_FB_UNSUPPORTED_STATE` | `nvmtl_g2_runtime_capture_set_blend_color()` marked any non-zero blend color ineligible | Fixed: dynamic `CB_BLEND_RED/GREEN/BLUE/ALPHA` per draw |
| `NVMTL_G2_FB_UNSUPPORTED_STATE` | `setTriangleFillMode:Lines` marked ineligible | Fixed: `PA_SU_SC_MODE_CNTL` `POLY_MODE=DUAL_MODE` + `X_DRAW_LINES` + `KEEP_TOGETHER_ENABLE` |
| `NVMTL_G2_FB_UNSUPPORTED_STATE` | `g2_rt_map_blend()` only mapped premul / straight / additive with `Add` | Fixed: full 15-factor × 5-op Metal 1-source blend model |
| `NVMTL_G2_FB_UNSUPPORTED_TEXTURE` | Runtime required exactly 1 texture + ≤1 sampler and a 64 B Set-0 slot | Fixed: up to 4 T# + 4 S# (`(n_tex+n_samp)*32` B Set-0 table) |
| (ok) | Per-draw viewport/scissor/cull/winding/write mask already emitted as deltas (Wave 10) | Retained and covered by new multi-draw tests |
| (ok) | `setVertexBytes`/`setFragmentBytes` already staged through the per-CB bytes ring + native VMID-B | Covered by new mixed-bytes multi-draw test |

## Implementation summary

### Full Metal blend model (`nvmtl_native_render_g2.h/.c`)
- New `nvmtl_g2_blend_state_t` (enabled + RGB/Alpha src/dst factors and ops) with public
  `nvmtl_g2_encode_blend_state()`.
- GFX11 translation mirrors Mesa RADV `radv_translate_blend_equation()` (verified against
  `mesa/src/amd/vulkan/radv_pipeline_graphics.c` and `build/src/amd/common/amdgfxregs.h`):
  - Factors 0..10 as `V_028780_BLEND_*`; `BlendColor`/`OneMinusBlendColor` → GFX11
    `CONSTANT_COLOR_GFX11 (11)` / `ONE_MINUS_CONSTANT_COLOR_GFX11 (12)`;
    `BlendAlpha`/`OneMinusBlendAlpha` → GFX11 `CONSTANT_ALPHA_GFX11 (17)` /
    `ONE_MINUS_CONSTANT_ALPHA_GFX11 (18)`.
  - Ops: Add→`DST_PLUS_SRC(0)`, Subtract→`SRC_MINUS_DST(1)`, ReverseSubtract→`DST_MINUS_SRC(4)`,
    Min→`MIN_DST_SRC(2)`, Max→`MAX_DST_SRC(3)`; MIN/MAX normalize factors to ONE (RADV parity).
  - `SX_MRTn_BLEND_OPT` produces the full RADV opt factor/comb mapping (including `uses_dst`
    interdependencies and the `SRC_ALPHA_SATURATE` special case).
  - `SEPARATE_ALPHA_BLEND=1` with explicit alpha fields; `CB_TARGET_MASK` per-channel write mask
    (Metal RGBA bits → GFX11 R=1/G=2/B=4/A=8) unchanged and exercised.
  - Dual-source `Source1*` factors (15..18) fail closed in the original equation before MIN/MAX
    normalization; out-of-range ops/factors fail closed.
- New `PA_SU_SC_MODE_CNTL` line-fill encoding (`POLY_MODE=DUAL_MODE`, front/back `X_DRAW_LINES`,
  `KEEP_TOGETHER_ENABLE=1`) matches `radv_emit_raster_state()`.
- Dynamic `CB_BLEND_RED..ALPHA` (4 contiguous float32 regs at `0x28414..0x28420`) emitted at pass
  level and as per-draw deltas when the blend color changes.
- Core validator `nvmtl_g2_validate_ib_ex()` rejects non-finite `CB_BLEND_*` color, out-of-range or
  dual-source `CB_BLENDn_CONTROL` factors, and inconsistent `PA_SU_SC_MODE_CNTL` fill bits.

### Runtime (`nvmtl_native_render_g2_runtime.c`)
- Per-draw snapshot now includes blend color (`setBlendColor`); `setTriangleFillMode:Lines` and
  non-zero blend color no longer mark the capture ineligible.
- Pipelines map to the full blend state per color target (dual-source still fails closed).
- Multi-texture: up to 4 fragment T# + 4 sampler S# in the Set-0 table
  (`n_textures*32` T# slots then `n_samplers*32` S# slots, matching the Graphics ABI v2 loader slot
  order `table_byte_off = index*32`); Metal binding slots must be contiguous from 0; missing sampler
  slots use a linear clamp default; T#/S# encode failures (unsupported format/tiling/VMID-B VA,
  custom border color, compare/anisotropy refusal) fail closed to `UNSUPPORTED_TEXTURE`.
- Invariant validator expected-register tables mirror the new blend/line-fill/blend-color emissions.

### Probe and tests
- `tools/metal_native_realapp_e2e_probe.m`: UI compositing stack (premul/straight/additive,
  blendColor, scissor, viewport quadrants, writeMask), multi-texture + multi-sampler +
  `setFragmentBytes`, depth-tested 3D cull/winding + `setVertexBytes`, multi-frame present contract.
  `--self-test`, `--validate-source`, `--dry-run` all exit 0 with `gpu_calls=0`; `--live` requires
  `--i-understand-live-gpu` (never run in this wave).
- `tests/test_wave15_nm2_g2_realapp.c`: exhaustive 15-factor × 5-op blend matrix (+ RGB×Alpha cross),
  dual-source fail-closed, multi-draw dynamic state deltas in one IB, 4 T# + 4 S# classification /
  emission / validation.
- `tests/test_native_render_g2_runtime.c`: runtime multi-texture Set-0 table, subtract/reverse-
  subtract + constant-color blend, blend color registers, mixed vertex/fragment bytes per-draw BDAs,
  and a real-dylib Graphics ABI v2 bridge test compiling
  `tests/fixtures/stage3_air/wave15_ps_multitex.ll` (2 textures + 2 samplers + fragment buffer) into
  a validated G2 PM4 IB (`G2_BRIDGE_REAL_DYLIB checks=68 failed=0`).
- `tests/test_wave15_nm2_realapp_probe.py`: offline probe contract checks.
- `make test-wave15-nm2` registered in `tools/nullarc_offline_ci.py`.

## Known limitations (fail closed to RADV)
- Dual-source blending (`Source1*`), MSAA > 1x (unchanged), 3D/cube/array textures, non-linear
  tiled fragment textures, custom sampler border colors, compare samplers and anisotropy > 1.
- Multi-texture Set-0 layout assumes the AIR-NIR Graphics ABI v2 declaration order (textures before
  samplers); shaders declaring interleaved texture/sampler arguments are not yet modelled per-slot.
