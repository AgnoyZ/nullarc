# Stage 3 Phase 18 — AIR→NIR Graphics Compiler & Loader Coverage (Wave 16 / W16-NM1)

Status: Wave 16 Track W16-NM1 offline deliverable. All checks are strictly offline: no live GPU probes, no
EFI/NVRAM/AuxKC or bundle/kext changes, `kKextBuild` stays **36**, Graphics ABI v2 and Compute ABI v1 are
unchanged, and the dylib still exports exactly **6 exported symbols** with **3 `/usr/lib` dependencies**
(`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`). All tests run under `nice -n 15` on both Mesa
`Release` (`build`) and `Debug` (`build-dbg`) trees when both are present.

## Scope

1. **Graphics Function Constant specialization contract** (`nvmtl_air_nir_compile_graphics_g2_ex`).
   - Typed `fc_specs` / `fc_count` and `fc_spec_str` are forwarded to the dylib's extended Graphics ABI v2
     options only when `NVMTL_AIR_COMPILER_FC=1` (or `NVMTL_AIR_COMPILER_PHASE15=1`) is active; otherwise FC
     modules fail closed before `dlopen`.
   - Required constants supplied → specialized ISA (different values produce distinct GFX11 ISA); required
     constants missing → fail closed (`unsupported_feature`, zero hits, no ISA); optional constants omitted →
     deterministic zero/false default fold identical to an explicit zero spec.
   - Fixtures use Apple's `MTL_FC_INIT` shape: `@name.MTL_FC_INIT_<idx>_<type>` globals in
     `section "air.fc_initializer"` plus `!air.function_constants` metadata (`phase18_gfx_vs_fc.ll`,
     `phase18_gfx_ps_fc.ll`).

2. **Frontend graphics sysvals** (`tools/stage3_air_nir_poc/air_nir_frontend.c`).
   - `air.point_coord` (fragment `float2`): lowered to two smooth pixel-barycentric
     `nir_load_interpolated_input` loads on a PS input slot allocated **after** every interpolated varying, so
     existing varying slot numbers and `OFFSET` fields are unchanged. `SPI_PS_INPUT_CNTL_i` carries
     `PT_SPRITE_TEX(1) | OFFSET(0x20)` = `0x00020020` and `PERSP_CENTER_ENA` is enabled.
   - `air.base_instance` (vertex/fragment `uint`): lowered through `nir_load_base_instance` →
     `sh->args.start_instance`. VS reserves the 2-word `{base_vertex, start_instance}` USER_DATA pair
     (`NULLARC_AIR_NIR_SLOT_BASE_INSTANCE`, size 2) matching the driver's existing appended VS pair order;
     PS reserves a single `start_instance` word (size 1). Neither counts toward `n_scalars`.
   - Existing `air.position`, `air.front_facing`, `air.sample_mask_in`, `air.vertex_id`, `air.instance_id`
     lowering is unchanged.

3. **Sampling completeness**.
   - `air.sample_texture_2d`: the `i1 is_lod` flag (argument 5) is now authoritative: fragment `is_lod=false`
     lowers to `nir_texop_tex` (implicit derivatives), `is_lod=true` lowers to `nir_texop_txl` with the
     explicit LOD. The scalar next to `is_lod` is wired as `nir_tex_src_bias` in the implicit fragment path
     when non-zero; `is_offset`/`offset` map to `nir_tex_src_offset`; non-zero `min_lod` maps to
     `nir_tex_src_min_lod`. Non-constant `is_lod` flags fail closed.
   - `air.sample_texture_2d_array`: same `is_lod`/bias/min_lod/offset handling with `is_array=true` and a
     3-component `(u, v, slice)` coordinate.
   - `air.sample_depth_2d`: same `is_lod` handling for depth sampling.
   - `air.sample_compare_depth_2d`: shadow-compare lowering verified offline (explicit-LOD `txl` with
     `is_shadow=true` and comparator source; implicit `tex` for short fragment forms).
   - `air.get_array_size_texture_2d_array` and 2D-array read/gather/write/query lowering verified through
     `phase18_tex2d_array_ops.ll` and `phase18_gfx_ps_tex2d_array.ll`.

