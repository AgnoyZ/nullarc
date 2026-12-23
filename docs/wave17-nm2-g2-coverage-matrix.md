# Wave 17 W17-NM2 (Item 269) — G2 Coverage Matrix, 8 Fragment T# Support & Capture Diagnostics

- **Track:** W17-NM2 (offline-only; zero live GPU/Metal probes, zero sudo, zero EFI/AuxKC/NVRAM changes).
- **Scope:** pure userland (`NVMTLDriver.bundle`); `kKextBuild=36` unchanged; Wave32 interlock untouched.
- **Frozen contracts preserved:** I-ALIGN (`align_bytes=256, sw_mode=0, pitch=align(width*bpp,256),
  primary=pitch*height` for 1x color), I-CAP (exact `nvmtl_g2_runtime_capture_ineligible_mask()` /
  `nvmtl_g2_runtime_last_fail_mask()` masks and signatures), I-LOADER (`NVMTL_AIR_COMPILER_FC` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain opt-in exact `"1"`, default OFF).

## 1. Fragment Texture / Sampler Cap 4 → 8

`NVMTL_G2_MAX_FRAG_TEXTURES` in `src/nmplugin/nvmtl_native_render_g2.h` is raised from `4` to `8`, with
matching `NVMTL_G2_MAX_FRAG_SAMPLERS = 8` and `NVMTL_G2_MAX_FRAG_TEX_SLOTS = 16`. The runtime already
sized its capture arrays at `NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES = 8` / `..._SAMPLERS = 8`; the remaining
4-slot gates were audited and lifted end-to-end:

| Location | Change |
|---|---|
| `nvmtl_native_render_g2.h` | `NVMTL_G2_MAX_FRAG_TEXTURES 8u`, new `NVMTL_G2_MAX_FRAG_SAMPLERS 8u`, `NVMTL_G2_MAX_FRAG_TEX_SLOTS 16u` |
| `nvmtl_native_render_g2.c` (`nvmtl_g2_classify_pass`) | Admits up to 8 T# + 8 S# (16 slots); rejects >8 of either or >16 total |
| `nvmtl_native_render_g2_runtime.h` | `NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS = 16u` |
| `nvmtl_native_render_g2_runtime.c` | Compile metadata gate (`g2_rt_validate_compiled_air`), encode metadata gate and `slot_map[16]` sized for 16 Set-0 slots; per-kind Metal index caps (8 textures / 8 samplers); `_Static_assert`s prove the 512 B table fits the 16 KiB runtime staging slot and the 1024 B GFX11 mixed-table cap |
| `nvmtl_native_render_g1_exec.{c,h}` | Audited: G1 exec only models the legacy 1 T# + 1 S# Set-0 path; no change required |
| `nvmtl_pm4_gfx11_tex.{c,h}` | Audited: 8/16/32/48-entry Set-0 layout builders and 16 B S# / 32 B T# descriptors already support 16 slots; no change required |

The G2 Set-0 table is `n_textures + n_samplers` slots at 32 B spacing (512 B for 8 + 8), addressed by the
PS `USER_DATA_PS` table BDA after the buffer BDAs. The AIR binding-map order (argument order, potentially
interleaved `tex0,samp0,tex1,samp1,...`) is honored exactly; legacy synthetic hook shaders keep the dense
textures-then-samplers layout. A 9th fragment texture/sampler slot fails closed at capture with
`UNSUPPORTED_TEXTURE` and the structured `frag_tex_slot_oob` / `frag_samp_slot_oob` diagnostic.

## 2. Additive Per-Attempt Capture Diagnostics (`NVMTL_RENDER_G2_LOG=1`)

I-CAP frozen masks are untouched. Every capture-level `ineligible_mask` latch now routes through
`g2_rt_capture_latch()`, which records a compact `uint64_t` sub-reason bitmask (`NVMTL_G2_CAP_DIAG_*`)
on the capture in addition to the existing mask:

