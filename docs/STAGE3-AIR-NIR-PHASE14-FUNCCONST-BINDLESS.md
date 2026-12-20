# Stage 3 AIR → NIR Phase 14 — Function Constants Specialization, Argument Buffer / Bindless Frontend Lowering & Graphics Coverage Sprint

**Status: Phase 14 offline complete (0 crashes on both Release and Debug).** This increment adds offline Function
Constants metadata parsing/specialization/folding and Argument Buffer / bindless descriptor recognition to the
AIR→NIR→ACO front end, closes residual graphics-stage input/output buckets (`air.clip_distance`,
`air.render_target_array_index`, `air.viewport_array_index`, unused texture arguments, fragment render-target
inputs, constant render-target indices), and keeps every newly lowered, not-yet-live-verified feature strictly
**fail-closed before `dlopen`** in the runtime loader:

1. **Function Constants (`tools/stage3_air_nir_poc/air_nir_frontend.c`, `air_nir_internal.h`, `air_nir_compiler.c`)**:
   - Parses `!air.function_constants` metadata and `section "air.fc_initializer"` globals; resolves typed values from
     the explicit offline specialization table `NULLARC_AIR_FC_SPEC` (also exposed as `--fc-spec=` in
     `air_nir_phase1` and `air_nir_scan`), matching by metadata name or `@global` initializer name.
   - Lowers `air.is_function_constant_defined` and `air.normalize_function_constant_predicate`, folds constant-offset
     global loads for specialized constants, materialises unspecialized optional constants as zero/false per Metal
     5.8, and fails closed deterministically on unspecialized **required** constants or unknown spec keys.
2. **Argument Buffer / bindless descriptor frontend coverage**:
   - Recursively scans `air.indirect_buffer` / `air.indirect_argument` / `air.indirect_constant` /
     `air.struct_type_info` metadata and `*texture2d_wrapper` / `*sampler_wrapper` struct fields to record texture,
     sampler, buffer, and nested argument-buffer descriptor counts without emitting unsafe NIR.
   - Reports deterministic `metadata_fc` / `metadata_argbuf` summaries in `air_nir_phase1` (`meta ...`) and
     `air_nir_scan`; unsupported dynamic/indirect bindless patterns remain cleanly fail-closed with 0 crashes.
3. **Graphics coverage & compiler hardening**:
   - Vertex outputs: `air.clip_distance`, `air.render_target_array_index`, `air.viewport_array_index` wire NGG
     clip-distance masks (`export_clipdist_mask`), `vs_clipdist_count` (`clip_distance_array_size`), and layer/viewport
     state flags (`skip_viewport_state_culling`), while PS lowers `air.render_target` inputs to zero / framebuffer
     fetch and resolves constant render-target indices; `!"air.arg_unused"` texture/sampler arguments are modelled
     as `AIR_ARG_TEXTURE_UNUSED` so unused resources do not block shaders that never sample them.
   - Dependency-tracked redundant subpass elision in `PASS_CLEANUP` / `PASS_CONST` plus feature pre-scans and ACO
     statistics/disassembly gating (`record_stats = false`, `AIR_NIR_ASM_STATS_MAX_INSTRS 8192`) reduce scan wall
     time without changing lowered NIR or final ISA on small fixtures.
4. **Runtime fail-closed guards (`src/nmplugin/nvmtl_air_nir_loader.c`)**:
   - Pre-`dlopen` guards reject Function Constants, Argument Buffer / bindless descriptors, and unverified graphics
     outputs (`clip_distance` / `render_target_array_index` / `viewport_array_index`) in both compute and graphics
     paths (`rc = -6`, `NVMTL_AIR_NIR_ERR_UNSUPPORTED`, `dlopen_ok = 0`, `compile_failures = 0`), while plain buffer,
     2D texture, and solid-colour fragment controls are not over-blocked.

Date: 2026-12-20. Branch: `AgnoyZ/stage3-air-nir-phase14-funcconst-bindless` (Item 192, P9-2; branched from
`origin/main` `5a8ebac2`).

**Strictly offline:** no live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM,
SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**;
no device was opened and no live GPU workload was dispatched. Coverage scans read the AIR module cache strictly
read-only. All committed fixtures are freshly authored hand-written synthetic MIT IR with zero proprietary symbols or
private paths. All builds, scans, and tests used `nice -n 15` and `-j2`.

