# Wave 17B (Item 269) — Surgical Offline Fixes

Branch: `AgnoyZ/wave17b-live-fixes` against `AgnoyZ/nullarc:main` (`9e21a2ed`). **100% offline**:
`libnullarc_air_nir.dylib` was **not modified** (`tools/stage3_air_nir_poc/` and
`src/nmplugin/nvmtl_air_nir_loader.*` untouched); `kKextBuild` stays `36`; `NVMTL_AIR_COMPILER_FC` and
`NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF (exact `"1"` opt-in only).

## 1. Multiframe Case C regression (`src/nmplugin/NVMTLObjects.m`)

- Root cause: Wave 17 W17-NM1 moved `nvmtl_blit_cb_mark_ineligible()` in `renderCommandEncoderWithDescriptor:`
  behind `if (prior_non_render)`. A render-first CB whose `encodeWaitForEvent:`/`encodeSignalEvent:` created a
  0-op event-only `_nativeBlit` record (with or without a following signal) kept `brec != NULL` at commit, so
  `g2_candidate` (`!brec`) rejected the CB as mixed and `g2_cb_mixed_encoder_fallbacks` incremented.
- Fix: render-first branch calls `nvmtl_blit_cb_drop_event_only()` (drops a 0-op record **without** latching
  `_nativeBlitIneligible`, so a later real blit encoder can still join the mixed chain), and the commit snapshot
  drops any remaining event-only record when `!_nativeBlitUsed` via the pure-C
  `nvmtl_blit_rec_event_only_drop()` (`nvmtl_native_driver.h`). Real blit ops (`render -> blit`), prior
  blit-ops rejection (`blit -> render`), and prior non-render `mark_ineligible` semantics are unchanged.
- Events remain ordered through the sealed `NVMTLSubmissionPart` wait/signal parts consumed by
  `nvmtl_cb_collect_g2_events()` (same mechanism as Wave 16).

## 2. Native G2 vertex-format matrix (3-component W=0 / normalized formats)

- Root cause (live logs B1b/B2b): 15 of 29 `vfmt_matrix` sub-checks failed — 9 three-component formats
  (`Half3/Short3/Short3Norm/UShort3/UShort3Norm/UChar3/UChar3Norm/Int3/UInt3`) plus 6 normalized formats.
  Audit of the unchanged AIR → NIR frontend (`AIR_ARG_VERTEX_INPUT`) shows `[[stage_in]]` is lowered to plain
  per-lane global-memory loads whose lane count/width/kind come from the AIR `air.arg_type_name`
  (`half4`/`float4`/`short4`...). It **never** reads the GFX11 VBO V# (`FORMAT`/`DST_SEL`) and performs no
  Metal format conversion or default-component fill. Missing components read adjacent/padded bytes (zero), and
  normalized integer formats were read as raw floats. The V# metadata itself already matched GFX11/RADV
  (`XYZ1` for 3-component, `XY01`/`X001` for 2/1-component, 1 for missing W).
- Fix (driver-side, dylib unchanged): `nvmtl_native_render_g2_runtime.c` now parses `air.vertex_input`
  metadata from the captured VS AIR (`location` → AIR lane type) and, when the Metal vertex format is not
  raw-compatible with that AIR type, stages converted per-vertex records in the existing aux VMID-B slot and
  points the vertex-input table entry at that block (direct-compatible attributes keep the raw path). Bounds:
  per-attribute ≤ 1 MiB, total ≤ 4 MiB, ≤ 4096 vertices, non-indexed, `vertexStart == 0`, per-vertex step
  function, requires the new read-only `native_buf_host` IO callback (wired in `nvmtl_vk.c`); anything else
  fails closed to RADV (`UNSUPPORTED_STATE`) with zero native submission. Conversion implements Metal/Vulkan
  semantics for the 34-format matrix: missing Y/Z = 0, missing W = 1.0 (float/half/norm) or 1 (int/uint),
  `unorm n/max`, `snorm clamp(n/max_pos, -1, 1)`.
- Exhaustive C tests cover exact `FORMAT` + `DST_SEL_X/Y/Z/W` for all 34 VBO formats, the direct-vs-convert
  matrix, and converted record bytes.

## 3. Point-sprite `[[point_coord]]` / `[[point_size]]`

- Root cause: the G2 pass emitter never programmed `SPI_INTERP_CONTROL_0` (point sprite override selectors),
  `PA_SU_POINT_SIZE` / `PA_SU_POINT_MINMAX`, or the compiled `PA_CL_VS_OUT_CNTL` (it hardcoded 0, dropping
  `USE_VTX_POINT_SIZE` + `VS_OUT_MISC_*` from a `[[point_size]]` VS). The point rendered 1×1 (ring state) and
  `point_coord` read (0,0), producing a 1-pixel match plus 255 mismatched block pixels.
- Fix: `nvmtl_native_render_g2.c` emits `SPI_INTERP_CONTROL_0 = 0x086B` (`PNT_SPRITE_ENA`,
  `OVRD_X/Y/Z/W = S/T/0/1`, `TOP_1 = 0` for Metal top-left origin — matches RADV `radv_queue.c`), the RADV/G0
  PA_SU point-size defaults (`8|(8<<16)` and `0xFFFF<<16`), and the compiled
  `PA_CL_VS_OUT_CNTL` (`USE_VTX_POINT_SIZE` bit 16 for `[[point_size]]`). `nvmtl_g2_vs_desc_t` carries
  `pa_cl_vs_out_cntl`; runtime `g2_rt_build_draw_exp` expects the emitted values.

## 4. `validate_compiled_air` `TEXTURE_2D_ARRAY` / `DEPTH_2D` kind gate

- Root cause: the G2 compile validator only admitted kinds `0` (2D) / `1` (sampler) and reported kind 2/5 as
  `texture/sampler [[texture(0)]] binding exceeds G2 slot limit 8`. Downstream slot-map checks also admitted
  only kinds 0/1.
- Fix: `nvmtl_native_render_g1_runtime.h` names kinds 2/5; `g2_rt_tex_kind_admitted()` admits `TEXTURE_2D`,
  `SAMPLER` always and kinds 2/5 only when `nvmtl_air_nir_gfx_tex_ext_enabled()` (the loader's exact-`"1"`
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` / `TEX` token). Kind refusals now emit a distinct diagnostic from slot
  OOB; kind 2/5 flow through the T# encode branch and slot mask.