- `custom_sample_pos`, `rt_array`, `visibility_buf`, `counter_buf`, `prior_radv_encoder`,
  `rt_dim_overflow`, `mrt_overflow`, `iosurface_tiling`, `iosurface_state`, `iosurface_vmidb`,
  `iosurface_lease`, `pipeline_null`, `tess_fbfetch_storage`, `sample_count`,
  `pipeline_fc_malformed`, `pipeline_overflow`, `depth_bias`, `blend_color_nonfinite`,
  `vbuf_slot_oob`, `fbuf_slot_oob`, `frag_tex_slot_oob`, `frag_samp_slot_oob`,
  `sampler_compare_range`, `color_store_action`, `depth_store_resolve`, `stencil_store_resolve`,
  `non2d_or_mip_tex`, `subresource_state`, `draw_null`, `draw_overflow`, `draw_pipeline_missing`,
  `draw_indirect_tess`, `draw_prim_type`, `draw_index_type`, `poison_overflow`,
  `native_buf_overflow`, `other`.

The ObjC-side `note_ineligible()` guards are mapped without touching `NVMTLObjects.m`:
`UNSUPPORTED_TEXTURE` (sampled-texture metadata guard) → `non2d_or_mip_tex`;
`UNSUPPORTED_STATE` (attachment subresource / prior-RADV guard) → `subresource_state`; other masks →
`other`. The exact caller mask is always preserved.

Logging contract:
- With `NVMTL_RENDER_G2_LOG` unset/0, **nothing** is emitted at latch time (zero log spam).
- With `NVMTL_RENDER_G2_LOG=1`, each newly added sub-reason emits one line
  `nvmtl-g2: capture latch mask=0x... sub=0x... [names]`.
- The capture refusal at the encode mask check (`cap->ineligible_mask != 0`) formats the sub-reasons into
  both the refusal log (`nvmtl-g2: refuse mask=0x210 reason=capture marked ineligible sub=0x... [...]`)
  and `nvmtl_g2_runtime_last_error()`, making SceneKit's 5× `0x210` capture refusals fully transparent.
- Depth/color dimension mismatch logs the exact sizes:
  `depth attachment dims mismatch color (depth=WxH color=WxH)`.

Additive pure-C accessors: `nvmtl_g2_runtime_capture_diag_reasons()`,
`nvmtl_g2_runtime_capture_diag_name()`, `nvmtl_g2_runtime_capture_format_diag()`.

## 3. New 10-Scene Coverage Probe (`tools/metal_wave17_coverage_probe.m`)

Offline-first Objective-C probe mirroring `metal_native_render_g2_probe.m` conventions:
`--help`, `--dry-run`, `--self-test`, `--validate-source` exit 0 with `gpu_calls=0`; `--live` requires
`--i-understand-live-gpu` (else exit 3); `--scene <name|all>` / `--skip-scene <name[,...]>` filters;
offscreen only (Metal + Foundation, no AppKit); `NVMTL_RENDER_SHADOW_DIFF=1` compatible.

