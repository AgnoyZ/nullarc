# Stage 3 Phase 9 — AIR → NIR Vertex & Fragment Graphics Shader Compiler Extension + 3D Pipeline/SPIR-V Cache Prewarm Audit

**Status: Phase 9 complete (100% offline).** Extended the Stage 3 host-only AIR → NIR → ACO compiler (`tools/stage3_air_nir_poc/`) to support opt-in **Vertex (`!air.vertex` → GFX11 Wave32 NGG-VS)** and **Fragment (`!air.fragment` → GFX11 Wave32 PS)** graphics shaders alongside full GFX11 register metadata (`RSRC1..4`, `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`, `PA_CL_VS_OUT_CNTL`, `SPI_PS_INPUT_ENA/ADDR`, `SPI_PS_IN_CONTROL`, `SPI_SHADER_COL_FORMAT`, `CB_SHADER_MASK`, `SPI_BARYC_CNTL`, `DB_SHADER_CONTROL`, and `SPI_PS_INPUT_CNTL_0..15`). All 4 hand-written MIT synthetic WindowServer G1 graphics fixtures compile cleanly through G1 NIR validation and G2 ACO Wave32 with **0 diagnostics** on **both** Mesa `build-dbg` and Release `build`, producing **byte-identical ISA and register metadata** across both trees. A bounded real-corpus graphics scan (`--graphics --allow-textures --limit=1000 --timeout=2`) compiles **28 / 113** real `!air.vertex` and `!air.fragment` modules cleanly through G1/G2 Wave32 (**4 / 36 VS** and **24 / 77 PS**) with **0 parse / G1 / ACO crashes** on both trees.

The existing compute dylib ABI (`libnullarc_air_nir.dylib`, `NVMTL_AIR_NIR_ABI_VERSION == 1`) remains **100% backward compatible**: it still exports the exact 3 compute symbols (`nm -gU`), links ONLY the exact 3 system libraries (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), rejects graphics and texture modules fail-closed by default, and passes all 11 Phase 6/7/8 compute fixtures with zero regressions.

Date: 2026-12-18.
Branch: `AgnoyZ/stage3-air-nir-graphics-vs-ps` (Item 138).
Zero live system mutations, zero GPU submissions, zero `src/nmplugin/` / `src/phxbringup/` / `src/phxaccel/` changes.

---

## 1. Executive Summary & Verification Matrix

| Gate | Requirement | Measured (`build-dbg` & Release `build`) | Verdict |
| --- | --- | --- | --- |
| **4 MIT Synthetic Graphics Fixtures** | `gfx_vs_quad_pos_uv`, `gfx_ps_solid_color`, `gfx_ps_textured_quad`, `gfx_ps_rounded_rect_mask` through G1 + G2 Wave32 | **4/4 PASS** on both `build-dbg` and `build`, zero ACO diagnostics, identical ISA/metadata | **PASS** |
| **Bounded Real-Corpus Graphics Scan** | `--graphics --allow-textures --limit=1000 --timeout=2` over read-only AIR cache | **28 / 113 PASS** (4 / 36 VS, 24 / 77 PS), **0 crashes** (`3.1s` dbg / `2.4s` rel) | **PASS** |
| **Fail-Closed Compute / Graphics Separation** | Default compute mode rejects `!air.vertex` & `!air.fragment`; graphics stages require explicit `AIR_NIR_OPT_ALLOW_GRAPHICS`; textures require `AIR_NIR_OPT_ALLOW_TEXTURES` | Verified fail-closed negative status codes on both `air_nir_phase1` and `libnullarc_air_nir.dylib` | **PASS** |
| **Compute Backward Compatibility (Phase 8)** | Zero regressions on all 11 Phase 6 + 7 + 8 compute fixtures | **11/11 PASS** on both `build-dbg` and `build` | **PASS** |
| **Dylib ABI & Link Boundary** | `nm -gU` 3 symbols; `otool -L` 3 system libs only | Exact 3 symbols (`_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`); `/usr/lib/{libc++.1,libSystem.B,libz.1}.dylib` only | **PASS** |
| **No-Mesa Exit-0 Skip** | `make test-stage3-phase9` & `stage3-air-nir-phase9-dry-run` without `MESA_DIR`/`MESA_BUILD` | Exits 0 cleanly with explicit skip notice | **PASS** |
| **Privacy & Hardware Safety** | `.github/scripts/privacy_audit.py --diff origin/main` + RAW audit; 0 GPU submissions | **0 violations**, 0 GPU submissions, 0 live mutations | **PASS** |