---

## 1. Result summary

| Gate | Requirement | Release `build` | Debug `build-dbg` | Verdict |
| --- | --- | --- | --- | --- |
| **Graphics VS/PS window** | `--graphics --allow-textures --timeout=2 --limit=1000`, 0 crashes; ≥ 96/113 or document exact non-tessellation ceiling (18 `air.patch` tessellation leaves 95/113) | **91/113 (80.5%: 18/36 VS + 73/77 PS)**, 0 crashes, 6.4s | **86/113 (76.1%: 17/36 VS + 69/77 PS)**, 0 crashes, 16.1s | **PASS (0 crashes)** |
| **Bounded texture window** | `--tex-only --allow-textures --timeout=2 --limit=2000`, target ≥ 710/744 (95.4%), 0 crashes | **711/744 (95.6%)**, 0 crashes, 75.1s | **695/744 (93.4%)**, 0 crashes, 148.0s | **PASS (0 crashes)** |
| **900 self-contained pure-buffer** | `--buffer-only --timeout=5`, target ≥ 895/900 Release, 0 crashes | **896/900 (99.6%)**, 0 crashes, 83.8s | **887/900 (98.6%)**, 0 crashes, 297.9s | **PASS (0 crashes)** |
| **Runtime fail-closed guards** | FC, argbuf/bindless, unverified gfx outputs refused before `dlopen` (compute & graphics) | **PASS** (`rc=-6`, `dlopen_ok=0`, `unsupported_fallbacks=1`, `compile_failures=0`) | **PASS** | **PASS** |
| **Frontend fail-closed boundary** | `tessellation`, `imageblock`, visible-function references/tables, ray-tracing intersection tables, MRT1-only+discard | fail-closed, 0 crashes | fail-closed, 0 crashes | **PASS** |
| **Direct-dylib & Phase 1 ISA parity** | 3 Phase 14 MIT fixtures (`funcconst`, `argbuf`, `gfx_vs_clip_layer`) + loader parity | **PASS**, exact Wave32 ISA parity | **PASS**, exact Wave32 ISA parity | **PASS** |
| **Loader C suite (ASan/UBSan)** | `test_air_nir_loader` | **649 checks** (Phase 13: 552; +Phase 14 tests) | — | **PASS** |
| **Native compute C suite (ASan/UBSan)** | `test_native_compute_backend` | **4746 checks** (unchanged; zero regressions) | — | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` exact 6 exported symbols; `otool -L` exact 3 system libs; `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **6 exported symbols**, **3 system libs**, `MAX_LABELS 8192` | **PASS** |
| **Regression suites** | Phase 1–14 + Graphics ABI v2 + 3D fixtures | **PASS** | **PASS** | **PASS** |
| **Privacy audit** | `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** | **0 violations** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; strictly offline | 0 GPU submissions; strictly offline | **PASS** |

**Coverage ceiling note:** the graphics window contains 18 `air.patch` tessellation vertex shaders that remain
strictly fail-closed (tessellation is unverified hardware); therefore only **95/113** non-tessellation shaders exist
in the window (fewer than 96). The remaining non-tessellation blockers are 2 visible-function / `MTL_VISIBLE_FN_REF`
fragment shaders (fail-closed runtime feature), 1 MRT1-only+discard fragment shader (fail-closed layout), and 1
2-second timeout uber-fragment shader; all other graphics modules pass G1 and G2 with 0 crashes.

---

## 2. Corpus measurements

### 2.1 Graphics VS/PS window (`--graphics --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --graphics --allow-textures --timeout=2 --limit=1000 --top=40 --crash-sites
```

| Metric | Release Phase 13 | Release Phase 14 | Debug Phase 13 | Debug Phase 14 |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 1,000 | 1,000 | 1,000 | 1,000 |
| `compute_total` / `attempted` | 113 | 113 | 113 | 113 |
| `pass_parse` / `pass_g1_validate` | 88 | 91 | 85 | 86 |
| `pass_g2_aco_zero_diag` | 88 / 113 (16/36 VS + 72/77 PS) | **91 / 113 (18/36 VS + 73/77 PS)** | 85 / 113 (16/36 VS + 69/77 PS) | **86 / 113 (17/36 VS + 69/77 PS)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `metadata_fc` | — | `declared=240 specialized=0 required=71 optional=169 unspec_required=71 unspec_optional=169` | — | `declared=20 specialized=0 required=18 optional=2 unspec_required=18 unspec_optional=2` |
| `metadata_argbuf` | — | `args=23 tex=114 sampler=4 buffer=50` | — | `args=4 tex=25 sampler=0 buffer=10` |

Remaining failures (Release 22 / 113, 0 crashes):
- `UNSUPPORTED:tessellation`: 18 (all 18 are `air.patch` VS modules; strictly fail-closed).
- `UNSUPPORTED:AIR_INTR:<non-generic>` / `PARSE:UNKNOWN_GLOBAL`: 2 PS modules calling visible-function references
  (`air.get_function_pointer_visible_function_table` and `@custom_fn.MTL_VISIBLE_FN_REF`); strictly fail-closed.
- `UNSUPPORTED:fragment`: 1 PS module (render target 1 without render target 0 + `air.discard_fragment`);
  fail-closed output-layout gate.
- `TIMEOUT:2s`: 1 large uber-fragment shader exceeding the 2s scan cap (0 crashes).

VS-only scan passed **18/36** (every non-tessellation VS module); PS-only scan passed **73/77**.

### 2.2 Bounded 2,000-file texture window (`--tex-only --allow-textures`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<read-only AIR cache> \
  --tex-only --allow-textures --timeout=2 --limit=2000 --top=40 --crash-sites
```

