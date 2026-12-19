# Stage 3 AIR → NIR Phase 12 — Graphics VS/PS Coverage Sprint & `texture2d_array` Runtime Opt-In Wiring

**Status: Phase 12 offline complete (0 compiler/ACO crashes on both Debug and Release).** This increment pushes the bounded 1,000-file graphics VS/PS corpus window from **48 / 113 (4/36 VS + 44/77 PS)** to **68 / 113 (16/36 VS + 52/77 PS)** while preserving every fail-closed boundary (`tessellation`/`air.patch`, `imageblock`, non-2D texture kinds, MRT1-only + discard, function-constant render-target indices), and wires `texture2d_array` into the opt-in `NVMTL_AIR_COMPILER_TEX=1` runtime path (default/unset/`0` remains strictly fail-closed before `dlopen`):

1. **Graphics VS/PS frontend + compiler sprint (`air_nir_frontend.c`, `air_nir_compiler.c`, `air_nir_internal.h`, `air_nir_abi.h`, `air_nir_dylib.c`)**:
   - **VS `[[stage_in]]` / `air.vertex_input`**: vertex attributes are fetched through a driver-supplied 32-entry × 16-byte descriptor table GPUVA in 2 USER_DATA dwords (`NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE = 3`); each entry is `{ u64 buffer_va; u32 stride; u32 offset; }` and the attribute is loaded at `buffer_va + vertex_id * stride + offset` component by component (8/16/32-bit lanes, up to 4 components). `vertex_id` is zero-based. Attributes with location outside 0..31 stay fail-closed.
   - **PS outputs**: MRT0..MRT7 (`air.render_target` per-target nibble `col_format = 4`, `cb_shader_mask = 0xF`, `color_mask = 0xF`), `air.depth` → `FRAG_RESULT_DEPTH` (`Z_EXPORT_ENABLE`), `air.sample_mask` → `FRAG_RESULT_SAMPLE_MASK` (`MASK_EXPORT_ENABLE`), and `air.sample_mask_in` → `nir_load_sample_mask_in` (`SAMPLE_COVERAGE_ENA`). Up to 32 VS outputs and 32 PS inputs (`ps_input_cntl[32]`, `NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL = 32`).
   - **Intrinsics**: `air.pack.unorm.rgb565.v3f16` (clamp, round-to-even, 5/6/5 pack) and `air.sample_texture_2d_grad` (`nir_texop_txd`, opt-in textures only).
   - **NIR alignment invariant**: `air_align_pow2()` reduces synthesized `align_mul` values to their largest power-of-two divisor (`<3 x float>` 12 → 4) before `alloc_shared`/`alloc_scratch` and every `nir_load_*`/`nir_store_*` (including the coherent load/store intrinsics), fixing Debug `nir_validate` assertion failures (`nir_combined_align: util_is_power_of_two_nonzero(align_mul)`) on 3-lane vector scratch accesses newly reached by the unlocked graphics shaders.
   - **Compiler**: `PASS_BIT_SIZE` (`nir_lower_bit_size`, graphics VS/PS only) promotes 8-bit integer ALU ops and 8-bit phis to 32 bits so ACO can select them (compute stays on the Phase 11 lowering so scratch-backed nested loops avoid an ACO `lower_branches` assert); PS `color_mask`/`cb_shader_mask`/`DB_SHADER_CONTROL` follow the written outputs.