---

## 2. Graphics VS/PS ABI v2 Specification & Lowering Architecture

### 2.1 Stage Opt-In Contract (`tools/stage3_air_nir_poc/air_nir_abi.h`)

To keep the existing Phase 5–8 compute contract strictly fail-closed and backward compatible:

- `air_nir_opts.stage` accepts:
  - `AIR_NIR_STAGE_COMPUTE (1)`: `!air.kernel` → GFX11 Wave32 CS (default).
  - `AIR_NIR_STAGE_VERTEX (2)`: `!air.vertex` → GFX11 Wave32 NGG-VS (**requires `AIR_NIR_OPT_ALLOW_GRAPHICS`**).
  - `AIR_NIR_STAGE_FRAGMENT (3)`: `!air.fragment` → GFX11 Wave32 PS (**requires `AIR_NIR_OPT_ALLOW_GRAPHICS`**; 2D textures additionally require `AIR_NIR_OPT_ALLOW_TEXTURES`).
- Calling `air_nir_compile_text()` with `stage == 1` on a `!air.vertex` or `!air.fragment` module fails closed (`AIR_NIR_ERR_NO_KERNEL`).
- Calling `air_nir_compile_text()` with `stage == 2` or `3` without `AIR_NIR_OPT_ALLOW_GRAPHICS` fails closed (`AIR_NIR_ERR_ARG`).
- `libnullarc_air_nir.dylib` (`NVMTL_AIR_NIR_ABI_VERSION == 1`) continues to enforce `opts->stage == 1` and `opts->flags == 0`, so no existing `NVMTLDriver` compute caller can accidentally route graphics shaders until the follow-up G1b loader PR bumps or extends the runtime ABI in `src/nmplugin/nvmtl_air_nir_abi.h`.

### 2.2 Vertex Shader (`MESA_SHADER_VERTEX` → GFX11 Wave32 NGG-VS)

1. **AIR Metadata & Entry Lowering (`air_nir_frontend.c`):**
   - Parses `!air.vertex` root → entry function, child 0 (stage outputs: `"air.position"` → `VARYING_SLOT_POS`, `"air.vertex_output"` → `VARYING_SLOT_VAR0..15`, `"air.point_size"` → `VARYING_SLOT_PSIZ`), child 1 (inputs: `addrspace(1)`/`addrspace(2)` buffers, scalars, `"air.vertex_id"` → `nir_load_vertex_id_zero_base`, `"air.instance_id"` → `nir_load_instance_id`, optional 2D textures/samplers).
   - Fails closed cleanly on tessellation post-tessellation vertex shaders (`"air.patch"`) and fixed-function vertex fetch (`"air.vertex_input"`) pending vertex prolog integration.
   - Parses LLVM packed inline return structs (`<{ <4 x float>, <2 x float> }>`) and lowers `ret <ty> <val>` into `nir_store_output` instructions for `VARYING_SLOT_POS` and `VARYING_SLOT_VAR0..N`.
2. **GFX11 NGG-VS User SGPR & System Register Layout (Matches `nvmtl_native_render_g05`):**
   - Hardware merged ES/GS system SGPRs (`s0..s5`): `gs_tg_info`, `merged_wave_info`, `tess_offchip_offset`, `gs_attr_offset`, reserved `s4..s5`.
   - User SGPRs (`SPI_SHADER_USER_DATA_GS_0..`, mapped to `s8..`): buffers (2 dwords each) and scalars (1 dword each) in metadata order (or indirect 2-dword argument-table BDA if > 16 words), optional 2-dword Set-0 texture/sampler table BDA, and—when `vs_param_exports > 0`—a trailing **4-dword GFX11 SPI Attribute Ring `V#` descriptor** (`attr_ring_arg`, matching `nvmtl_g05_build_attr_ring_vdesc()`).
   - Hardware input VGPRs: `v0..v4` (`gs_vtx_offset[0..1]`, `gs_prim_id`, `gs_invocation_id`, `gs_vtx_offset[2]`), `v5 = vertex_id`, `v6..v7` unused, `v8 = instance_id`.