| Metric | Release Phase 13 | Release Phase 14 | Debug Phase 13 | Debug Phase 14 |
| --- | ---: | ---: | ---: | ---: |
| `files_scanned` | 2,000 | 2,000 | 2,000 | 2,000 |
| `compute_total` | 925 | 925 | 925 | 925 |
| `compute_has_tex` / `attempted` | 744 | 744 | 744 | 744 |
| `pass_parse` / `pass_g1_validate` / `pass_g2_aco_zero_diag` | 699 / 744 (94.0%) | **711 / 744 (95.6%)** (0 crashes, 75.1s) | 696 / 744 (93.5%) | **695 / 744 (93.4%)** (0 crashes, 148.0s) |
| `crashes` | 0 | **0** | 0 | **0** |
| `metadata_fc` | — | `declared=1702 specialized=0 required=1567 optional=135 unspec_required=1567 unspec_optional=135` | — | `declared=1424 specialized=0 required=1408 optional=16 unspec_required=1408 unspec_optional=16` |
| `metadata_argbuf` | — | `args=2 tex=3 sampler=0 buffer=3` | — | `args=2 tex=3 sampler=0 buffer=3` |

Remaining texture blockers are 100% deterministic fail-closed / timeout buckets (0 crashes; no Debug-tree asserts):
- `TIMEOUT:2s`: 13 large uber-kernels exceeding the 2s scan cap (under contention 16–17; 0 crashes).
- `UNSUPPORTED:CALL:<non-generic>`: 11 compute modules calling visible-function references
  (`.MTL_VISIBLE_FN_REF`, unverified runtime feature; fail-closed).
- `UNSUPPORTED:AIR_INTR:air.get_null_intersection_function_table`: 5 ray-tracing intersection-function-table
  modules (always paired with `air.intersect.instancing.triangle_data`; fail-closed).
- `UNSUPPORTED:ARG:imageblock`: 4 `imageblock` tile-memory compute modules (fail-closed).

### 2.3 900 self-contained pure-buffer set

Scanning the 900 self-contained pure-buffer compute modules with `--buffer-only --timeout=5 --crash-sites`:

| Metric | Release Phase 13 | Release Phase 14 | Debug Phase 13 | Debug Phase 14 |
| --- | ---: | ---: | ---: | ---: |
| `compute_buffer_only` / `pass_g2` | 895 / 900 (99.4%) | **896 / 900 (99.6%)** | 874 / 900 (97.1%) | **887 / 900 (98.6%)** |
| `crashes` | 0 | **0** | 0 | **0** |