## 5. Upstream probe fixes

- `tools/metal_native_realapp_e2e_probe.m`: `rap_cametal_layer_new()` dlopens `AppKit.framework` before
  `NSClassFromString(@"CAMetalLayer")`; the borderless `NSWindow` now passes `styleMask = 0`
  (`NSWindowStyleMaskBorderless`, previously `1` = `NSWindowStyleMaskTitled`). Regression checks added in
  `tests/test_wave17_nm1_probes.py`.
- `tools/metal_wave17_coverage_probe.m`:
  - all 28 `w17_vs_*` vertex functions use named `struct W17VfmtIn_<fn>` + `[[stage_in]]`;
  - `compare_sampler_shadow` expectations use the compare-sampler reference-first convention
    (`compare(ref, depth)`, matching Vulkan/Metal): Less = black left / white right, LessEqual = all white —
    pure RADV control now passes 4096/4096;
  - `fc_shader` runs `fc_false` and `fc_true` in separate command buffers (single-pass CBs);
  - `w17_fs_mrt4` / `w17_fs_mrt3` derive their constant colours from a per-pixel varying so Apple's AIR is an
    `insertvalue` chain instead of a constant inline-struct aggregate return.
- Remaining unchanged-dylib limitation (Wave 18): the live dylib's AIR parser rejects inline-struct constant
  aggregates (`expected ',' or '}' in an inline struct type`); the probe workaround avoids that MSL/AIR shape
  but the parser itself still needs a dylib-side fix. `instanced_base_instance` is fixed driver-side: the
  runtime's `want_user` count and G1 VS validator now account for the compiled `base_instance` USER_DATA slot
  (mirroring `nvmtl_air_nir_gfx_layout.c`), so AIR exporting `air.base_instance` no longer trips the classic
  NGG `s[0:1]` prefix invariant or the user-SGPR formula.
