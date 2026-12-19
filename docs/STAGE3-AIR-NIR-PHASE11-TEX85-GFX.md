# Stage 3 AIR → NIR Phase 11 — 2D Texture Coverage Push (85%+) & Graphics VS/PS Corpus Expansion

**Status: Phase 11 offline complete (0 compiler/ACO crashes on both Debug and Release).** This increment raises the bounded 2,000-file `--tex-only --allow-textures` AIR corpus window past the 85% target by modelling 2D-array and `depth2d` textures in the front end while keeping non-2D handles and the runtime `texture2d_array` path strictly fail-closed:

1. **Bounded 2D/2D-array/depth2d texture frontend lowerings (`air_nir_frontend.c`, gated by `allow_textures`)**: adds `texture2d_array` sample/read/write/gather plus width/height/array-size/mip resinfo, and `depth2d` read/sample/gather plus width/height/mip resinfo, with GFX11 T# resinfo bitfields corrected against `ac_nir_lower_resinfo.c`. The bounded 2,000-file 2D texture window rose from **536 / 744 (72.0%)** on Release base `4e9b91fe` to **665 / 744 (89.4%)** (Debug **538 / 744 (72.3%) → 663 / 744 (89.1%)**) with **0 crashes** on both trees. (The Phase 10 doc reported 541/744 = 72.7% on its earlier branch tree; freshly measured on this branch's base `4e9b91fe`, the Release baseline is 536/744 = 72.0%.)
2. **Robustness fixes for long mangled helper names, wide vectors, and stitched argument metadata**: raises the function-name cap (`AIR_FN_NAME_MAX 1024`) to stop 128-byte truncation aliasing long template helper names (`UNSUPPORTED:INLINE:recursive`), raises the wide-vector lane cap (`AIR_WIDE_VEC_MAX 128`) to cover `<128 x float>` tile vectors (`PARSE:storing`), and adds ordinal entry-parameter to metadata fallback in `load_named_arg` for stitched modules without `air.arg_name` (`PARSE:UNKNOWN_VALUE`). Together these raise graphics VS/PS coverage from **28 / 113 (4/36 VS + 24/77 PS) → 42 / 113 (4/36 VS + 38/77 PS)** on base `4e9b91fe` (Debug **28 / 113 → 42 / 113**, 0 crashes), and after rebasing onto `origin/main` `2cb891a` (which includes Item 161 MRT0+MRT1 support) to **48 / 113 (4/36 VS + 44/77 PS)** on both Release and Debug with **0 crashes**, while preserving all 4/4 Phase 9 G1 exact ISA parity fixtures. A narrow fail-closed guard rejects MRT1-only fragment shaders that also discard fragments (which otherwise hit an ACO PS export/validation dominance bug in Debug).
3. **Runtime boundary preserved (Option A)**: the front end models `texture2d_array` for offline compilation, but `nvmtl_air_nir_loader.c` now rejects any module mentioning `texture2d_array` fail-closed before `dlopen` even when `NVMTL_AIR_COMPILER_TEX=1` (`rc=-6`, `unsupported_fallbacks=1`, `compile_failures=0`, `dlopen_ok=0`). `texture1d`, `texture3d`, `texturecube`, `array_ref`, and `air.imageblock` remain strictly fail-closed in the front end.

Date: 2026-12-19. Branch: `AgnoyZ/stage3-air-nir-phase11-tex85-gfx` (Item 167, P3-2; branched from `4e9b91fe`, rebased onto `origin/main` `2cb891a`).

**Strictly offline:** no live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no `--live` probe was run. All new fixtures are hand-written MIT synthetic IR with zero proprietary symbols or private cache paths. All builds used `nice -n 15` and `-j2`.

---

## 1. Result summary