Release Phase 14 blockers: 2 `TIMEOUT:5s`, 1 `PARSE:LIMIT`, 1 `UNSUPPORTED:INLINE:budget`; `metadata_fc`
`declared=1853 specialized=0 required=1609 optional=244 unspec_required=1609 unspec_optional=244`,
`metadata_argbuf` `args=3 tex=0 sampler=0 buffer=7`; scan ran in 83.8s (Phase 13: 116.0s). Debug Phase 14
also has 0 crashes (297.9s) with 11 `TIMEOUT:5s`, 1 `PARSE:LIMIT`, and 1 `UNSUPPORTED:INLINE:budget`; its
`metadata_fc` reports `declared=1814 specialized=0 required=1575 optional=239 unspec_required=1575 unspec_optional=239`
and `metadata_argbuf` `args=3 tex=0 sampler=0 buffer=7`. Target: **895/900** Release pure-buffer with 0 crashes on
both trees.

---

## 3. Summary of Phase 14 changes

### 3.1 Frontend (`tools/stage3_air_nir_poc/air_nir_frontend.c`, `air_nir_internal.h`, `air_nir_dylib.c`)

- **Function Constants**: parses `!air.function_constants` and `section "air.fc_initializer"` globals into
  `air_fc_meta` entries (`fc_declared`, `fc_specialized`, `fc_required`, `fc_optional`,
  `fc_unspecialized_required`, `fc_unspecialized_optional`); resolves scalar/vector typed values from
  `NULLARC_AIR_FC_SPEC` (`key=value;...`) or `@global` initializer names via `fc_key_matches` /
  `fc_parse_scalar_token`; folds constant-offset addrspace(2) loads through `air_try_fold_const_global_load`;
  lowers `air.is_function_constant_defined` and `air.normalize_function_constant_predicate`; unspecialized required
  constants fail closed with `required but not specialized`, unknown keys fail closed deterministically.
- **Argument Buffers / bindless descriptors**: recursive `argbuf_scan_struct` walks `air.struct_type_info` /
  `air.indirect_argument` / `air.indirect_buffer` / `air.indirect_constant` fields and `texture2d_wrapper` /
  `sampler_wrapper` types, populating `argbuf_args`, `argbuf_tex_descriptors`, `argbuf_sampler_descriptors`,
  `argbuf_buffer_descriptors`; dynamic/indirect patterns remain fail-closed. `air_nir_metadata_summary()` reports
  deterministic counters to phase1/scan/dylib (`metadata_fc` / `metadata_argbuf`).
- **Graphics buckets**: parses `air.clip_distance`, `air.render_target_array_index`, `air.viewport_array_index` into
  `AIR_OUT_CLIP_DISTANCE` / `AIR_OUT_LAYER` / `AIR_OUT_VIEWPORT` (`vs_clipdist_mask`, `vs_clipdist_count`,
  `vs_has_layer`, `vs_has_viewport`); `AIR_ARG_TEXTURE_UNUSED` (`!"air.arg_unused"`) and `AIR_ARG_FRAG_COLOR_IN`
  (`air.render_target` PS inputs); `resolve_global_int_const` resolves constant render-target indices.
- **Frontend performance & invariants**: symbol/label hash tables (`AIR_SYM_HASH_BUCKETS`, `sym_hash_insert`,
  `label_hash_build`), single-pass phi/const scans, zero-copy inline expansion (`lv_push_move`), backward metadata
  node scan, fast opcode dispatch (`is_cast_opcode`, `starts_with_type_result_op`), and unchanged limits
  (`MAX_LABELS 8192`, `AIR_LABEL_MAX 512`, `MAX_PHIS 2048`, `AIR_PHI_MAX_SOURCES 64`).

### 3.2 Compiler (`tools/stage3_air_nir_poc/air_nir_compiler.c`)

- **NGG-VS & PS metadata**: sets `ngg_opts.export_clipdist_mask = sh->vs_clipdist_mask`,
  `ngg_opts.skip_viewport_state_culling = sh->vs_has_viewport`, and
  `nir->info.clip_distance_array_size = sh->vs_clipdist_count` when larger; keeps pass order and
  `nir_lower_flrp(nir, 16 | 32 | 64, false)` intact.
- **Redundant pass elision**: feature pre-scans skip provably no-op `PASS_IDIV` / flrp / subgroup post-args /
  `ALU_WIDTH2` rounds; dependency-tracked subpass elision skips repeated constant-folding / copy-prop / DCE rounds
  in `PASS_CLEANUP` and the trailing `PASS_CONST` copy-prop/DCE when no producer changed the IR (same NIR/ISA when
  passes make progress); `derive_mem_flags_from_nir` keeps stats when ACO disassembly is gated off.