| # | Scene | Coverage |
|---|---|---|
| 1 | `mrt4_clear_blend` | 4 RTs (RGBA8 + BGRA8_sRGB + RGBA16F + R8), per-RT `LoadActionClear`, distinct blend/write masks, readback all 4 |
| 2 | `vfmt_matrix` | 29 vertex-format sub-checks (Half2/3/4, Short2/3/4 ±Normalized, UShort2/3/4 ±Normalized, UChar2/3/4 ±Normalized, Int/UInt 1–4); 3-component `DST_SEL=(X,Y,Z,1)` observed via W=1 |
| 3 | `compare_sampler_shadow` | `depth2d<float>` + compare samplers Less and LessEqual against a D32F target (gated by `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1`) |
| 4 | `texture2d_array_sample` | 2-layer `MTLTextureType2DArray` sampled by slice (gated by `GFX_TEX_EXT=1`) |
| 5 | `linestrip_prim` | `MTLPrimitiveTypeLineStrip`, exact single-row coverage |
| 6 | `point_sprite_coord` | `[[point_size]]` + `[[point_coord]]` on `MTLPrimitiveTypePoint` |
| 7 | `instanced_base_instance` | `instanceCount=3 baseInstance=5`, verifies `[[instance_id]]` + `[[base_instance]]` |
| 8 | `fc_shader` | `[[function_constant(0)]]` specialized via `MTLFunctionConstantValues` (false/true color paths; clean fail-closed without `NVMTL_AIR_COMPILER_FC=1`, native with `FC=1`) |
| 9 | `gfx_tex_ext_formats` | R16F, RG16F, R32F, BGR10A2Unorm, BGRA8_sRGB, Depth32Float, Depth16Unorm sampling (gated by `GFX_TEX_EXT=1`) |
| 10 | `mrt3_depth_stencil` | MRT3 + D32F_S8 split depth/stencil planes with stencil mask + Equal test |

`--self-test` runs deterministic CPU reference pixel checks for every scene (exact matches + single-pixel
corruption detection + sub-check tables + filter/gate semantics). `--validate-source` verifies the embedded
MSL tokens and structural balance; the Python suite also compiles the extracted MSL with `xcrun metal` when
the offline compiler is installed.

## 4. Offline Validation

- `tests/test_wave17_nm2_g2_coverage.c` (ASan + UBSan): 127 checks covering 8+8 core classify/emit,
  runtime encode with 512 B Set-0 table (dense + interleaved binding maps), PS USER_DATA Set-0 BDA,
  invariant validator pass + tamper rejection, 9th-slot OOB refusal, all capture diagnostic latches,
  log gating, depth dims mismatch message, and FC/GFX_TEX_EXT loader admission vs refusal.
- `tests/test_wave17_nm2_g2_coverage.py`: source contracts, probe compile + offline modes, MSL
  structural validation, C suite build/run.
- Existing `test_wave16_nm2_g2_core`, `test_wave16_nm2_g2_async_pool`,
  `test_native_render_g2_runtime` and `test_wave15_nm2_g2_realapp` remain 100% PASS.
- `NVMTLDriver` offline build via `src/nmplugin/build.sh` and privacy audit `--diff origin/main`: clean.

## 5. Integration Notes for the Live Gate (Owner-Gated, Separate)

The probe is complete and offline-verified. Three driver-side wiring points remain outside W17-NM2's
write set and must be resolved by the integrator before scenes 3/4/9 can report `g2_cb_native` on the 780M:

1. `NVMTLObjects.m` `setFragmentTexture:` still calls `nvmtl_g2_runtime_capture_set_frag_texture()`
   without the explicit format. Wiring `nvmtl_g2_runtime_capture_set_frag_texture_ex(..., 
   nvmtl_g2_runtime_tex_format_from_mtl(t.pixelFormat))` enables R16F/RG16F/R32F and linear depth T#s.
2. `NVMTLObjects.m` `setFragmentSamplerState:` does not yet call
   `nvmtl_g2_runtime_capture_set_frag_sampler_compare()` with the Metal compare function; without it,
   compare samplers fail closed at S# encode.
3. 2D-array sampling requires a linear VMID-B backing plan for `MTLTextureType2DArray` (the surface
   planner currently refuses `array_length > 1`), so `texture2d_array_sample` falls back cleanly to RADV.

Until those land, the affected scenes still produce exact pixels through RADV; `fc_shader` is the scene
that exercises the `NVMTL_AIR_COMPILER_FC` live shadow-diff gate end-to-end today. Graduation of
`NVMTL_AIR_COMPILER_FC` / `NVMTL_AIR_COMPILER_GFX_TEX_EXT` to per-app defaults remains a separate
integrator edit in `NVMTLLibraryLoad.m` after live shadow-diff PASS with 0 faults.