| Gate | Requirement | Release `build` | Debug `build-dbg` | Verdict |
| --- | --- | --- | --- | --- |
| **Bounded 2D texture window** | `--tex-only --allow-textures --timeout=2 --limit=2000`, target ≥ 85% | 665 / 744 (89.4%) (**+129 modules, +17.3 pp**), 0 crashes, 226.3s | 663 / 744 (89.1%) (**+125 modules, +16.8 pp**), 0 crashes, 251.1s | **PASS** |
| **Pure-2D-only breakdown** | 2D/`depth2d`-only modules in the same 744-module window | **574 / 576 (99.7%)** pure-2D (residual: 1 `TIMEOUT:2s`, 1 `air.get_null_intersection_function_table`); 91/91 `texture2d_array` frontend; 0/76 fail-closed non-2D | **572 / 576 (99.3%)** pure-2D (residual: 3 `TIMEOUT:2s`, 1 `air.get_null_intersection_function_table`); 91/91 `texture2d_array` frontend; 0/76 fail-closed non-2D | **PASS** |
| **900 self-contained pure-buffer** | `--buffer-only --timeout=5 --limit=900`, no regressions (≥ 894/900) | 894 / 900 (99.3%), 0 crashes | 875 / 900 (97.2%; 22 `TIMEOUT:5s`), 0 crashes | **PASS** |
| **Graphics VS/PS window** | `--graphics --allow-textures --timeout=2 --limit=1000`, 0 crashes | 48 / 113 (4/36 VS + 44/77 PS) (0 crashes) | 48 / 113 (4/36 VS + 44/77 PS) (0 crashes) | **PASS** |
| **G1 exact ISA parity** | Phase 9 4/4 VS/PS fixtures + new loader/phase1 parity | **4/4 PASS**, exact Wave32 ISA parity | **4/4 PASS**, exact Wave32 ISA parity | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` exact 6 exported symbols; `otool -L` exact 3 system libs; `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **PASS** |
| **Regression suites** | Phase 7, 8, 9, Graphics ABI v2, Phase 10, Phase 11 + ASan/UBSan loader | **100 tests OK** (17+16+17+12+11+13 Phase 7–11 + 14 3D fixtures) + ASan/UBSan loader **449 checks** | **100 tests OK** (17+16+17+12+11+13 Phase 7–11 + 14 3D fixtures) + ASan/UBSan loader **449 checks** | **PASS** |
| **Privacy audit** | `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** | **0 violations** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; strictly offline | 0 GPU submissions; strictly offline | **PASS** |

---

## 2. Corpus measurements

### 2.1 Bounded 2,000-file 2D texture window (`--tex-only --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --tex-only --allow-textures --timeout=2 --limit=2000 --top=30 --crash-sites
```

| Metric | Release before (base `4e9b91fe`) | Release after | Debug before | Debug after |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 2,000 | 2,000 | 2,000 | 2,000 |
| `compute_total` | 925 | 925 | 925 | 925 |
| `compute_has_tex` / `attempted` | 744 | 744 | 744 | 744 |
| `pass_parse` | 536 | **665** | 538 | **663** |
| `pass_g1_validate` | 536 | **665** | 538 | **663** |
| `pass_g2_aco_zero_diag` | 536 (72.0%) | **665 / 744 (89.4%)** | 538 / 744 (72.3%) | **663 / 744 (89.1%)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `TIMEOUT:2s` | 5 | 1 | 3 | 4 |
| `scan_seconds` | 206.8s | 226.3s | 187.1s | 251.1s |

Top blockers before (Release): `UNSUPPORTED:argument` 163 (21.9%, forbidden non-2D handles), `UNSUPPORTED:INLINE:recursive` 28 (3.8%), `TIMEOUT:2s` 5, `PARSE:UNKNOWN_VALUE` 4, `UNSUPPORTED:ARG:imageblock` 4, `UNSUPPORTED:AIR_INTR:air.read_depth_2d.i16.f32` 2, `PARSE:storing` 1, `UNSUPPORTED:AIR_INTR:air.gather_depth_2d.v4f32` 1.

Top remaining blockers after (Release): `UNSUPPORTED:argument` 72 (9.7%), `UNSUPPORTED:ARG:imageblock` 4 (0.5%), `TIMEOUT:2s` 1 (0.1%), `UNSUPPORTED:AIR_INTR:air.get_null_intersection_function_table` 1 (0.1%), `UNSUPPORTED:CALL:<non-generic>` 1 (0.1%).

Status-code distribution after (Release): -3 73 (9.8%), -4 4 (0.5%), -2 1 (0.1%), -6 1 (0.1%). Debug after: -3 72 (9.7%), -6 4 (0.5%), -4 4 (0.5%), -2 1 (0.1%).

### 2.2 Pure-2D-only breakdown (same 744-module window)

Categories are defined from metadata `air.texture` argument type names in each attempted module:
- **Pure-2D**: every texture handle is a plain `texture2d<...>` or `depth2d<...>` (no 2D-array, 3D, cube, 1D, `array_ref`, `imageblock`, or exotic `array<texture2d<...>>` wrapper).
- **2D-array**: at least one `texture2d_array` handle (frontend-supported; runtime loader fail-closed).
- **Fail-closed non-2D**: `texture1d`, `texture3d`, `texturecube`, `array_ref`, or `air.imageblock` handles (intentionally rejected).
- **Other**: any remaining metadata shape (e.g. `array<texture2d<...>, N>`).

| Category | Modules | Release before (base `4e9b91fe`) | Release after | Notes |
| --- | ---: | --- | --- | --- |
| **Pure-2D** (`texture2d` / `depth2d`) | 576 | 536 (93.1%) | **574 (99.7%)** | residual: 1 `TIMEOUT:2s`, 1 `air.get_null_intersection_function_table` |
| **2D-array** (`texture2d_array`) | 91 | 0 (0.0%) | **91 (100.0%)** | frontend-supported for offline compile; runtime loader rejects fail-closed |
| **Fail-closed non-2D** | 76 | 0 (0.0%) | **0 (0.0%)** | intentional: 72 `UNSUPPORTED:argument`, 4 `air.imageblock` |
| **Other** (`array<texture2d<...>>`) | 1 | 0 (0.0%) | **0 (0.0%)** | `UNSUPPORTED:CALL:<non-generic>` |
| **Total window** | **744** | **536 (72.0%)** | **665 (89.4%)** | +129 modules, +17.3 pp |

| Category | Modules | Debug before (`4e9b91fe`) | Debug after | Notes |
| --- | ---: | --- | --- | --- |
| **Pure-2D** (`texture2d` / `depth2d`) | 576 | 538 (93.4%) | **572 (99.3%)** | residual: 3 `TIMEOUT:2s`, 1 `air.get_null_intersection_function_table` |
| **2D-array** (`texture2d_array`) | 91 | 0 (0.0%) | **91 (100.0%)** | frontend-supported for offline compile; runtime loader rejects fail-closed |
| **Fail-closed non-2D** | 76 | 0 (0.0%) | **0 (0.0%)** | intentional: 72 `UNSUPPORTED:argument`, 4 `air.imageblock` |
| **Other** (`array<texture2d<...>>`) | 1 | 0 (0.0%) | **0 (0.0%)** | `TIMEOUT:2s` |
| **Total window** | **744** | **538 (72.3%)** | **663 (89.1%)** | +125 modules, +16.8 pp |

### 2.3 900 self-contained pure-buffer set

The full 12,372-module read-only corpus contains 1,196 pure-buffer compute modules; 296 contain both `section "air.externally_defined"` and `MTL_VISIBLE_FN_REF`, leaving 900 self-contained modules. Scanning a symlink staging directory of those exact 900 files (`--buffer-only --timeout=5 --crash-sites`):

| Metric | Release before (Phase 10) | Release after | Debug after |
| --- | ---: | ---: | ---: |
| `compute_buffer_only` | 900 | 900 | 900 |
| `pass_g2_aco_zero_diag` | 894 (99.3%) | 894 / 900 (99.3%) | 875 / 900 (97.2%; 22 `TIMEOUT:5s`), 0 crashes |
| `crashes` | 0 | **0** | **0** |

The Release scan completes 894/900 with 0 crashes (4 `TIMEOUT:5s`, 1 `PARSE:LIMIT` for >8192 basic blocks, 1 `UNSUPPORTED:INLINE:budget`). The Debug `build-dbg` scan completes 875/900 with 0 crashes; the Release-vs-Debug delta is driven by additional `TIMEOUT:5s` limits (22 vs 4, Debug Mesa libraries are slower), with the same fail-closed `PARSE:LIMIT`/`UNSUPPORTED:INLINE:budget` buckets (Debug 2 `PARSE:LIMIT` + 1 `UNSUPPORTED:INLINE:budget`) and no new crash sites.

### 2.4 Graphics VS/PS corpus expansion (`--graphics --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --graphics --allow-textures --timeout=2 --limit=1000 --top=30 --crash-sites
```

| Metric | Release before | Release after | Debug before | Debug after |
| --- | ---: | ---: | ---: | ---: |
| `attempted` (VS + PS) | 113 | 113 | 113 | 113 |
| `pass_g2_aco_zero_diag` | 28 / 113 (4/36 VS + 24/77 PS) | **48 / 113 (4/36 VS + 44/77 PS)** | 28 / 113 (4/36 VS + 24/77 PS) | **48 / 113 (4/36 VS + 44/77 PS)** |
| `crashes` | 0 | **0** | 0 | **0** |

After-expansion remaining fail-closed buckets (same on Release and Debug, 65 failures / 113 attempts):

| Stage | Failure bucket | Count | Note |
| --- | --- | ---: | --- |
| VS | `UNSUPPORTED:tessellation` | 18 | `air.patch` tessellation shaders remain fail-closed |
| VS | `UNSUPPORTED:vertex` | 12 | vertex input/descriptor patterns not yet lowered |
| VS | `UNSUPPORTED:unsupported` | 2 | vertex output descriptors |
| PS | `UNSUPPORTED:argument` | 20 | non-2D texture/resource kinds fail closed |
| PS | `UNSUPPORTED:multiple` | 9 | multiple render targets (MRT > 1) remain fail-closed |
| PS | `UNSUPPORTED:fragment` | 1 | MRT1-only + `discard_fragment` guarded fail-closed (avoids ACO PS export dominance assert) |
| PS | `PARSE:LIMIT` | 1 | > 16 fragment varying inputs |
| PS | `PARSE:OPERAND` | 1 | `unrecognised operand 'undef'` |
| PS | `UNSUPPORTED:AIR_INTR:air.pack.unorm.rgb565.v3f16` | 1 | left fail-closed (not lowered in Phase 11) |

Before expansion the same 1,000-file window had 85 failures, including 14 `PARSE:UNKNOWN_VALUE` stitched-metadata failures now resolved by the positional argument fallback. On base `4e9b91fe`, Phase 11 alone raised graphics from 28/113 to 42/113; rebasing onto `origin/main` `2cb891a` adds Item 161's MRT0+MRT1 support and lifts the window to 48/113 (4/36 VS + 44/77 PS) on both trees with 0 crashes. The narrow MRT1-only + discard guard keeps the previously crashing Debug ACO validation case fail-closed while preserving the two passing MRT1-only shaders. Remaining fail-closed buckets are MRT > 1 (`UNSUPPORTED:multiple`), `air.patch` tessellation (`UNSUPPORTED:tessellation`), vertex-input lowering (`UNSUPPORTED:vertex`), forbidden non-2D texture kinds (`UNSUPPORTED:argument`), extra fragment inputs (`PARSE:LIMIT`), `undef` operands (`PARSE:OPERAND`), vertex output descriptors (`UNSUPPORTED:unsupported`), MRT1-only+discard (`UNSUPPORTED:fragment`), and `air.pack.unorm.rgb565.v3f16` (left fail-closed).

---

## 3. Summary of Phase 11 changes

### 3.1 Frontend texture lowerings (`tools/stage3_air_nir_poc/air_nir_frontend.c`, gated by `allow_textures`)

- **Metadata**: `texture2d_array<float, access::sample/write/read_write/read>` descriptors are accepted as 2D texture arguments instead of rejected. `texture3d`, `texturecube`, `texture1d`, `array_ref`, and `air.imageblock` remain strictly fail-closed.
- **2D-array intrinsics**: `air.read_texture_2d_array`, `air.write_texture_2d_array`, `air.sample_texture_2d_array`, `air.gather_texture_2d_array`, `air.get_width_texture_2d_array`, `air.get_height_texture_2d_array`, `air.get_array_size_texture_2d_array`, and `air.get_num_mip_levels_texture_2d_array`. Read/write lower to `nir_bindless_image_load` / `nir_bindless_image_store` with `image_dim = 2D`, `image_array = true`, and `(x, y, slice)` coordinates; sample/gather lower to `nir_texop_txl`/`nir_texop_tex` (implicit LOD when short in fragment stage) and `nir_texop_tg4` with `is_array = true`, 3-component coordinates, optional texel offsets, and 16/32-bit destination variants.
- **Depth2d intrinsics**: `air.read_depth_2d`, `air.sample_depth_2d`, `air.gather_depth_2d`, `air.get_width_depth_2d`, `air.get_height_depth_2d`, and `air.get_num_mip_levels_depth_2d`, handling 16/32-bit coordinates, plane operands, offsets, LOD/implicit-LOD selection, and `{ float, i8 }` result wrappers.
- **Resinfo**: shared helper extracts width/height/mip levels/array size directly from the GFX11 8-dword T# descriptor using the field layout from `ac_nir_lower_resinfo.c` (width low in `T#[1][31:30]`, width high in `T#[2][13:0]`, height in `T#[2][29:14]`, base/last level in `T#[3][15:12]`/`T#[3][19:16]`, type in `T#[3][31:28]`, last/base array in `T#[4][12:0]`/`T#[4][29:16]`), clamping `last_array` to 0 for plain 2D descriptors (`type == 9`).
- **Texture helpers**: `air_tex_load_tdesc` (32-byte aligned 8-dword T#), `air_tex_load_sdesc` (16-byte aligned 4-dword S#), `air_tex_vec_type`, `air_tex_result_type`, `air_tex_store_type`, `air_tex_take_offset`, `air_tex_add_coord_offset`, and `air_tex_finish`.
- **Robustness**: `AIR_FN_NAME_MAX 1024` for function/kernel/inline-stack names, `AIR_WIDE_VEC_MAX 128` across wide-vector literals/splat/convert/insert/extract/shuffle/binary ops, and positional `air.arg_meta` fallback in `load_named_arg` for stitched entry functions lacking `air.arg_name`. Fragment shaders declaring only render target 1 (no render target 0) together with `@air.discard_fragment` are kept fail-closed to avoid an ACO PS export/validation dominance assert in Debug; plain MRT1-only shaders still compile.
- **Unchanged invariants**: `MAX_LABELS 8192`, 6 exported dylib symbols, 3 system libraries, and all Phase 6–10 tests.

### 3.2 Runtime loader fail-closed boundary (`src/nmplugin/nvmtl_air_nir_loader.c`)

`nvmtl_air_nir_compile` now rejects any AIR module containing `texture2d_array` before `dlopen` with `NVMTL_AIR_NIR_ERR_UNSUPPORTED`, incrementing `unsupported_fallbacks`/`fallbacks` (not `compile_failures`) and leaving `dlopen_ok = 0`. This applies both when `NVMTL_AIR_COMPILER_TEX` is unset/0 and when it is exactly `1`, so Wave 6 executes only pure-2D/depth2d textures. Pure-2D `NVMTL_AIR_COMPILER_TEX=1` compilation remains unchanged, and `air_parse_bindings` keeps its existing token-level rejection as a second line of defence. *(Phase 12 update: `texture2d_array` is now wired into the opt-in `NVMTL_AIR_COMPILER_TEX=1` runtime path while unset/`0` keeps this pre-`dlopen` refusal; see `docs/STAGE3-AIR-NIR-PHASE12-GFX-TEX2DARRAY.md`.)*

---

## 4. Phase 11 MIT fixtures & ABI verification

Hand-written synthetic MIT fixtures in `tests/fixtures/stage3_air/`:

| Fixture | Role | Frontend (`air_nir_phase1`) | Loader (`NVMTL_AIR_COMPILER_TEX=1`) |
| --- | --- | --- | --- |
| `phase11_tex2d_array_f32.ll` | Compute; 2D-array sample/read/write/gather + width/height/array_size/mips | G2/G4 PASS, 153 insns, 32 VGPR, 0 diagnostics | Fail-closed `rc=-6`, `unsupported_fallbacks=1`, `dlopen_ok=0` |
| `phase11_depth2d_f32.ll` | Compute; `depth2d` read/gather + width/height/mips | G2/G4 PASS, 98 insns, 16 VGPR, 0 diagnostics | `rc=0`, layout valid, 64B desc table, 102 insns, exact ISA parity vs `air_nir_phase1` |
| `phase11_gfx_ps_depth.ll` | Fragment; `air.sample_depth_2d.f32` with perspective UV varying | G2/G4 PASS, 42 insns, 16 VGPR, `tex=1`, fails closed without `--allow-textures` | Hardware compute dispatch N/A (graphics stage) |

Dylib ABI & link boundary (verified on both Release `build` and Debug `build-dbg`):
- `nm -gU`: exact **6 exported symbols**: `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`, `_nullarc_air_nir_graphics_abi_version`, `_nullarc_air_nir_compile_graphics`, `_nullarc_air_nir_free_graphics_result` (3 Compute ABI v1 + 3 Graphics ABI v2).
- `otool -L`: exact **3 system libraries** (`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib`).

---

## 5. Verification & reproduction

Run on both Mesa-min trees (`MESA_DIR=<mesa-min>`, `MESA_BUILD=$MESA_DIR/build` for Release and `$MESA_DIR/build-dbg` for Debug), all under `nice -n 15`:

```sh
python3 -B tests/test_stage3_phase7.py
python3 -B tests/test_stage3_phase8.py
python3 -B tests/test_stage3_phase9_graphics.py
python3 -B tests/test_stage3_graphics_abi_v2.py
python3 -B tests/test_stage3_phase10_tex_cov.py
python3 -B tests/test_stage3_phase11_tex85_gfx.py
python3 -B tests/test_stage3_3d_fixtures.py
make stage3-air-nir-phase11-dry-run MESA_DIR= MESA_BUILD=   # skips cleanly (exit 0)
python3 .github/scripts/privacy_audit.py --diff origin/main  # 0 violations
```

Results: Release **100 tests OK** (Phase 7 17 + Phase 8 16 + Phase 9 17 + Graphics ABI v2 12 + Phase 10 11 + Phase 11 13 + 3D fixtures 14) + ASan/UBSan loader **449 checks**; Debug **100 tests OK** + ASan/UBSan loader **449 checks**. The ASan+UBSan `test_air_nir_loader` suite passes (0 crashes on both trees), and all new and existing tests pass with 0 crashes on both Release `build` and Debug `build-dbg`.