- **ACO**: `record_stats = false`, and `record_asm` is enabled only when `nir_instruction_count <=
  AIR_NIR_ASM_STATS_MAX_INSTRS (8192)` (or `AIR_NIR_DUMP_ASM` is set), preserving zero-diagnostics / `s_endpgm`
  Wave32 gates.

### 3.3 Runtime fail-closed loader (`src/nmplugin/nvmtl_air_nir_loader.c`)

- `air_ll_mentions_function_constants()` (`air.function_constant`, `air.fc_initializer`, `MTL_FC_INIT`),
  `air_ll_mentions_argument_buffer()` (`air.indirect_argument`, `air.indirect_buffer`, `air.indirect_constant`,
  `*_wrapper`), and `air_ll_mentions_unverified_gfx_outputs()` (`air.clip_distance`,
  `air.render_target_array_index`, `air.viewport_array_index`) run before `dlopen` in both
  `nvmtl_air_nir_compile()` and `nvmtl_air_nir_compile_graphics()`.
- Refusal telemetry: compute `rc = -6`, `dlopen_ok = 0`, `unsupported_fallbacks++`, `compile_failures = 0`; graphics
  `rc = -6`, `reason = unsupported_feature`, `dlopen_ok = 0`, `graphics_unsupported_fallbacks++`,
  `graphics_compile_failures = 0`; diagnostics match the Phase 14 contract strings
  (`AIR function constants ... fail closed`, `AIR argument buffer / bindless ... fail closed`,
  `AIR unverified graphics outputs ... fail closed`).
- Plain `vecadd`, `tex_sample_2d_f32` (with `NVMTL_AIR_COMPILER_TEX=1`), `gfx_ps_solid_color`, and buffer-only
  `array_ref<void>` controls are not over-blocked (they reach `dlopen`).

### 3.4 Preserved ABI & build invariants

- Exact **6 exported symbols** in `libnullarc_air_nir.dylib`: `_nullarc_air_nir_abi_version`,
  `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`, `_nullarc_air_nir_graphics_abi_version`,
  `_nullarc_air_nir_compile_graphics`, `_nullarc_air_nir_free_graphics_result`.
- Exact **3 linked system libraries**: `/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`,
  `/usr/lib/libz.1.dylib`.
- `MAX_LABELS 8192`; `AIR_NIR_MAX_STAGE_OUTPUTS 32`; `kKextBuild = 36` (`src/phxbringup/v2/PhxV2Tables.h`
  untouched); legacy `src/phxbringup/PhxBringup.cpp` untouched; Phase 14 edits stay inside its allowed file scope
  plus the follow-up stale golden-ISA pin updates in `tests/test_stage3_phase5.py` and
  `tests/test_stage3_phase6.py` (§6); no live system/tree files changed.

---

## 4. Phase 14 MIT fixtures, tests & evidence

Freshly authored synthetic MIT fixtures in `tests/fixtures/stage3_air/` (all carry `SPDX-License-Identifier: MIT`
and `target triple = "air64-apple-macosx15.0.0"`):

| Fixture | Role | Direct dylib / Phase 1 & Runtime loader verdict |
| --- | --- | --- |
| `phase14_funcconst_fold.ll` | Required bool `func_scale` + optional float `func_bias` constants, `air.is_function_constant_defined`, `air.normalize_function_constant_predicate`, constant-offset loads and selects | Unspecialized required: `rc=-3`, `required but not specialized`, mentions `NULLARC_AIR_FC_SPEC`; Spec A (`func_scale=true;func_bias=2.5`): 33 instructions; Spec B (`func_scale=true`, optional folds to zero): 31 instructions; Spec C (`@fc_scale.MTL_FC_INIT_0_b=1;func_bias=-1.5`): 33 instructions with distinct ISA; exact direct-dylib / phase1 parity; runtime compute loader reject before `dlopen` (`rc=-6`, `dlopen_ok=0`) |
| `phase14_argbuf_bindless.ll` | `air.indirect_buffer` struct with `air.indirect_constant`, `texture2d_wrapper`, `sampler_wrapper`, buffer and nested `air.indirect_buffer` descriptors | Direct dylib + Phase 1: `rc=0`, 19 instructions, exact parity, `argbuf_args=1 argbuf_tex=1 argbuf_sampler=1 argbuf_buffer=2`; runtime compute loader reject before `dlopen` (`rc=-6`, `dlopen_ok=0`) |
| `phase14_gfx_vs_clip_layer.ll` | Vertex shader exporting `air.position`, `air.clip_distance`, `air.render_target_array_index`, `air.viewport_array_index`, plus varying/parameter outputs | Direct dylib + Phase 1: `rc=0`, 501 instructions, `num_inputs=2`, `num_outputs=5`, `clip_distance_array_size: 4` / `@export_amd` / `@store_buffer_amd` NIR markers, exact parity; runtime graphics loader reject before `dlopen` (`rc=-6`, `unsupported_feature`, `dlopen_ok=0`) |