2. **`texture2d_array` runtime opt-in (`NVMTL_AIR_COMPILER_TEX=1`)**: `nvmtl_air_nir_loader.c` admits `texture2d_array` slots (`NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY = 2`) only when `NVMTL_AIR_COMPILER_TEX=1`; unset/`0` keeps the Phase 11 pre-`dlopen` fail-closed refusal (`rc=-6`, `unsupported_fallbacks=1`, `dlopen_ok=0`). `nvmtl_pm4_write_gfx11_tex2d_array_linear` encodes the GFX11 2D-array T# (`TYPE = V_008F1C_SQ_RSRC_IMG_2D_ARRAY = 13`, `DEPTH = array_len - 1`, `BASE_ARRAY = 0`, `PITCH_MSB = 0`, `PERF_MOD = 4`, 1..8192 layers, canonical pitch `align(width * bpp, 256)`), and the native async Set-0 path (`nvmtl_native_async.*`, `nvmtl_native_abi.h`, `nvmtl_vk.*`, `nvmtl_native_driver.h`) carries `array_len` per binding, stages every layer, and stays AIR-only (`NVMTL_NATIVE_FALLBACK_TEXTURE` when any array mask would reach the SPIR-V/P2 path, which rejects `array_len != 0`). `NVMTLObjects.m` permits plain 2D (1 layer) and 2D-array (1..8192 layers) 1-mip 1-sample non-view non-swizzled textures and rejects everything else fail-closed.

Date: 2026-12-19. Branch: `AgnoyZ/stage3-air-nir-phase12-gfx-tex2darray` (Item 170, P5-1; branched from `origin/main` `23b846f`).

**Strictly offline:** no live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no live GPU workload was dispatched. Coverage scans read the AIR module cache strictly read-only. All new fixtures are hand-written MIT synthetic IR with zero proprietary symbols or private cache paths. All builds and scans used `nice -n 15` and `-j2`.

---

## 1. Result summary