3. **NIR → ACO Pass Chain (`air_nir_compiler.c`):**
   - Runs `ac_nir_lower_ngg_nogs` (`GFX11`, `CHIP_PHOENIX`, `wave_size = 32`, `passthrough = true`, `early_prim_export = true`, `can_cull = false`, `has_param_exports = vs_num_params > 0`), emitting GFX11 `exp prim`, `exp pos0`, and swizzled `buffer_store_dwordx4` attribute-ring stores with the `has_attr_ring_wait_bug` barrier.
   - Lowers `nir_intrinsic_load_ring_attr_amd` directly to `sh->attr_ring_arg` before `ac_nir_lower_intrinsics_to_args(..., AC_HW_NEXT_GEN_GEOMETRY_SHADER)` and `aco_compile_shader`.
   - Exports `RSRC1_GS..RSRC4_GS`, `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`, `PA_CL_VS_OUT_CNTL`, `vs_param_exports`, and `vs_has_attr_ring`.

### 2.3 Fragment Shader (`MESA_SHADER_FRAGMENT` → GFX11 Wave32 PS)

1. **AIR Metadata & Entry Lowering (`air_nir_frontend.c`):**
   - Parses `!air.fragment` root → entry function, child 0 (`"air.render_target"` index 0 → `FRAG_RESULT_DATA0`; fails closed on MRT > 0), child 1 (`"air.position"` → `nir_load_frag_coord`, `"air.front_facing"` → `nir_load_front_face`, `"air.fragment_input"` → scalarized per-component `nir_load_interpolated_input` for perspective/linear or `nir_load_input` for flat, buffers `addrspace(2)`/`addrspace(1)`, and 2D textures/samplers reusing Phase 7/8 Set-0 `T#`/`S#` lowering).
   - Supports `air.discard_fragment` → `nir_demote` (marking `has_discard = 1` and `DB_SHADER_CONTROL.KILL_ENABLE = 1`), `air.dfdx`/`air.dfdy`/`air.fwidth`, and implicit-LOD `nir_texop_tex` for fragment `air.sample_texture_2d` calls alongside explicit-LOD `nir_texop_txl`.
   - Coerces non-1-bit branch conditions before `nir_jump_goto_if` so boolean `front_facing` / integer predicates never trigger `nir_lower_goto_ifs` bit-size assertions.
2. **GFX11 PS User SGPR & System Register Layout (Matches `nvmtl_native_render_g05`):**
   - User SGPRs (`SPI_SHADER_USER_DATA_PS_0..`, starting at `s0`): buffers/scalars (or arg-table pointer) followed by optional 2-dword Set-0 `T#`/`S#` descriptor table pointer.
   - System SGPR: `prim_mask` (used by `ac_nir_lower_fs_input_loads` for `lds_param_load`).
   - System VGPRs: compacted via `ac_compact_ps_vgpr_args(&sh->args, sh->ps_input_ena)` with GFX11's mandatory non-zero `SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR` invariant (minimum `PERSP_CENTER_ENA = 0x2`).