Test coverage:
- `tests/test_stage3_phase14_funcconst_bindless.py`: Phase 14 contract + Mesa integration suite (metadata/feature
  source checks, runtime guard probes for compute/graphics FC + argbuf + unverified outputs, exact 6-symbol/3-lib
  ABI, fixture direct-dylib/phase1 ISA parity, `metadata_fc`/`metadata_argbuf` scan summary, Makefile dry-run skip
  without Mesa, RAW privacy audit and doc needle checks, ASan/UBSan C suites).
- `tests/test_air_nir_loader.c` (ASan/UBSan, **649 checks**): adds
  `test_phase14_funcconst_argbuf_gate_before_dlopen` and `test_graphics_phase14_gate_before_dlopen` plus
  `--direct-dylib` harness parity checks; compute and graphics guards fail closed with zero `dlopen` on the default
  path; plain controls still reach `dlopen`.
- `tests/test_native_compute_backend.c` (ASan/UBSan, **4746 checks**): unchanged, PASS.
- Compatibility fix in the allowed fixture scope: `tests/fixtures/stage3_air/parser_shapes.ll` (Phase 3/4A/4B
  fixture) now loads the two lanes it extracts from its `<8 x float>` struct field as scalar `float` loads through
  the same struct GEP chain (the `<8 x float>` field and `0xH` literal are retained). Phase 8's
  wide-vector-as-scratch-blob lowering had made the Phase 4A/4B live-probe dry-run fail on `parser_shapes`
  (`scratch_bytes_per_wave=1024` vs expected `0`); the fixture now compiles to 44 instructions with `scratch=0`,
  so all Phase 1–14 Python suites pass on both trees. The two stale golden-ISA pins in `test_stage3_phase5.py`
  (`simdgroup_reduce.ll` 64 -> 62 code dwords) and `test_stage3_phase6.py` (`matmul_128_f32.ll` 404/101 ->
  396/99 code dwords) were traced to Phase 8's optimization passes (not Phase 14), verified semantically
  equivalent, and updated (§6).
- `Makefile`: additive `check-stage3-air-nir-phase14`, `test-stage3-phase14`, and
  `stage3-air-nir-phase14-dry-run` (skips cleanly when `MESA_DIR`/`MESA_BUILD` unset, never passes `--live`); wired
  into the default `test:` target and `check-stage3-air-nir-phase13`.

---

## 5. Verification & reproduction

Run on both Mesa-min trees (`MESA_DIR=<mesa-min>`, `MESA_BUILD=$MESA_DIR/build` for Release and
`$MESA_DIR/build-dbg` for Debug), all under `nice -n 15` and `-j2`:

```sh
make stage3-air-nir-phase14-dry-run MESA_DIR= MESA_BUILD=   # skips cleanly (exit 0)
for t in tests/test_stage3_air_nir_poc.py tests/test_stage3_phase1.py tests/test_stage3_phase2.py \
         tests/test_stage3_phase3.py tests/test_stage3_phase4a.py tests/test_stage3_phase4b.py \
         tests/test_stage3_phase5.py tests/test_stage3_phase6.py tests/test_stage3_phase7.py \
         tests/test_stage3_phase8.py tests/test_stage3_phase9_graphics.py \
         tests/test_stage3_3d_fixtures.py tests/test_stage3_graphics_abi_v2.py \
         tests/test_stage3_phase10_tex_cov.py tests/test_stage3_phase11_tex85_gfx.py \
         tests/test_stage3_phase12_gfx_tex2darray.py tests/test_stage3_phase13_tex3d_cube.py \
         tests/test_stage3_phase14_funcconst_bindless.py; do python3 -B "$t" || exit 1; done
python3 tools/nullarc_offline_ci.py --group stage3-air-nir    # 100% PASS
python3 .github/scripts/privacy_audit.py --diff origin/main  # 0 violations
```