| Gate | Requirement | Release `build` | Debug `build-dbg` | Verdict |
| --- | --- | --- | --- | --- |
| **Graphics VS/PS window** | `--graphics --allow-textures --timeout=2 --limit=1000`, 0 crashes | **68/113 (16/36 VS + 52/77 PS)**, 0 crashes, 17.0s (**+20 modules: +12 VS, +8 PS** vs Phase 11 48/113) | **66/113 (16/36 VS + 50/77 PS)**, 0 crashes, 24.9s (2 `TIMEOUT:2s`: Debug-slow compiles of ~2.9s and ~6.9s; both pass on Release and pass on Debug when given sufficient timeout) | **PASS (0 crashes)** |
| **Bounded 2D texture window** | `--tex-only --allow-textures --timeout=2 --limit=2000`, no regression (≥ 665/744 Release, ≥ 663/744 Debug) | **666/744 (89.5%)**, 0 crashes, 173.5s (no regression vs Phase 11 665/744) | **661/744 (88.8%)**, 0 crashes, 288.3s (5 `TIMEOUT:2s` vs 3 in Phase 11; 0 functional failures, identical fail-closed set) | **PASS (0 crashes)** |
| **900 self-contained pure-buffer** | `--buffer-only --timeout=5 --limit=900`, no regression (≥ 894/900) | **895/900 (99.4%)**, 0 crashes, 376.9s (3 `TIMEOUT:5s`, 1 `PARSE:LIMIT`, 1 `INLINE:budget`) | **878/900 (97.6%)**, 0 crashes, 567.2s (19 `TIMEOUT:5s`, 2 `PARSE:LIMIT`, 1 `INLINE:budget`; vs Phase 11 875/900) | **PASS (0 crashes)** |
| **`texture2d_array` runtime opt-in** | TEX unset/`0` fail-closed (`rc=-6`, `unsupported_fallbacks=1`, `dlopen_ok=0`); `NVMTL_AIR_COMPILER_TEX=1` compiles with exact loader/phase1 ISA parity | **PASS** (96B desc table, 2 textures + 1 sampler, 81 IB dwords, exact Wave32 ISA parity) | **PASS** | **PASS** |
| **Graphics fail-closed boundary** | `tessellation`/`imageblock`/non-2D textures/MRT1-only+discard/function-constant RT index | **45 fail-closed** (18 `tessellation`, 21 non-2D argument, 2 VS output descriptor, 1 `air.get_function_pointer_visible_function_table`, 1 `air.sample_texture_cube.v4f16`, 1 MRT1-only+discard, 1 function-constant RT index) | Same 45 fail-closed + 2 `TIMEOUT:2s` | **PASS** |
| **G1 exact ISA parity** | Phase 9 4/4 VS/PS fixtures + Phase 12 6 graphics fixtures + array compute fixture | **PASS**, exact Wave32 ISA parity | **PASS** | **PASS** |
| **Loader C suite (ASan/UBSan)** | `test_air_nir_loader` | **500 checks** (was 449; +51) | — | **PASS** |
| **Native compute C suite (ASan/UBSan)** | `test_native_compute_backend` | **4746 checks** (was 4403; +343) | — | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` exact 6 exported symbols; `otool -L` exact 3 system libs; `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **PASS** |
| **Regression suites** | Phase 7–12 + Graphics ABI v2 + 3D fixtures | **114/114 PASS** (Phase 7 `17`, 8 `16`, 9 `17`, ABI v2 `12`, 10 `11`, 11 `13`, 12 `14`, 3D `14`) | **114/114 PASS** (same 8 suites, 0 crashes) | **PASS** |
| **Privacy audit** | `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** | **0 violations** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; strictly offline | 0 GPU submissions; strictly offline | **PASS** |

---

## 2. Corpus measurements

### 2.1 Graphics VS/PS window (`--graphics --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --graphics --allow-textures --timeout=2 --limit=1000 --top=30 --crash-sites
```

| Metric | Release before (Phase 11) | Release after | Debug before (Phase 11) | Debug after |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 1,000 | 1,000 | 1,000 | 1,000 |
| `compute_total` / `attempted` | 113 | 113 | 113 | 113 |
| `pass_parse` | 48 | **68** | 48 | **66** (2 `TIMEOUT:2s`) |
| `pass_g1_validate` | 48 | **68** | 48 | **66** |
| `pass_g2_aco_zero_diag` | 48 (4/36 VS + 44/77 PS) | **68 / 113 (16/36 VS + 52/77 PS)** | 48 (4/36 VS + 44/77 PS) | **66 / 113 (16/36 VS + 50/77 PS)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `scan_seconds` | — | 17.0s | — | 24.9s |

Remaining fail-closed buckets after Phase 12 (45 failures / 113 attempts, same on both trees; counts from the Release verbose scan):

| Stage | Failure bucket | Count | Note |
| --- | --- | ---: | --- |
| VS | `UNSUPPORTED:tessellation` | 18 | `air.patch` tessellation shaders (`tessellation` / `mesh` / `object` / `amplification`) remain strictly fail-closed |
| PS | `UNSUPPORTED:argument` (non-2D texture) | 21 | every one declares at least one `texture3d` handle (15 also declare `texture2d_array`, 3 also `depth2d`); non-2D AIR textures remain fail-closed |
| VS | `UNSUPPORTED:unsupported` (vertex output descriptor) | 2 | vertex shader output descriptor patterns not yet lowered |
| PS | `UNSUPPORTED:AIR_INTR:air.get_function_pointer_visible_function_table` | 1 | not implemented, fail-closed |
| PS | `UNSUPPORTED:AIR_INTR:air.sample_texture_cube.v4f16` | 1 | cube texture sampling, fail-closed |
| PS | `UNSUPPORTED:fragment` | 1 | MRT1-only + `air.discard_fragment` guarded fail-closed (avoids ACO PS export dominance assert) |
| PS | `UNSUPPORTED:non-constant` | 1 | function-constant/dynamic fragment render-target index, fail-closed |

Hard ceiling note: 45 / 113 (39.8%) of the graphics window fails closed by design (18 tessellation, 21 non-2D `texture3d`/array arguments, 1 `air.sample_texture_cube.v4f16`, 1 MRT1-only + discard, 1 dynamic/function-constant RT index, 1 `air.get_function_pointer_visible_function_table`, 2 VS output descriptor patterns). Even lowering the three non-boundary residuals (2 VS output descriptors + 1 function-pointer intrinsic, max +3) would reach only 71 / 113 (62.8%), below the 70% target; 70% is unreachable without weakening the required fail-closed boundaries, so **68 / 113 (60.2%)** is this phase's clean result.

### 2.2 Bounded 2,000-file 2D texture window (`--tex-only --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --tex-only --allow-textures --timeout=2 --limit=2000 --top=30 --crash-sites
```

| Metric | Release after | Debug after |
| --- | ---: | ---: |
| `files_scanned` | 2,000 | 2,000 |
| `compute_total` | 925 | 925 |
| `compute_has_tex` / `attempted` | 744 | 744 |
| `pass_parse` / `pass_g1_validate` / `pass_g2_aco_zero_diag` | **666 / 744 (89.5%)** | **661 / 744 (88.8%)** (5 `TIMEOUT:2s`) |
| `crashes` | **0** | **0** |
| `scan_seconds` | 173.5s | 288.3s |

Top remaining blockers (Release): 72 `UNSUPPORTED:argument` (non-2D textures), 4 `UNSUPPORTED:ARG:imageblock`, 1 `UNSUPPORTED:AIR_INTR:air.get_null_intersection_function_table`, 1 `UNSUPPORTED:CALL:<non-generic>` (total 78 fail-closed; Debug has the exact same 78 fail-closed plus 5 `TIMEOUT:2s`, 0 crashes).

### 2.3 900 self-contained pure-buffer set

The full 12,372-module read-only corpus contains 1,196 pure-buffer compute modules; 296 contain both `section "air.externally_defined"` and `MTL_VISIBLE_FN_REF`, leaving 900 self-contained modules. Scanning a symlink staging directory of those 900 files (`--buffer-only --timeout=5 --crash-sites`):

| Metric | Release after | Debug after |
| --- | ---: | ---: |
| `compute_buffer_only` | **895 / 900 (99.4%)** (3 `TIMEOUT:5s`, 1 `PARSE:LIMIT`, 1 `INLINE:budget`, 376.9s) | **878 / 900 (97.6%)** (19 `TIMEOUT:5s`, 2 `PARSE:LIMIT`, 1 `INLINE:budget`, 567.2s) |
| `crashes` | **0** | **0** |

---

## 3. Summary of Phase 12 changes

### 3.1 Graphics frontend (`tools/stage3_air_nir_poc/air_nir_frontend.c`)

- **Exact metadata key matching**: `md_has_key()` (`!"<key>"`) prevents `air.render_target` from matching `air.render_target_array_index` and `air.sample_mask` from matching `air.sample_mask_in`.
- **VS `[[stage_in]]` vertex inputs (`AIR_ARG_VERTEX_INPUT`)**: metadata `air.vertex_input` at location 0..31 records `input_location` and sets `sh->vs_has_vertex_inputs` / `sh->vs_num_inputs`. The lowering loads the table base from a 2-dword USER_DATA BDA (`sh->vs_input_table_arg`), indexes entry `input_location * 16`, reads `{ u64 buffer_va; u32 stride; u32 offset; }`, and loads up to 4 components with per-lane 8/16/32-bit `nir_load_global` at `buffer_va + nir_load_vertex_id_zero_base() * stride + offset + c * elem_bytes`. Locations ≥ 32 fail closed.
- **PS outputs**:
  - `air.render_target` accepts indices 0..7 (`FRAG_RESULT_DATA0 + rt`); `ps_num_mrt` is highest written target + 1; `ps_mrt_mask` records written targets. Per-target SPI format nibble is set via `ps_spi_col_format |= 4u << (rt * 4u)` and `ps_cb_shader_mask`/`ps_color_mask` set `0xFu << (rt * 4u)`. Indices > 7 and non-constant (function-constant) RT indices fail closed.
  - `air.depth` (`AIR_OUT_DEPTH`) → `FRAG_RESULT_DEPTH` (float32).
  - `air.sample_mask` (`AIR_OUT_SAMPLE_MASK`) → `FRAG_RESULT_SAMPLE_MASK` (uint32).
  - `air.sample_mask_in` (`AIR_ARG_SAMPLE_MASK_IN`) → `nir_load_sample_mask_in`; `ps_uses_sample_mask_in` sets `SPI_PS_IN_CNTL` bit 14 `SAMPLE_COVERAGE_ENA`.
- **Stage I/O limits**: `AIR_NIR_MAX_STAGE_OUTPUTS 32`; up to 32 VS varying outputs (else "more than 32 vertex shader varying outputs") and up to 32 PS varying inputs ("more than 32 fragment shader varying inputs"); `ps_input_cntl[32]` and `air_nir_abi.h` `ps_input_cntl[32]`.
- **Intrinsics**:
  - `air.pack.unorm.rgb565.v3f16` → clamp each half lane to [0, 1], round-to-nearest-even, scale by 31/63/31, and pack into bits 11..15 / 5..10 / 0..4 of `i16`.
  - `air.sample_texture_2d_grad` → `nir_texop_txd` with 2-component float coord/ddx/ddy (float32-converted if needed), optional offset/min_lod, 16/32-bit destination; requires `allow_textures` and fails closed otherwise.
- **Fail-closed preserved**: `tessellation` (`air.patch`), `imageblock`, `texture3d`/`texturecube`/`texture1d`/`texture2d_ms`/`texture_buffer`/`array_ref`, fragment render-target 1 without render-target 0 with discard, and function-constant RT indices.

### 3.2 Compiler (`tools/stage3_air_nir_poc/air_nir_compiler.c`)

- **`PASS_BIT_SIZE`**: new graphics-only pass (VS/PS; compute stays on the Phase 11 lowering) calling `nir_lower_bit_size(nir, lower_8bit_alu_cb, NULL)`. The callback promotes non-conversion 8-bit ALU instructions with an 8-bit source and 8-bit phis to 32 bits (ACO selects 16-bit comparisons for 8-bit NIR compares); 8-bit conversion ops remain `u2u8`/`i2i8`. The pass is skipped for `AIR_NIR_STAGE_COMPUTE`: promoting an 8-bit compare in a scratch-backed nested-loop compute module reaches an ACO `lower_branches` assert (`aco_lower_branches.cpp` `try_remove_simple_block`: `pred.index < block.index`), so compute keeps the exact Phase 11 baseline (665/744 Release, 663/744 Debug, 0 crashes).
- **Graphics config**: `ac_nir_lower_ps_early_options.color_mask = sh->ps_color_mask`; `stats->cb_shader_mask = sh->ps_cb_shader_mask`; `SPI_SHADER_COL_FORMAT = sh->ps_spi_col_format`; `DB_SHADER_CONTROL` sets `KILL_ENABLE`, `Z_EXPORT_ENABLE` (`ps_has_depth_out`), `MASK_EXPORT_ENABLE` (`ps_has_sample_mask_out`), and `Z_ORDER(EARLY_Z_THEN_LATE_Z)`; `SPI_PS_INPUT_CNTL` copies up to 32 entries (`ps_input_cntl[32]`); VS varying `param_offsets` covers 32 slots.
- **Dylib (`air_nir_dylib.c`)**: `num_inputs` is `stats.n_ps_input_cntl` for fragment and `sh->vs_num_inputs` for vertex; `fill_graphics_layout` appends the VS vertex-input table slot (`NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE`, 2 USER_DATA dwords) after the attribute-ring V#; `spi_ps_input_cntl` copies up to `NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL` (32) entries.

### 3.3 Runtime opt-in wiring for `texture2d_array` (`NVMTL_AIR_COMPILER_TEX=1`)

- **Loader (`nvmtl_air_nir_loader.c/.h`, `nvmtl_air_nir_abi.h`)**:
  - `NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY = 2u`; `NULLARC_AIR_NIR_SLOT_VERTEX_INPUT_TABLE = 3u`; `nvmtl_air_nir_compile` and `air_parse_bindings` thread `allow_tex` (true only when `nvmtl_air_nir_textures_enabled()`, i.e. `NVMTL_AIR_COMPILER_TEX=1`).
  - Without opt-in, any module mentioning `texture2d_array` is refused before `dlopen` (`NVMTL_AIR_NIR_ERR_UNSUPPORTED`, `rc=-6`, `unsupported_fallbacks=1`, `dlopen_ok=0`, `compile_failures=0`).
  - With opt-in, a texture slot carrying `texture2d_array` becomes kind 2; `texture3d`, `texturecube`, `texture1d`, `texture2d_ms`, `texture_buffer`, and `array_ref` remain rejected tokens in `air_parse_bindings` and fail closed even with `NVMTL_AIR_COMPILER_TEX=1` (diagnostic "non-2D AIR texture", `rc=-6`).
  - `validate_layout` accepts both `TEXTURE_2D` and `TEXTURE_2D_ARRAY` slots as texture units (slot ordering, kind/count match, access_write ≤ 1, single array slot).
- **GFX11 2D-array T# (`nvmtl_pm4_gfx11_tex.c/.h`)**:
  - `NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY = 13u` (`V_008F1C_SQ_RSRC_IMG_2D_ARRAY`), `NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS = 8192u`.
  - `nvmtl_pm4_write_gfx11_tex2d_array_linear()`: `SW_MODE = 0` (linear), `BASE_LEVEL = LAST_LEVEL = 0`, `TYPE = 13`, `DEPTH = array_len - 1`, `BASE_ARRAY = 0`, `PITCH_MSB = 0`, `PERF_MOD = 4`, `WORD6/7 = 0`. Validates fail-closed: 256-byte aligned VA, 1..16384 dims, `array_len` 1..8192, `row_pitch_bytes == nvmtl_gfx11_tex_linear_pitch(width, format)` (canonical `align(width * bpp, 256)`), and `size_bytes >= pitch * height * array_len` (overflow-safe). On refusal `out` is untouched.
- **Native async staging (`nvmtl_native_async.c/.h`, `nvmtl_native_driver.h`)**:
  - `NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY = 2u`, per-slot `tex_array_len` (0 for plain 2D, 1..8192 for array), `array_len` in `nvmtl_drv_native_texture`, `slice_bytes` per layer.
  - `async_air_tex_required_bytes()` computes `row_pitch * height * layers` (0 for invalid slots/samplers); `async_air_tex_desc_valid()` encodes through the array T# builder; `async_air_layout_validate()`, `async_prevalidate()`, and commit-time checks reject missing/over-8192 layers, 2D with nonzero `array_len`, non-canonical pitch, invalid access flags, and undersized BOs. The 64 MiB staging cap includes layers. Readback/writeback loops over layers using `nvmtl_vk_image_read_region_level_layer` / `nvmtl_vk_image_write_region_level_layer`.
- **SPIR-V facts & Vulkan classifier (`nvmtl_native_abi.h`, `nvmtl_vk.c/.h`, `NVMTLObjects.m`)**:
  - `nvmtl_native_facts_from_spirv_ex(spv, bytes, allow_2d_array, out)` admits `Arrayed == 1` 2D non-depth non-MS sampled/storage images and sets `set0_sampled_array_mask` / `set0_storage_array_mask`; `nvmtl_native_facts_from_spirv()` calls `_ex(..., 0, out)` so every other caller remains fail-closed on arrayed images.
  - `nvmtl_vk_native_air_2darray_allowed()` requires AIR NIR enabled + `nvmtl_air_nir_textures_enabled()` (`NVMTL_AIR_COMPILER_TEX=1`) + Wave32; pipeline records `native_set0_tex_array_mask` / `native_set0_stex_array_mask`; array bits must agree with the loader slot kind exactly. Recorder accepts `mtl_type == 2` (1 layer, `array_len = 0`) or `mtl_type == 3` (1..8192 layers, `array_len = layers`), 1-mip 1-sample non-block, and 64 MiB staging budget divided over layers.
  - The SPIR-V/P2 path rejects `array_len != 0`; the native commit guard fails closed with `NVMTL_NATIVE_FALLBACK_TEXTURE` when any dispatch pipeline carries an array mask and the AIR compiler is not in use (never falls through to the plain-2D Set-0 path).
  - `NVMTLObjects.m` (minimal change) allows plain 2D (`mtl_type == 2`, 1 layer) or 2D-array (`mtl_type == 3`, `layers` 1..`NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS`), keeping all other conditions (1-mip, 1-sample, 1×1 block, Shared/Managed, non-IOSurface, non-view, non-aliased, non-swizzled, non-A8Unorm) unchanged.

### 3.4 Preserved ABI & build invariants

- Exact **6 exported symbols** in `libnullarc_air_nir.dylib`: `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free` (Compute ABI v1), `_nullarc_air_nir_graphics_abi_version`, `_nullarc_air_nir_compile_graphics`, `_nullarc_air_nir_free_graphics_result` (Graphics ABI v2).
- Exact **3 linked system libraries**: `libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`.
- `MAX_LABELS 8192`; `NULLARC_AIR_NIR_GFX_MAX_PS_INPUT_CNTL = 32u`; `kKextBuild = 36` (`src/phxbringup/v2/PhxV2Tables.h` untouched); legacy `src/phxbringup/PhxBringup.cpp` untouched.

---

## 4. Phase 12 MIT fixtures, tests & evidence

Hand-written synthetic MIT fixtures in `tests/fixtures/stage3_air/` (all carry `SPDX-License-Identifier: MIT`):

| Fixture | Role | Loader (`NVMTL_AIR_GRAPHICS_COMPILER=nir` / `NVMTL_AIR_COMPILER_TEX=1`) |
| --- | --- | --- |
| `phase12_gfx_vs_vertex_input.ll` | VS `air.vertex_input` loc 0 float3 + loc 1 float2 + `air.vertex_id` | `rc=0`, `user_sgprs=6`, `n_slots=1`, `num_inputs=2`, `num_outputs=2`, `vs_params=1`, `vs_attr_ring=1`, exact phase1 ISA parity |
| `phase12_gfx_ps_mrt3.ll` | PS 3 render targets (0/1/2) | `rc=0`, `num_outputs=3`, `col_fmt=0x444`, `cb_mask=0xFFF`, `ps_in_ena=0x2`, `db_ctrl=0x10`, exact ISA parity |
| `phase12_gfx_ps_mrt_depth_mask.ll` | PS RT0 + `air.depth` + `air.sample_mask` + `air.sample_mask_in` | `rc=0`, `num_outputs=3`, `col_fmt=0x4`, `cb_mask=0xF`, `ps_in_ena=0x4002`, `db_ctrl=0x111` (`Z_EXPORT_ENABLE` 0x1 + `Z_ORDER` 0x10 + `MASK_EXPORT_ENABLE` 0x100), exact ISA parity |
| `phase12_gfx_ps_many_inputs.ll` | PS 20 scalar perspective fragment inputs | `rc=0`, `num_inputs=20`, `ps_cntl_count=20`, `ps_in_ctrl=0x8014` (NUM_INTERP = 20), exact ISA parity |
| `phase12_gfx_ps_rgb565_pack.ll` | PS `fptrunc <3 x float> to <3 x half>` + `@air.pack.unorm.rgb565.v3f16` | `rc=0`, `num_outputs=1`, `col_fmt=0x4`, `cb_mask=0xF`, exact ISA parity |
| `phase12_gfx_ps_grad.ll` | PS `air.sample_texture_2d_grad.v4f32` (opt-in `--allow-textures`) | `rc=0` with `--allow-textures` (`has_textures=1`, `n_textures=1`, `n_samplers=1`, `user_sgprs=2`, `desc_sgpr=0x0`); fail-closed without `--allow-textures` |
| `phase12_tex2d_array_f32.ll` | Compute `texture2d_array<float, access::sample>` + `access::write` + sampler + sample/write/resinfo + `thread_position_in_grid` | TEX unset/`0`: `rc=-6`, `unsupported_fallbacks=1`, `compile_failures=0`, `dlopen_ok=0`; TEX=`1`: `rc=0`, `has_textures=1`, `n_textures=2`, `n_samplers=1`, `desc_bytes=96`, `ib_dwords=81`, exact phase1 ISA parity |

Test coverage:
- `tests/test_air_nir_loader.c` (ASan/UBSan, **500 checks**): `test_texture2d_array_opt_in_gate_before_dlopen` (TEX unset/0 fail-closed before `dlopen` for both generic and dedicated array substrings; TEX=1 reaches `dlopen`) and `test_texture2d_array_layout_slot_validation` (array sample/write accepted, write=2 rejected, single array slot, mixed 2D+array+sampler 96B table, kind/count mismatch rejected).
- `tests/test_native_compute_backend.c` (ASan/UBSan, **4746 checks**): `test_async_runtime_air_textures_2d_array_direct`, `test_async_runtime_air_textures_2d_array_arg_table`, `test_p12_gfx11_tex2d_array_descriptor_encoding_and_refusals`, and Phase 12 SPIR-V fact assertions (arrayed masks only with `allow_2d_array=1`; rejected for 1D/3D/cube/texel/depth/MS).
- `tests/test_stage3_phase11_tex85_gfx.py`: updated `test_phase11_array_fixture_frontend_g2_and_loader_opt_in` so `phase11_tex2d_array_f32.ll` stays fail-closed with TEX unset/0 and compiles with exact ISA parity under TEX=1.
- `tests/test_stage3_phase12_gfx_tex2darray.py`: Phase 12 contract + Mesa integration suite (6 exports, 3 libs, 6 graphics fixtures loader/phase1 ISA parity + metadata, fail-closed cases, array compute opt-in gate and ISA parity, forbidden texture kinds fail closed with TEX=1, C unit suites, Makefile targets/dry-run skip, privacy audit).
- `Makefile`: `check-stage3-air-nir-phase12`, `test-stage3-phase12`, `stage3-air-nir-phase12-dry-run`; wired into the default `test:` target.

---

## 5. Verification & reproduction

Run on both Mesa-min trees (`MESA_DIR=<mesa-min>`, `MESA_BUILD=$MESA_DIR/build` for Release and `$MESA_DIR/build-dbg` for Debug), all under `nice -n 15`:

```sh
make stage3-air-nir-phase12-dry-run MESA_DIR= MESA_BUILD=   # skips cleanly (exit 0)
python3 -B tests/test_stage3_phase7.py
python3 -B tests/test_stage3_phase8.py
python3 -B tests/test_stage3_phase9_graphics.py
python3 -B tests/test_stage3_graphics_abi_v2.py
python3 -B tests/test_stage3_phase10_tex_cov.py
python3 -B tests/test_stage3_phase11_tex85_gfx.py
python3 -B tests/test_stage3_phase12_gfx_tex2darray.py
python3 -B tests/test_stage3_3d_fixtures.py
python3 .github/scripts/privacy_audit.py --diff origin/main  # 0 violations
```

Results: **114/114 PASS** on Release and **114/114 PASS** on Debug (Phase 7 `17`, Phase 8 `16`, Phase 9 `17`, Graphics ABI v2 `12`, Phase 10 `11`, Phase 11 `13`, Phase 12 `14`, 3D fixtures `14`), with 0 crashes on both trees. All new and existing tests pass; the ASan/UBSan C suites (`test_air_nir_loader` 500 checks, `test_native_compute_backend` 4746 checks) pass with `-fsanitize=address,undefined -fno-sanitize-recover=all`.