4. **Controlled guard relaxations** (`src/nmplugin/nvmtl_air_nir_loader.c`, `nvmtl_air_nir_gfx_layout.{c,h}`).
   - New explicit opt-in token `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1` (exact `"1"` only; `NVMTL_AIR_COMPILER_TEX=1`
     is also honoured as the existing texture opt-in). Default OFF / fail-closed before `dlopen`.
   - G2 native-render compile entry (`nvmtl_air_nir_compile_graphics_g2[_ex]`) admits `texture2d_array` and
     `depth2d` graphics modules only with the token; the legacy Graphics ABI v2 entry gates `texture2d_array`
     and keeps the Phase 13 `depth2d` compare contract. The graphics binding-map parser maps
     `NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY` and `NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D` (new additive kind 5) and
     refuses both without the token.
   - Compute `air_parse_bindings` maps `depth2d` to `NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D` and keeps 2D-array and
     depth2d behind the existing `NVMTL_AIR_COMPILER_TEX=1` opt-in.
   - Always fail-closed (no token relaxes them): `texture3d`, `texturecube`, `texture1d`, `texture2d_ms`,
     `texture_buffer`, `depth2d_array`, `array_ref<texture...>`, `argbuf`/bindless, tessellation (`air.patch`),
     visible function tables/references, ray tracing, and mesh/object shaders.
   - `nvmtl_air_nir_gfx_layout_validate` accepts `NULLARC_AIR_NIR_SLOT_BASE_INSTANCE` in direct and
     argument-table layouts, and validates the VS texture binding layout (Set-0 descriptor table followed by
     the attribute ring) without changing the PS layout or existing G2 callers.
   - MRT3/MRT4 metadata parses cleanly through the loader: `col_format` `0x444` / `0x4444`, `cb_mask` `0xFFF` /
     `0xFFFF`.

## Fixtures & Tests

- Fixtures: `tests/fixtures/stage3_air/phase18_gfx_vs_fc.ll`, `phase18_gfx_ps_fc.ll`,
  `phase18_gfx_ps_point_coord.ll`, `phase18_gfx_ps_point_coord_only.ll`, `phase18_gfx_vs_base_instance.ll`,
  `phase18_gfx_ps_base_instance.ll`, `phase18_gfx_ps_tex2d_array.ll`, `phase18_gfx_ps_depth2d_compare.ll`,
  `phase18_gfx_ps_sample_lod.ll`, `phase18_gfx_vs_tex2d.ll`, `phase18_gfx_ps_mrt3.ll`,
  `phase18_gfx_ps_mrt4.ll`, `phase18_tex2d_array_ops.ll`, `phase18_tex_depth2d_compare.ll`.
- Suite: `tests/test_stage3_phase18_graphics.py` (contract checks always run; Mesa checks run when
  `MESA_DIR`/`MESA_BUILD` are set, including `Release`/`Debug` dylib parity, exact 6 exported symbols / 3
  `/usr/lib` dependencies, direct dylib + loader + `air_nir_phase1` ISA parity).
- C unit suite: `tests/test_air_nir_loader.c` extended with Phase 18 selection rules, compute depth2d kind
  validation, graphics binding-map kinds/sysvals, controlled guard relaxation, base_instance layout contract,
  and the `--g2` loader CLI mode (ASan/UBSan, CPU only).

## Offline Commands

```sh
# Dylib + tools + suite (Release)
MESA_DIR=<mesa-min> MESA_BUILD=<mesa-min>/build \
  nice -n 15 python3 -B tests/test_stage3_phase18_graphics.py
# Debug parity (same suite against the Debug tree)
MESA_DIR=<mesa-min> MESA_BUILD=<mesa-min>/build-dbg \
  nice -n 15 python3 -B tests/test_stage3_phase18_graphics.py
# Loader unit suite
nice -n 15 make -j1 build/tests/test_air_nir_loader && nice -n 15 build/tests/test_air_nir_loader
# Privacy audit
nice -n 15 python3 -B .github/scripts/privacy_audit.py
```

Shared CI wiring (`Makefile`, `tools/nullarc_offline_ci.py`) is intentionally left to the Wave 16 integration
step to avoid merge conflicts across the three parallel tracks. The implicit-LOD correction intentionally
changes the ISA hash of the legacy `gfx_ps_textured_quad.ll` fixture; its pinned SHA-256 in
`tests/test_stage3_3d_fixtures.py` is owned by the integration/3D-fixture step and was not modified here.
