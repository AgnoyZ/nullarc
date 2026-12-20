# Stage 3 AIR → NIR Phase 13 — `texture3d` & `texturecube` Frontend Lowering, Residual Graphics/Pure-Buffer Hardening & Dual-Tree 0-Crash Verification

**Status: Phase 13 offline complete (0 compiler/ACO crashes on both Release and Debug).** This increment lowers `texture3d` and `texturecube` (plus `depth2d` shadow-compare sampling, `array_ref<texture2d[_array]<...>>` offline coverage, and residual math/parser/switch/pointer-select edge cases) in the AIR→NIR→ACO frontend and compiler while keeping the runtime loader strictly **fail-closed** before `dlopen` for `texture3d`, `texturecube`, and `array_ref<texture...>` descriptors:

1. **Frontend `texture3d`, `texturecube`, `depth2d` compare & residual intrinsics (`tools/stage3_air_nir_poc/air_nir_frontend.c`, `air_nir_internal.h`, `air_nir_dylib.c`)**:
   - **`texture3d` (`GLSL_SAMPLER_DIM_3D`)**: models `texture3d<...>` argument metadata and lowers `air.read_texture_3d`, `air.write_texture_3d`, `air.sample_texture_3d` (explicit/implicit LOD, optional texel offset, min-LOD), `air.sample_texture_3d_grad` (`nir_texop_txd`), `air.get_width/height/depth/num_mip_levels_texture_3d` (GFX11 T# `DEPTH_GFX10` field with 2D-type pitch guard), `air.get_null_texture_3d`, and `air.is_null_texture_3d`.
   - **`texturecube` (`GLSL_SAMPLER_DIM_CUBE`)**: models `texturecube<...>` argument metadata and lowers `air.read_texture_cube` / `air.write_texture_cube` (`(x, y, face, 0)`), `air.sample_texture_cube`, `air.sample_texture_cube_grad` (`nir_texop_txd`), `air.gather_texture_cube` (`nir_texop_tg4`), `air.get_width/height/num_mip_levels_texture_cube` (square cube height field), `air.get_null_texture_cube`, and `air.is_null_texture_cube`, setting `sh->has_cube = true`.
   - **`depth2d` shadow compare & 2D-array resinfo**: lowers `air.sample_compare_depth_2d` (`is_shadow = true`, comparator source, optional offset/LOD/min-LOD) and `air.get_array_size_texture_2d_array` (`last_array - base_array + 1` from GFX11 T# dword 4 with `TYPE == 2D` clamp).
   - **`array_ref<texture2d[_array]<...>>` offline coverage**: models `AIR_ARG_TEXTURE_ARRAY_REF` as a 64-bit buffer BDA argument slot in the frontend/dylib for offline coverage while keeping non-2D `array_ref` variants fail-closed and blocking all `array_ref<texture...>` modules at runtime before `dlopen`.
   - **Residual frontend/parser/Debug-assert fixes**: adds `air.pack.unorm.rgb10a2` / `air.unpack.unorm.rgb10a2`, `air.fast_sincos` / `air.sincos`, `air.reverse_bits`, and `llvm.bswap`; widens `AIR_LABEL_MAX` to 512 (keeping `MAX_LABELS 8192` intact) and `switch` case arrays to 256 (`cases[256]`, `test_block[256]`); normalises mixed-width pointer `select` arms (e.g. a 32-bit internal global offset merged with a 64-bit addrspace(2) BDA parameter) before `nir_bcsel` so Mesa Debug `nir_builder.c:98` (`src_bit_size == bit_size`) never asserts.
2. **Compiler cube coordinate lowering & compute 8-bit ALU hardening (`tools/stage3_air_nir_poc/air_nir_compiler.c`)**:
   - Runs `ac_nir_lower_tex_coords(nir, &tc_opts)` (`.gfx_level = GFX11`) in `PASS_GLOBAL` gated on `sh->has_cube`, projecting 3D cube direction vectors via `nir_cube_amd` while keeping 2D/2D-array shaders unchanged.
   - Adds narrow compute-only `lower_8bit_noncompare_cb` in `PASS_BIT_SIZE` and before `nir_lower_pack` in `PASS_PACK`, lowering ACO-unselectable 8-bit non-comparison ALU ops (`umax`/`umin`/`imax`/`imin`, shifts, bit-counts, carry/saturating math) while leaving 8-bit compares and phis untouched (avoiding the ACO `lower_branches` crash on scratch-backed compute loops).
3. **Runtime fail-closed guards (`src/nmplugin/nvmtl_air_nir_loader.c`)**:
   - Adds pre-`dlopen` `air_ll_mentions_3d_or_cube_texture()` (`texture3d`, `texturecube`) and `air_ll_mentions_array_ref_texture()` (`array_ref<texture`) guards in both `nvmtl_air_nir_compile()` and `nvmtl_air_nir_compile_graphics()`.
   - Even with `NVMTL_AIR_COMPILER_TEX=1`, runtime compilation refuses `texture3d`, `texturecube`, and `array_ref<texture...>` fail-closed (`rc = -6`, `NVMTL_AIR_NIR_ERR_UNSUPPORTED`, `dlopen_ok = 0`, `unsupported_fallbacks = 1`, `compile_failures = 0`). Buffer-only `array_ref<void>` modules are not over-blocked. Only plain 2D and opt-in `texture2d_array` remain runtime-admitted.

Date: 2026-12-20. Branch: `AgnoyZ/stage3-air-nir-phase13-tex3d-cube` (Item 178, P6-1; branched from `origin/main` `1aa491df`).

**Strictly offline:** no live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no live GPU workload was dispatched. Coverage scans read the AIR module cache strictly read-only. All committed fixtures are freshly authored hand-written synthetic MIT IR with zero proprietary symbols or private paths. All builds, scans, and tests used `nice -n 15` and `-j2`.

---

## 1. Result summary

| Gate | Requirement | Release `build` | Debug `build-dbg` | Verdict |
| --- | --- | --- | --- | --- |
| **Graphics VS/PS window** | `--graphics --allow-textures --timeout=2 --limit=1000`, target ≥ 85/113 (75%+), 0 crashes | **88/113 (77.9%: 16/36 VS + 72/77 PS)**, 0 crashes, 10.7s (**+20 PS modules** vs Phase 12 68/113) | **85/113 (75.2%: 16/36 VS + 69/77 PS)**, 0 crashes, 21.0s (5 `TIMEOUT:2s`, 0 functional/assert crashes) | **PASS (0 crashes)** |
| **Bounded texture window** | `--tex-only --allow-textures --timeout=2 --limit=2000`, target ≥ 680/744 (91%+), 0 crashes | **699/744 (94.0%)**, 0 crashes, 75.5s (**+33 modules** vs Phase 12 666/744) | **696/744 (93.5%)**, 0 crashes, 152.5s (**+35 modules** vs Phase 12 661/744; 21 `TIMEOUT:2s`) | **PASS (0 crashes)** |
| **900 self-contained pure-buffer** | `--buffer-only --timeout=5`, target ≥ 895/900 Release, 0 crashes | **895/900 (99.4%)**, 0 crashes, 116.0s (4 `TIMEOUT:5s`, 1 `INLINE:budget`) | **874/900 (97.1%)**, 0 crashes, 374.9s (23 `TIMEOUT:5s`, 2 `PARSE:LIMIT`, 1 `INLINE:budget`) | **PASS (0 crashes)** |
| **Runtime fail-closed guards** | `texture3d`, `texturecube`, `array_ref<texture...>` refused before `dlopen` (compute & graphics) even with `NVMTL_AIR_COMPILER_TEX=1` | **PASS** (`rc=-6`, `dlopen_ok=0`, `unsupported_fallbacks=1`, `compile_failures=0`) | **PASS** | **PASS** |
| **Frontend fail-closed boundary** | `tessellation`, `imageblock`, `texture1d`, `texturecube_array`, `depthcube`, `texture2d_ms`, `texture_buffer`, MRT1-only+discard, dynamic RT index | **23 fail-closed + 2 `TIMEOUT:2s`** in graphics window (18 `tessellation`, 2 VS output descriptor, 1 visible-function-table intrinsic, 1 MRT1-only+discard, 1 non-constant RT index) | Same 23 fail-closed + 5 `TIMEOUT:2s` | **PASS** |
| **Direct-dylib & Phase 1 ISA parity** | 5 Phase 13 MIT fixtures (`tex3d`, `texcube`, `gfx_ps_tex3d`, `gfx_ps_cube`, `depth2d_compare`) + loader parity on `depth2d_compare` | **PASS**, exact Wave32 ISA parity | **PASS**, exact Wave32 ISA parity | **PASS** |
| **Loader C suite (ASan/UBSan)** | `test_air_nir_loader` | **552 checks** (was 500; +52) | — | **PASS** |
| **Native compute C suite (ASan/UBSan)** | `test_native_compute_backend` | **4746 checks** (unchanged; zero regressions) | — | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` exact 6 exported symbols; `otool -L` exact 3 system libs; `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **PASS** |
| **Regression suites** | Phase 7–13 + Graphics ABI v2 + 3D fixtures | **125/125 PASS** (all 9 suites) | **125/125 PASS** (all 9 suites, 0 crashes) | **PASS** |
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

| Metric | Release before (Phase 12) | Release after (Phase 13) | Debug before (Phase 12) | Debug after (Phase 13) |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 1,000 | 1,000 | 1,000 | 1,000 |
| `compute_total` / `attempted` | 113 | 113 | 113 | 113 |
| `pass_parse` | 68 | **88** | 66 | **85** |
| `pass_g1_validate` | 68 | **88** | 66 | **85** |
| `pass_g2_aco_zero_diag` | 68 (16/36 VS + 52/77 PS) | **88 / 113 (16/36 VS + 72/77 PS)** | 66 (16/36 VS + 50/77 PS) | **85 / 113 (16/36 VS + 69/77 PS)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `scan_seconds` | 17.0s | 10.7s | 24.9s | 21.0s |

Remaining failures in the graphics window after Phase 13 (25 / 113 on Release; 28 / 113 on Debug with 3 extra Debug-slow 2s timeouts):

| Stage | Failure bucket | Release | Debug | Note |
| --- | --- | ---: | ---: | --- |
| VS | `UNSUPPORTED:tessellation` | 18 | 18 | `air.patch` tessellation shaders remain strictly fail-closed |
| VS | `UNSUPPORTED:unsupported` | 2 | 2 | Unsupported vertex output descriptors (e.g. layered render-target array index), fail-closed |
| PS | `TIMEOUT:2s` | 2 | 5 | Large uber-fragment shaders exceeding the 2s per-module scan budget (0 crashes; the 122-case switch fragment shader compiles cleanly in ~6.5s on Debug and < 2s on Release) |
| PS | `UNSUPPORTED:AIR_INTR:<non-generic>` | 1 | 1 | `air.get_function_pointer_visible_function_table`, fail-closed |
| PS | `UNSUPPORTED:fragment` | 1 | 1 | MRT1-only without MRT0 + `air.discard_fragment`, fail-closed |
| PS | `UNSUPPORTED:non-constant` | 1 | 1 | Function-constant / dynamic fragment render-target index, fail-closed |

Every one of the 21 `texture3d` fragment shaders and the `texturecube` fragment shader that were blocked in Phase 12 now pass G1 NIR validation and G2 ACO codegen with 0 crashes (with 2 large modules timing out at the 2s scan cap on Release).

### 2.2 Bounded 2,000-file texture window (`--tex-only --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --tex-only --allow-textures --timeout=2 --limit=2000 --top=30 --crash-sites
```

| Metric | Release before (Phase 12) | Release after (Phase 13) | Debug before (Phase 12) | Debug after (Phase 13) |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 2,000 | 2,000 | 2,000 | 2,000 |
| `compute_total` | 925 | 925 | 925 | 925 |
| `compute_has_tex` / `attempted` | 744 | 744 | 744 | 744 |
| `pass_parse` / `pass_g1_validate` / `pass_g2_aco_zero_diag` | 666 / 744 (89.5%) | **699 / 744 (94.0%)** | 661 / 744 (88.8%) | **696 / 744 (93.5%)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `scan_seconds` | 173.5s | 75.5s | 288.3s | 152.5s |

Remaining texture blockers after Phase 13 (45 on Release, 48 on Debug, 0 crashes on both):
- `TIMEOUT:2s`: 18 Release / 21 Debug (large uber-kernels exceeding the 2s scan wall clock)
- `UNSUPPORTED:CALL:<non-generic>`: 11 (unimplemented/external helper calls, fail-closed)
- `PARSE:LIMIT`: 5 (modules exceeding `MAX_LABELS = 8192` basic blocks, fail-closed)
- `UNSUPPORTED:AIR_INTR:air.get_null_intersection_function_table`: 5 (raytracing intersection function tables, fail-closed)
- `UNSUPPORTED:ARG:imageblock`: 4 (`imageblock` arguments remain strictly fail-closed)
- `UNSUPPORTED:argument`: 2 (unsupported non-2D texture kinds such as `texture1d`, strictly fail-closed)

### 2.3 900 self-contained pure-buffer set

Scanning the 900 self-contained pure-buffer compute modules (1,196 pure-buffer corpus modules minus 296 carrying both `section "air.externally_defined"` and `MTL_VISIBLE_FN_REF`) with `--buffer-only --timeout=5 --crash-sites`:

| Metric | Release after (Phase 13) | Debug after (Phase 13) |
| --- | ---: | ---: |
| `compute_buffer_only` | **895 / 900 (99.4%)** (4 `TIMEOUT:5s`, 1 `UNSUPPORTED:INLINE:budget`, 116.0s) | **874 / 900 (97.1%)** (23 `TIMEOUT:5s`, 2 `PARSE:LIMIT`, 1 `UNSUPPORTED:INLINE:budget`, 374.9s) |
| `crashes` | **0** | **0** |

---

## 3. Summary of Phase 13 changes

### 3.1 Frontend (`tools/stage3_air_nir_poc/air_nir_frontend.c`, `air_nir_internal.h`, `air_nir_dylib.c`)

- **Metadata & fail-closed matrix**: admits `texture3d` and `texturecube` as texture slots (`AIR_ARG_TEXTURE_2D` slot representation with 8-dword GFX11 T# in Set-0), and admits `array_ref<texture2d<...>>` / `array_ref<texture2d_array<...>>` as `AIR_ARG_TEXTURE_ARRAY_REF` (64-bit buffer BDA slot in `air_nir_frontend.c` and `air_nir_dylib.c`) for offline coverage. Keeps `texturecube_array`, `depthcube`, `texture1d`, `texture2d_ms`, `texture_buffer`, non-2D `array_ref`, `imageblock`, and `tessellation` (`air.patch`) strictly fail-closed.
- **`texture3d` intrinsics**: `air.read_texture_3d`, `air.write_texture_3d` (`nir_bindless_image_load`/`store` with `GLSL_SAMPLER_DIM_3D`), `air.sample_texture_3d` (`nir_texop_txl` / fragment implicit-LOD `nir_texop_tex`), `air.sample_texture_3d_grad` (`nir_texop_txd` with 3D `ddx`/`ddy`), `air.get_width/height/depth/num_mip_levels_texture_3d` (reading GFX11 T# dword 4 `DEPTH_GFX10` bits `[12:0]` with `TYPE == 2D` clamp), and `air.get_null_texture_3d` / `air.is_null_texture_3d`.
- **`texturecube` intrinsics**: `air.read_texture_cube` / `air.write_texture_cube` (`GLSL_SAMPLER_DIM_CUBE`, `(x, y, face, 0)`), `air.sample_texture_cube`, `air.sample_texture_cube_grad` (`nir_texop_txd`), `air.gather_texture_cube` (`nir_texop_tg4`), `air.get_width/height/num_mip_levels_texture_cube` (square cube height field), and `air.get_null_texture_cube` / `air.is_null_texture_cube`. Sampling/gather/grad mark `f->sh->has_cube = true`.
- **`depth2d` compare & 2D-array size**: `air.sample_compare_depth_2d` sets `tex->is_shadow = true` and passes `nir_tex_src_comparator` with scalar float result; `air.get_array_size_texture_2d_array` extracts `last_array - base_array + 1` from T# dword 4.
- **Residual intrinsics & parser hardening**:
  - `air.pack.unorm.rgb10a2` / `air.unpack.unorm.rgb10a2`, `air.fast_sincos` / `air.sincos`, `air.reverse_bits` (`nir_bitfield_reverse`), and `llvm.bswap` (`i16`/`i32` byte swap).
  - `AIR_LABEL_MAX` widened from 128 to 512 for long C++-mangled inlined labels (`MAX_LABELS 8192` unchanged); `switch` case arrays widened from 64 to 256 (`cases[256]`, `test_block[256]`).
  - Pointer `select` normalisation: when both arms are pointers whose modelled NIR bit widths differ (e.g. a 32-bit internal global/scratch offset vs a 64-bit buffer BDA argument), both arms are normalised via `nir_u2uN` to the selected address space's canonical pointer width (32-bit for addrspace 0/3, 64-bit for addrspace 1/2) before `nir_bcsel`, fixing a Debug-only `nir_builder.c:98` (`src_bit_size == bit_size`) assert in newly unlocked 3D-texture uber-fragment shaders.

### 3.2 Compiler (`tools/stage3_air_nir_poc/air_nir_compiler.c`)

- **`PASS_GLOBAL` cube coordinate lowering**: invokes `ac_nir_lower_tex_coords(nir, &tc_opts)` with `.gfx_level = GFX11` only when `sh->has_cube` is set, keeping all 2D/2D-array shaders untouched.
- **Compute narrow 8-bit ALU lowering (`lower_8bit_noncompare_cb`)**: runs in `PASS_BIT_SIZE` and before `nir_lower_pack` in `PASS_PACK` for compute shaders so 8-bit `umax`/`umin`/shifts/bit-counts synthesized by `nir_opt_algebraic` lower to 32-bit ops for ACO without promoting 8-bit compares or phis (preserving 0 crashes on scratch-backed nested loops). Graphics stages keep `lower_8bit_alu_cb`.

### 3.3 Runtime fail-closed loader (`src/nmplugin/nvmtl_air_nir_loader.c`)

- `air_ll_mentions_3d_or_cube_texture()` and `air_ll_mentions_array_ref_texture()` run before `dlopen` in both `nvmtl_air_nir_compile()` and `nvmtl_air_nir_compile_graphics()`.
- Refusal telemetry and diagnostics:
  - Compute `texture3d`/`texturecube`: `rc = -6`, `dlopen_ok = 0`, `unsupported_fallbacks++`, `compile_failures = 0`, diag `"AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)"`.
  - Compute `array_ref<texture`: `rc = -6`, `dlopen_ok = 0`, `unsupported_fallbacks++`, diag `"AIR array_ref texture descriptors are not supported at runtime (fail closed)"`.
  - Graphics `texture3d`/`texturecube`: `rc = -6`, `reason = unsupported_feature`, `dlopen_ok = 0`, `graphics_unsupported_fallbacks++`, diag `"AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)"`.
  - Graphics `array_ref<texture`: `rc = -6`, `reason = unsupported_feature`, `dlopen_ok = 0`, `graphics_unsupported_fallbacks++`, diag `"AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)"`.
- Only plain 2D and opt-in `texture2d_array` (`NVMTL_AIR_COMPILER_TEX=1`) are admitted at runtime; buffer-only `array_ref<void>` is not blocked.

### 3.4 Preserved ABI & build invariants

- Exact **6 exported symbols** in `libnullarc_air_nir.dylib`: `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free` (Compute ABI v1), `_nullarc_air_nir_graphics_abi_version`, `_nullarc_air_nir_compile_graphics`, `_nullarc_air_nir_free_graphics_result` (Graphics ABI v2).
- Exact **3 linked system libraries**: `/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib`.
- `MAX_LABELS 8192`; `AIR_NIR_MAX_STAGE_OUTPUTS 32`; `kKextBuild = 36` (`src/phxbringup/v2/PhxV2Tables.h` untouched); legacy `src/phxbringup/PhxBringup.cpp` untouched; zero edits outside the allowed Phase 13 file scope.

---

## 4. Phase 13 MIT fixtures, tests & evidence

Freshly authored synthetic MIT fixtures in `tests/fixtures/stage3_air/` (all carry `SPDX-License-Identifier: MIT` and `target triple = "air64-apple-macosx15.0.0"`):

| Fixture | Role | Direct dylib / Phase 1 & Runtime loader verdict |
| --- | --- | --- |
| `phase13_tex3d_f32.ll` | Compute `texture3d` sample + write + width/height/depth/mip-levels resinfo | Direct dylib + Phase 1: `rc=0`, 98 instr, 16 VGPR, 108 SGPR, `3D`/`image_dim=3D` NIR markers, `image_sample`+`image_store` ISA, exact parity; runtime loader (even `NVMTL_AIR_COMPILER_TEX=1`): fail-closed `rc=-6`, `dlopen_ok=0` |
| `phase13_texcube_f32.ll` | Compute `texturecube` sample + width/height/mip-levels resinfo + buffer store | Direct dylib + Phase 1: `rc=0`, 93 instr, 16 VGPR, 108 SGPR, `cube_amd`/`Cube` NIR markers, `image_sample` ISA, exact parity; runtime loader: fail-closed `rc=-6`, `dlopen_ok=0` |
| `phase13_gfx_ps_tex3d.ll` | Fragment `texture3d` sample with perspective `float3` UVW to MRT0 | Direct dylib + Phase 1: `rc=0`, 60 instr, `has_textures=1`, `n_textures=1`, `n_samplers=1`, `3D` NIR marker, exact parity; runtime graphics loader: fail-closed `rc=-6`, `dlopen_ok=0` |
| `phase13_gfx_ps_cube.ll` | Fragment `texturecube` sample with perspective `float3` direction to MRT0 | Direct dylib + Phase 1: `rc=0`, 76 instr, `has_textures=1`, `n_textures=1`, `n_samplers=1`, `cube_amd`/`Cube` NIR markers, exact parity; runtime graphics loader: fail-closed `rc=-6`, `dlopen_ok=0` |
| `phase13_depth2d_compare.ll` | Fragment `depth2d` shadow-compare sample (`air.sample_compare_depth_2d.f32`) to MRT0 | Direct dylib + Phase 1 + runtime graphics loader: `rc=0`, 43 instr, `comparator` NIR marker, GFX11 depth-compare MIMG (`0xF090*`), `has_textures=1`, `n_textures=1`, `n_samplers=1`, `user_sgprs=2`, `desc_sgpr=0x0`, exact ISA parity |

Test coverage:
- `tests/test_air_nir_loader.c` (ASan/UBSan, **552 checks**): adds `test_texture3d_cube_and_array_ref_gate_before_dlopen`, `test_graphics_texture3d_cube_and_array_ref_gate_before_dlopen`, and `--direct-dylib` harness mode for verifying direct dylib compilation separately from the runtime loader gate.
- `tests/test_native_compute_backend.c` (ASan/UBSan, **4746 checks**): verified passing unchanged.
- `tests/test_stage3_phase11_tex85_gfx.py` and `tests/test_stage3_phase12_gfx_tex2darray.py`: updated contract/integration assertions to reflect Phase 13 frontend `texture3d`/`texturecube` lowering paired with pre-`dlopen` runtime fail-closed refusal.
- `tests/test_stage3_phase13_tex3d_cube.py`: Phase 13 contract + Mesa integration suite (6 exports, 3 libs, 5 fixtures direct-dylib/phase1 ISA parity & NIR markers, `depth2d_compare` runtime graphics loader parity, `texture3d`/`texturecube`/`array_ref<texture...>` pre-`dlopen` fail-closed refusals, `array_ref<void>` non-over-blocking check, C ASan/UBSan suites, Makefile dry-run skip, RAW privacy audit).
- `Makefile`: `check-stage3-air-nir-phase13`, `test-stage3-phase13`, `stage3-air-nir-phase13-dry-run` (skips cleanly when `MESA_DIR`/`MESA_BUILD` unset, never passes `--live`); wired into the default `test:` target.

---

## 5. Verification & reproduction

Run on both Mesa-min trees (`MESA_DIR=<mesa-min>`, `MESA_BUILD=$MESA_DIR/build` for Release and `$MESA_DIR/build-dbg` for Debug), all under `nice -n 15`:

```sh
make stage3-air-nir-phase13-dry-run MESA_DIR= MESA_BUILD=   # skips cleanly (exit 0)
python3 -B tests/test_stage3_phase7.py
python3 -B tests/test_stage3_phase8.py
python3 -B tests/test_stage3_phase9_graphics.py
python3 -B tests/test_stage3_graphics_abi_v2.py
python3 -B tests/test_stage3_phase10_tex_cov.py
python3 -B tests/test_stage3_phase11_tex85_gfx.py
python3 -B tests/test_stage3_phase12_gfx_tex2darray.py
python3 -B tests/test_stage3_phase13_tex3d_cube.py
python3 -B tests/test_stage3_3d_fixtures.py
python3 .github/scripts/privacy_audit.py --diff origin/main  # 0 violations
```