3. **NIR → ACO Pass Chain (`air_nir_compiler.c`):**
   - Runs `ac_nir_lower_ps_early` (`msaa_disabled = true`, `color_mask = 0xF`), `ac_nir_lower_ps_late` (`GFX11`, `use_aco = true`, `spi_shader_col_format = V_028714_SPI_SHADER_FP16_ABGR`), `ac_nir_lower_fs_input_loads`, `lower_gfx_attr_ring_and_frag_coord`, `ac_nir_lower_intrinsics_to_args(..., AC_HW_PIXEL_SHADER)`, and `aco_compile_shader` (Wave32).
   - Exports `RSRC1_PS..RSRC4_PS`, `SPI_PS_INPUT_ENA`, `SPI_PS_INPUT_ADDR`, `SPI_PS_IN_CONTROL`, `SPI_SHADER_COL_FORMAT`, `CB_SHADER_MASK`, `SPI_BARYC_CNTL`, `DB_SHADER_CONTROL`, `n_ps_input_cntl`, and `ps_input_cntl[0..15]`.

---

## 3. Dual-Tree MIT Synthetic Graphics Fixture Metrics

All 4 MIT fixtures in `tests/fixtures/stage3_air/` compile identically (exact same instruction count, VGPRs, SGPRs, and GFX11 register metadata, zero ACO diagnostics) on **both** Mesa `build-dbg` and Release `build`:

| Fixture | Stage | Archetype | insn | exec B | VGPR | SGPR | USER_SGPR | RSRC1 / RSRC2 / RSRC3 / RSRC4 | Key GFX11 Graphics Metadata |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| `gfx_vs_quad_pos_uv.ll` | NGG-VS | Sub-rect quad from `vertex_id` + uniform rect → `pos` + `uv` | 148 | 592 | 32 | 108 | 6 | `082C0003/0000000D/003FFFFF/03800001` | `vs_out_cfg=00000000 pos_fmt=00000004 pa_cl_vs_out=00000000 params=1 attr_ring=1` |
| `gfx_ps_solid_color.ll` | PS | Solid RGBA constant-buffer fill → `mrt0` | 14 | 56 | 16 | 108 | 2 | `002C0001/00000004/007F003F/00020000` | `ps_in_ena=00000002 ps_in_ctrl=00008000 col_fmt=00000004 cb_mask=0000000F interp=0 discard=0` |
| `gfx_ps_textured_quad.ll` | PS | Interpolated UV + Set-0 2D `sample` + opacity tint → `mrt0` | 67 | 268 | 16 | 108 | 4 | `022CC001/00000009/007F003F/00040000` | `ps_in_ena=00000002 ps_in_ctrl=00008001 col_fmt=00000004 cb_mask=0000000F interp=1 tex=1` |
| `gfx_ps_rounded_rect_mask.ll` | PS | Analytic SDF rounded-rect clip + `discard` + premul RGBA → `mrt0` | 60 | 240 | 16 | 108 | 2 | `002CC001/00000004/007F003F/00040000` | `ps_in_ena=00000F02 ps_in_ctrl=00008000 col_fmt=00000004 db_ctrl=00000050 discard=1` |

Compile latency on Release `build` (`lower+aco`): **0.45 ms – 0.92 ms** per shader (parse: ~37–45 ms uncached text parser).

---

## 4. Bounded Real-Corpus Graphics Scan (Aggregated Buckets Only)