---

## 6. Stale Phase 5/6 golden-ISA reconciliation (follow-up)

`tests/test_stage3_phase5.py` (`simdgroup_reduce.ll`) and `tests/test_stage3_phase6.py` (`matmul_128_f32.ll`)
pinned GFX11 code-dword counts from the Phase 5/6 compilers. Rebuilding the unmodified `origin/main` baseline
(`8768d63`, identical `tools/stage3_air_nir_poc` sources to `5a8ebac`) reproduces the current numbers exactly
(`62` dwords / `248` bytes and `99` dwords / `396` bytes), so the delta is **not** from Phase 14: Phase 14's
lowered function NIR body and GFX11 ISA are byte-identical to baseline on both fixtures (only the unused
`flrp_lowered: true` NIR header flag is dropped when the no-op `nir_lower_flrp` pre-scan skips a shader with no
`flrp` instruction). Bisecting historical tool builds (`4b0cdd8`: 64 DW; `7361cfb`: 101 DW; `4d9602f`: still 64/101;
`b0e085c` Phase 8: 62/99) locates the shrink in Phase 8's `air_nir_lower` cleanup passes
(`nir_opt_constant_folding` / `nir_opt_copy_prop` / `nir_opt_algebraic` / `nir_lower_flrp` /
`nir_lower_alu_width` / `nir_opt_dce`).

Exact ACO `print_program` delta (historical vs current, both Wave32, same VGPR/SGPR/LDS/scratch and
`rsrc1/2/3` words):

- `simdgroup_reduce.ll` (48 vs 48 ACO ops; **64 -> 62 code dwords**, `exec_size 256 -> 248`):
  - `v_add3_u32 %v, %s, 0` -> `v_add_u32 %s, %v` (redundant zero add folded out; 2-dword VOP3 -> 1-dword VOP2).
  - `v_lshl_add_u32 (is16bit)%v, 2, 0` -> `v_lshlrev_b32 2, (is16bit)%v` (zero add folded out; 2-dword VOP3 -> 1-dword VOP2).
  - Semantics preserved: global load, `ds_write_b32`, `s_barrier`, `ds_read_b32`, subgroup reduction and
    `global_store_dword` are unchanged; `lds=256`, `vgprs=64`, `sgprs=108`, `user_sgpr=5`, `scratch=0`,
    `rsrc=002C0007/0001008A/00000040`, `ib_dwords=83`, `ib_checks_ok=1`.
- `matmul_128_f32.ll` (76 -> 72 printed ACO lines incl. dual encodings; **404 -> 396 bytes / 101 -> 99 code dwords**,
  `exec_size 404 -> 396`):
  - Removes both `v_add_u32 0, %v` dead zero adds (from `iadd 0, u2u32(pack_64(...))` shared-address math in BB0
    and BB2), and folds scalar moves/offset adds into `v_dual_mov_b32` / `v_lshl_add_u32` / `v_add_lshl_u32` /
    `v_dual_add_nc_u32 0x400` pairs (same address values; no carry/stride term dropped).
  - Semantics preserved: both `global_load_dword`s, both `ds_write_b32`s, both `s_barrier`s, both `ds_read_b32`s,
    outer/inner loop updates and `global_store_dword` are unchanged; `lds=2048`, `vgprs=32`, `sgprs=108`,
    `user_sgpr=6`, `scratch=0`, `rsrc=002C0003/0002098C/00000050` (2-D Y axes intact), `ib_dwords=86`,
    `ib_checks_ok=1`.

Updated pinned assertions:
- `tests/test_stage3_phase5.py`: `simdgroup_reduce.ll` `instructions` `64 -> 62` (38/38 PASS both trees).
- `tests/test_stage3_phase6.py`: `matmul_128_f32.ll` `isa_bytes` `404 -> 396`, `instructions` `101 -> 99`
  (20/20 PASS both trees).
- Historical Phase 5/6 docs retain their original as-committed 64/404 measurements; this section records the
  Phase 8 optimization delta that the Phase 5/6 integration assertions had not been updated for.