Command (read-only, bounded `<= 60s`):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --graphics --allow-textures --limit=1000 --timeout=2 --top=25 --crash-sites
```

| Metric | Mesa `build-dbg` | Mesa `build` (release) |
| --- | ---: | ---: |
| `files_scanned` (of 12,372) | 1,000 | 1,000 |
| `graphics_attempted` (`!air.vertex` + `!air.fragment`) | 113 (36 VS, 77 PS) | 113 (36 VS, 77 PS) |
| `pass_parse` | **28** (4 VS, 24 PS) | **28** (4 VS, 24 PS) |
| `pass_g1_validate` | **28** (4 VS, 24 PS) | **28** (4 VS, 24 PS) |
| `pass_g2_aco_zero_diag` | **28 / 113 (24.8%)** (4 / 36 VS, 24 / 77 PS) | **28 / 113 (24.8%)** (4 / 36 VS, 24 / 77 PS) |
| `crashes` (parse / G1 / ACO) | **0** | **0** |
| `scan_seconds` | 3.1s | 2.4s |

Aggregated fail-closed blocker buckets across the 113 attempted graphics modules (zero proprietary names):
- `UNSUPPORTED:argument` (19 / 16.8%): unmodelled resource argument kinds (e.g. cube/3D/array textures or depth textures in 3D shaders).
- `UNSUPPORTED:multiple` (18 / 15.9%): MRT (`render_target > 0`) fragment shaders (outside G1's single-CB0 contract).
- `UNSUPPORTED:tessellation` (18 / 15.9%): post-tessellation vertex shaders (`air.patch`).
- `PARSE:UNKNOWN_VALUE` (14 / 12.4%): unspecialized external function constants / globals.
- `UNSUPPORTED:vertex` (12 / 10.6%): `air.vertex_input` (`[[stage_in]]`) vertex fetch attributes (deferred to Phase 10 vertex prolog / V# pull lowering).
- `UNSUPPORTED:unsupported` (2 / 1.8%), `PARSE:LIMIT` (1 / 0.9%), `UNSUPPORTED:AIR_INTR:air.pack.unorm.rgb565.v3f16` (1 / 0.9%).

During the initial `build-dbg` scan, 1 real fragment module hit `nir_lower_goto_ifs.c:178 (condition->bit_size == 1)` because an `air.front_facing` `bool` argument was widened to `i8` before a conditional `br i1`. Fixing `AIR_ARG_FRONT_FACING` (returning 1-bit for `bool`) and adding a fail-safe `cond_b1 != 0` guard in `emit_terminator` eliminated the crash (**0 crashes** on both trees) and turned that module into a clean G1/G2 pass (**27 → 28**).

---

## 5. G1 WindowServer Handoff Contract

This Phase 9 compiler extension directly satisfies the G1b compiler requirements in `docs/NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md` §4:

1. **Exact PM4 Register Alignment:**
   - NGG-VS exports `RSRC1_GS..RSRC4_GS`, `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`, `PA_CL_VS_OUT_CNTL`, and `vs_has_attr_ring`, matching `nvmtl_native_render_g05.{h,c}` (`R_00B320` ES PGM + `R_00B228..R_00B204` GS RSRC + `R_031110..R_03111C` SPI Attribute Ring).
   - PS exports `RSRC1_PS..RSRC4_PS`, `SPI_PS_INPUT_ENA/ADDR` (non-zero GFX11 invariant enforced), `SPI_PS_IN_CONTROL` (`PS_W32_EN=1`), `SPI_SHADER_COL_FORMAT` (`FP16_ABGR`), `CB_SHADER_MASK` (`0xF`), `SPI_BARYC_CNTL`, `DB_SHADER_CONTROL` (`KILL_ENABLE` set iff `air.discard_fragment` used), and `SPI_PS_INPUT_CNTL_0..N`.
2. **Next-PR Runtime Wiring (`src/nmplugin/`, after Item 137 merges):**
   - Bump or extend `src/nmplugin/nvmtl_air_nir_abi.h` (ABI v2) with `nullarc_air_nir_gfx_meta` mirroring the fields already validated in `tools/stage3_air_nir_poc/air_nir_abi.h`.
   - Export optional graphics entrypoints or dispatch via `opts->stage` inside `air_nir_dylib.c` once the `NVMTLDriver` G1b loader is ready, keeping Wave32 (`wave_size == 32`) and fail-closed RADV fallback mandatory.

---

## 6. 3D Pipeline & SPIR-V Cache Prewarm / Persistence Audit (`src/nmplugin/` Read-Only Design)

### 6.1 Current Cache Layers Audited (Read-Only in `src/nmplugin/`)

Inspected `src/nmplugin/NVMTLLibraryLoad.m`, `src/nmplugin/nvmtl_vk.c`, `src/nmplugin/nvmtl_cache_rec.h`, and `src/nmplugin/nvmtl_cache_version.h`. Today the 3D shader/pipeline cache stack has four distinct layers:

| Layer | Location / Mechanism | Key & Invalidation | Current Gap / Cold-Start Bottleneck |
| --- | --- | --- | --- |
| **L1: AIR Text Cache** | `NVMTLLibraryLoad.m` (`aircache/`, `NVMTL_CACHE_KIND_AIR_TEXT`, NVC1) | Content SHA-256 + `NVMTL_CACHE_CONTRACT_VERSION` (`"a1"`) | Persists across `NVMTLDriver.bundle` rebuilds (good), but only holds LLVM IR text. |
| **L2: SPIR-V & Lowered Cache** | `NVMTLLibraryLoad.m` (`spvcache/`, `.c3.spv`, `ag1.<hex>.<tag>.nvc1`, `fc1`, `refl1`, `lk1`, `variant1`) | Includes `gXlateTag` = full SHA-256 of `libnvmtl_translate.dylib` + `"-u2"` + app profile tag | **Full cache invalidation on every `libnvmtl_translate.dylib` rebuild**, even when the AIR→SPIR-V ABI did not change! `nvmtl_spvcache_drop_stale()` deletes every previous build's `.c3.spv` and `ag1.*.nvc1`. |
| **L3: `VkPipelineCache` (`vkpipe1`)** | `nvmtl_vk.c:782-899` (`vkpipe1.<sha256>.nvc1`, 32 MiB cap, NVC1 checksummed) | `nvmtl_pipeline_cache_key()` hashes `vendorID`, `deviceID`, `driverVersion`, `pipelineCacheUUID`, `NVMTL_CACHE_CONTRACT_VERSION` | 1) **32 MiB cap** (`NVMTL_CACHE_PIPELINE_MAX_BYTES`) is easily exceeded by CrossOver/DXMT/Blender 3D titles — once `sz > 32 MiB`, `nvmtl_pipe_cache_flush_locked()` **stops flushing entirely**, losing all newly compiled pipelines on exit! 2) Single file per device+driver without per-app partitioning causes multi-process last-writer-wins clobbering (`WindowServer` vs Blender vs CrossOver). 3) Debounce waits for 16 new pipelines + 5 s interval, so short runs or sudden exits drop pipelines. |
| **L4: Mesa RADV Disk Cache** | `nvmtl_vk.c:743-754, 911-923` (`MESA_SHADER_CACHE_VERSION`, `MESA_SHADER_CACHE_DIR`) | Sets `MESA_SHADER_CACHE_VERSION = "nvmtl-<contract>-<profile>-<16-char NVMTLDriver Mach-O UUID>"` | **Binding `MESA_SHADER_CACHE_VERSION` to the `NVMTLDriver.bundle` Mach-O UUID invalidates the entire RADV ACO disk cache on every ObjC/PM4 plugin rebuild**, even when RADV/Mesa and the SPIR-V contract (`a1`) are completely unchanged! Also relies on Mesa's default size cap (`MESA_SHADER_CACHE_MAX_SIZE` unset → 1 GiB) and has no background Fossilize/prewarm path. |

### 6.2 Conflict-Free Persistent 3D Pipeline & SPIR-V Cache Prewarm Design (Follow-Up `src/nmplugin/` PR)

Designed to land cleanly in a follow-up `src/nmplugin/` PR after Item 137 merges, with zero kernel or live-stack risk:

1. **Decouple Cache Invalidation from Unrelated Plugin Rebuilds (Semantic Schema Keys):**
   - **RADV Disk Cache (`nvmtl_vk.c:nvmtl_set_mesa_cache_version`):** Key `MESA_SHADER_CACHE_VERSION` on `NVMTL_CACHE_CONTRACT_VERSION` + RADV ICD `pipelineCacheUUID` (or `libvulkan_radeon.dylib` hash) + active `NVMTL_COMPUTE_WAVE_SIZE` + app profile cache tag — **NOT** the `NVMTLDriver.bundle` Mach-O UUID. Rebuilding `NVMTLDriver` for PM4/WindowServer/logging changes then retains **100% RADV ACO shader cache hits** across upgrades.
   - **SPIR-V Cache (`NVMTLLibraryLoad.m`):** Introduce an explicit translator semantic ABI version symbol (`nvmtl_translate_abi_version()`, falling back to binary SHA-256 only if absent) so benign host-side rebuilds do not trigger `nvmtl_spvcache_drop_stale()` and force 100 s+ cold re-translation.
2. **Per-Process / Per-App Sharded `VkPipelineCache` + Merge-on-Flush:**
   - Shard `vkpipe1` filenames by sanitized app bundle/process key (`vkpipe2.<dev_key>.<app_hash>.nvc1`) so `WindowServer`, Blender, WebGPU/Chrome, and CrossOver/Wine prefixes never clobber each other's serialized `VkPipelineCache`.
   - Raise per-app cap from `32 MiB` to `128 MiB` (configurable via `NVMTL_VK_PIPELINE_CACHE_MAX_MB`, bounded to 256 MiB) and use `vkMergePipelineCaches` on flush when an existing on-disk blob is newer than load time, preventing lost pipelines under multi-process Wine/CrossOver launches.
   - Keep `NVMTL_CACHE_KIND_PIPELINE` NVC1 SHA-256 framing + atomic rename so partial writes remain impossible.
3. **Background Pipeline & SPIR-V Prewarm (Cutting CrossOver / Blender / WebGPU Stutter):**
   - **Phase A — Async Library Pre-Translation (`MTLLibrary` → `spvcache`):** When `newLibraryWithData:` / `newLibraryWithFile:` loads a metallib containing multiple graphics functions (e.g. Blender EEVEE/Workbench, WebGPU WGSL shaders, CrossOver DXMT shaders), enqueue uncached entrypoints onto a bounded low-priority (`QOS_CLASS_UTILITY`, concurrency `<= 2`) background queue gated behind `NVMTL_SPV_PREWARM=1` (opt-in first, never blocking the main thread or exceeding a 50 ms frame budget).
   - **Phase B — Fossilize / Descriptor Replay Prewarm (Opt-In):** Record a compact, checksummed `NVMTL_CACHE_KIND_PIPE_RECIPE (10)` manifest per app containing `(vs_spv_sha256, ps_spv_sha256, color_fmt, blend_mode, depth_stencil_key, vertex_layout_hash)` whenever a graphics pipeline compiles. On next app startup (device init), spawn a throttled background worker (`nice`/QoS utility, max 2 threads) that pre-creates `VkPipeline` objects into `g_vk_pipe_cache` (using `VK_PIPELINE_CREATION_FEEDBACK_BIT` telemetry) before the first 3D frame draws, populating both `g_vk_pipe_cache` and RADV's `MESA_SHADER_CACHE_DIR`.
   - **Phase C — Stage 3 Native Cache Integration:** Once Stage 3 AIR → NIR VS/PS ships in G1b, store compiled GFX11 ISA + `nullarc_air_nir_gfx_meta` directly in `spvcache/` under `NVMTL_CACHE_KIND_GFX_ISA (11)` keyed by `(air_sha256, stage, abi_version, gfx1103_w32)`, completely bypassing SPIR-V and `VkPipelineCache` for native compositor passes (~0.5–0.9 ms cold compile, < 0.05 ms warm cache hit).
4. **Safety & Telemetry Invariants:**
   - Preserve Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST=cswave32`) in every cache key so Wave32 and Wave64 binaries can never cross-contaminate.
   - Keep `NVMTL_DISABLE_VK_PIPELINE_CACHE=1`, `NVMTL_SPVCACHE_OFF=1`, and `NVMTL_SPV_PREWARM=0` kill switches, and enforce total cache disk quota trimming across all NVC1 kinds.

---

## 7. Reproducing (100% Offline)

```sh
# No-Mesa offline contract + RAW privacy audit (wired into `make test`)
nice -n 15 make check-stage3-air-nir-phase9
nice -n 15 make test-stage3-phase9

# Dual Mesa tree integration (run against both build-dbg and release build)
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg   # then $MESA_DIR/build
nice -n 15 make stage3-air-nir-phase9-dry-run
nice -n 15 make stage3-air-nir-phase8-dry-run

# Bounded real-corpus VS/PS scan (read-only)
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --graphics --allow-textures --limit=1000 --timeout=2 --top=25 --crash-sites
```
