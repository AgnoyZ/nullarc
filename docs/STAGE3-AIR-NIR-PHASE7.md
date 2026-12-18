# Stage 3 Phase 7 — pure-buffer coverage push (>= 50% release) and opt-in 2D texture/atomic frontend

**Status: Phase 7 complete.** Pure-buffer coverage on the 12,372-module read-only AIR cache rose from **399 → 710 / 1,196 (33.4% → 59.4%, +26.0 pp)** on Mesa `build-dbg` and **457 → 746 / 1,196 (38.2% → 62.4%, +24.2 pp)** on Mesa `build` (release), clearing the **>= 50% release** target with **0 parse/G1 front-end crashes**. In parallel, opt-in 2D compute texture & sampler lowering (`air.read_texture_2d`, `air.write_texture_2d`, `air.sample_texture_2d`, `air.get_width_texture_2d`, `air.get_height_texture_2d`) is implemented against RADV GFX11 Set-0 `T#`/`S#` descriptor layouts while keeping the standard `libnullarc_air_nir.dylib` v1 C ABI strictly backward compatible and fail-closed on texture kernels by default.

Date: 2026-12-18.
Branch: `AgnoyZ/stage3-air-nir-phase7`, based on `origin/main` `72e9d17`.

No live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no `--live` probe was run. All new fixtures are hand-written MIT synthetic IR with zero proprietary symbols or private cache paths.

---

## 1. Result summary

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Pure-buffer coverage (`build-dbg`)** | re-scan 12,372-module AIR cache | **399 → 710 / 1,196 (59.4%)** | **PASS** |
| **Pure-buffer coverage (`build`, release)** | target **>= 50%** (600 / 1,196) | **457 → 746 / 1,196 (62.4%)** | **PASS** |
| **Parse / G1 crashes** | 0 parse/G1 front-end crashes | **0 parse/G1 crashes** on both trees (all remaining signals are `CRASH[aco]`) | **PASS** |
| **Phase 6 + Phase 7 MIT fixtures** | 4 E2E + 5 Phase 7 fixtures through G1/G2 Wave32 | **9/9 PASS** on both `build-dbg` and `build`, zero ACO diagnostics | **PASS** |
| **2D texture fail-closed default** | standard dylib rejects texture kernels | **PASS** (default dylib returns negative status + falls back; opt-in compiles cleanly) | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` 3 symbols; `otool -L` system runtime only | 3 symbols (`_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`); `libc++`, `libSystem`, `libz` only | **PASS** |
| **Privacy** | strict RAW-text audit (comments & prose included) | **PASS** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; host-only | **PASS** |

---

## 2. Deliverable 1 — pure-buffer coverage push (`air_nir_frontend.c`, `air_nir_compiler.c`)

### 2.1 Before → After coverage (12,372-module read-only AIR cache)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --buffer-only --top=35 --crash-sites
```

| Metric | Phase 6 (`build-dbg`) | Phase 7 (`build-dbg`) | Phase 6 (`build`, release) | Phase 7 (`build`, release) |
| --- | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` (buffer-only) | 399 | **710** | 457 | **750** |
| `pass_g1_validate` (buffer-only) | 399 | **710** | 457 | **750** |
| `pass_g2_aco_zero_diag` (buffer-only) | 399 (33.4%) | **710 (59.4%)** | 457 (38.2%) | **746 (62.4%)** |
| `crashes` (buffer-only) | 67 | **57** | 9 | **17** |

### 2.2 Crash statement

There are **0 parse/G1 front-end crashes** on both `build-dbg` and `build`. Every remaining crash reported by `--crash-sites` is inside Mesa ACO (`CRASH[aco]`): on `build-dbg` the 57 crashes (down from 67 despite +311 newly compiling modules) are ACO IR validation / selection assertions (`aco_interface.cpp:28`, `aco_select_nir_alu.cpp`, `aco_select_nir_intrinsics.cpp`), and on `build` (release) all 17 crashes are `CRASH[aco]`. Fixing same-width integer conversions (`u2uN`/`i2iN` identity fold in `lower_fcanonicalize`) completely eliminated the 48-module `aco_isel_helpers.cpp:279 (src_bits < 32)` crash bucket from Phase 6.

### 2.3 General front-end & compiler improvements

1. **Module-scope `addrspace(2) constant` globals** (`parse_const_init_bytes`, `register_globals`): parses scalar, vector, multi-dimensional array, struct, `splat`, and `zeroinitializer` constant initializers (bounded by `AIR_CONST_GLOBAL_MAX_BYTES = 4096`) and materialises referenced LUTs into private scratch in the entry block so both static and dynamic indexed GEPs compile cleanly while keeping ISA terminators (`s_endpgm`) unchanged. Unspecialized `external` / `externally_initialized` function constants continue to fail closed cleanly.
2. **Global and threadgroup atomics** (`AIR_INTR_ATOMIC_GLOBAL`, `AIR_INTR_ATOMIC_LOCAL`, `AIR_INTR_ATOMIC_FENCE`): lowers `air.atomic.{global,local}.{load,store,xchg,cmpxchg,add,sub,min,max,and,or,xor}` (and `fetch_*` spellings) across signed/unsigned 32/64-bit integers and 32-bit floats via `nir_global_atomic`, `nir_global_atomic_swap`, `nir_shared_atomic`, `nir_shared_atomic_swap`, and coherent/atomic loads/stores; raises AIR intrinsic operand list cap from 4 to 12 to accept the 5-7 operand atomic signatures.
3. **Trig & pure math family**:
   - `air.cospi` / `air.sinpi` / `air.tanpi` (and `fast_*`): lowered directly via `nir_fcos_normalized_2_pi(x * 0.5)` and `nir_fsin_normalized_2_pi(x * 0.5)`.
   - `nir_normalize_sin_cos(nir)` added to `PASS_CONST` in `air_nir_compiler.c` so `nir_op_fsin`/`nir_op_fcos` (`air.sin`, `air.cos`, `air.tan`) lower to GFX11-supported `fsin_normalized_2_pi`/`fcos_normalized_2_pi`.
   - Added `air.pow`/`air.fast_pow`, `air.mix`/`air.fast_mix`, `air.fract`/`air.fast_fract`, `air.fmax3`/`air.fmin3`, `air.ctz`/`air.clz`/`air.popcount`, `air.mul_hi`, and 1-bit (`i1`) boolean `air.convert` pairs.
4. **Quad subgroup ops** (`AIR_INTR_QUAD_BROADCAST`, `AIR_INTR_QUAD_SHUFFLE`, `AIR_INTR_QUAD_SHUFFLE_XOR`, `AIR_INTR_QUAD_SHUFFLE_UP/DOWN`): lowered to `nir_quad_broadcast` and `nir_quad_swap_{horizontal,vertical,diagonal}`, with `lower_quad_broadcast_dynamic` + `lower_quad_broadcast_dynamic_to_const` enabled in `PASS_SUBGROUP`.
5. **Compute system-value metadata**: added `air.thread_index_in_threadgroup`, `air.thread_index_in_simdgroup`, `air.simdgroup_index_in_threadgroup`, `air.threads_per_simdgroup`, `air.simdgroups_per_threadgroup`, `air.threadgroups_per_grid`, and `air.threads_per_grid` (fixing misclassified `uint3` sysvals that previously fell into the 32-bit scalar bucket and caused `bitcast 32 -> 96` errors).
6. **Parser & CFG robustness**:
   - Implicit unnamed numeric entry block label (`%K` where `K` is the count of unnamed kernel parameters), clearing the 47-module `phi names unknown predecessor` bucket.
   - Interleaved `call` prefix modifiers (`tail call fast fastcc`, `zeroext`, `signext`, `noundef`, etc.) in both `parse_helper_call` and `emit_call_instr`, clearing the 112-module `call without '@'` false-positive bucket.
   - Inline typed vector literals (`<4 x i32> <i32 poison, i32 0, ...>`), `splat(...)` inside phi constant sources, `bfloat` in `at_type`, IEEE-754 double-encoded 64-bit hex float literals in bare operands, and bounded table raises (`MAX_PHIS 2048→4096`, `MAX_MODULE_FNS 512→1024`).

### 2.4 Top remaining pure-buffer blockers (After, `build` release)

| Blocker | Count | Share of 1,196 | Category |
| --- | ---: | ---: | --- |
| `UNSUPPORTED:CALL:<non-generic>` | 197 | 16.5% | external declarations (`MTL_VISIBLE_FN_REF`, cooperative tensor helpers) |
| `UNSUPPORTED:INLINE:budget` | 52 | 4.3% | helper expansions above the 65,536-line budget |
| `PARSE:UNKNOWN_GLOBAL` | 43 | 3.6% | unspecialized `externally_initialized` function constants / >4 KB tables |
| `PARSE:OPERAND` | 39 | 3.3% | bfloat literals (`0xR...` in bare contexts) & constant expressions |
| `CRASH:signal` | 17 | 1.4% | Mesa ACO backend assertions (`CRASH[aco]` only) |
| `UNSUPPORTED:AIR_INTR:air.convert.*bf16*` | 22 | 1.8% | bfloat16 conversion intrinsics |
| `UNSUPPORTED:CALL:llvm.agx3.*` | 17 | 1.4% | Apple-GPU-specific `agx3` intrinsics |

---

## 3. Deliverable 2 — 2D texture/sampler AIR frontend (opt-in, fail-closed default)

### 3.1 Supported AIR metadata & intrinsics

- **Kernel metadata**: `air.texture` (`texture2d<T, access::{read,sample,write,read_write}>`) tracked with distinct binding access (`AIR_TEX_ACCESS_READ` for `SAMPLED_IMAGE` vs `AIR_TEX_ACCESS_WRITE` for `STORAGE_IMAGE`) and `air.sampler` (`SAMPLER`). Non-2D texture kinds (`texture2d_array`, `texture3d`, `texturecube`, `texture1d`, `array_ref`, `imageblock`) fail closed with `AIR_NIR_ERR_UNSUPPORTED`.
- **Core 2D intrinsics**:
  - `air.read_texture_2d.*`: lowered to `nir_bindless_image_load` (`GLSL_SAMPLER_DIM_2D`) reading the 8-dword `T#` via SMEM (`ACCESS_SMEM_AMD`). Handles both direct vector returns and AIR `{ <4 x T>, i8 }` sparse-status aggregate returns.
  - `air.write_texture_2d.*`: lowered to `nir_bindless_image_store` (`GLSL_SAMPLER_DIM_2D`) writing against the 8-dword `T#`.
  - `air.sample_texture_2d.*`: lowered to `nir_texop_txl` (explicit LOD, default `0.0` in compute) using bindless `T#` (8 dwords) and `S#` (4 dwords) loaded via SMEM.
  - `air.get_width_texture_2d` / `air.get_height_texture_2d`: extracts GFX11 `T#` width (`T#[1][31:30] | T#[2][11:0] << 2`, +1) and height (`T#[2][27:14]`, +1) with `BASE_LEVEL` (`T#[3][4:0]`) + `lod` minification (matching Mesa `ac_nir_lower_resinfo.c`).

### 3.2 Set-0 descriptor layout contract for Native Compute P2 integration

When a kernel declares any `AIR_ARG_TEXTURE_2D` or `AIR_ARG_SAMPLER` argument (and opt-in texture compilation is enabled):

- One 2-word `AC_ARG_SGPR` (`desc_table_arg`) is allocated in `USER_DATA` carrying the 64-bit GPUVA of the Set-0 descriptor table BO (32-byte stride per descriptor slot in `!air.kernel` metadata order of texture/sampler arguments).
- Each 2D texture slot holds an 8-dword (32-byte) GFX11 `T#` image resource descriptor at `desc_table_va + slot * 32` (`s_load_dwordx8`).
- Each sampler slot holds a 4-dword (16-byte) GFX11 `S#` sampler state descriptor at `desc_table_va + slot * 32` (`s_load_dwordx4`, zero-padded to 32-byte slot stride).
- `RSRC2` encodes `USER_SGPR`, `TGID_X/Y_EN`, and `TIDIG_COMP_CNT` identically to buffer-only kernels.

### 3.3 Fail-closed default contract

- `libnullarc_air_nir.dylib` keeps the v1 C ABI (`src/nmplugin/nvmtl_air_nir_abi.h`) byte-for-byte compatible (`opts->flags == 0`, exact 3 exported symbols).
- By default (`opts->flags == 0`, no opt-in), both `air_nir_compile_text` and `nullarc_air_nir_compile` **fail closed** on any kernel declaring `air.texture` or `air.sampler` metadata or calling a 2D texture intrinsic, so existing `NVMTLDriver` callers fall back cleanly to SPIR-V/RADV until P2 wires Set-0 `T#`/`S#` dispatch.
- Test harnesses opt in explicitly via `AIR_NIR_OPT_ALLOW_TEXTURES` (`air_nir_phase1 --allow-textures`) or `NULLARC_AIR_NIR_ENABLE_TEXTURES=1` (test-mode dylib verification).

---

## 4. Phase 7 fixtures & verification

All five new MIT fixtures under `tests/fixtures/stage3_air/` compile cleanly through G1 validation and G2 ACO Wave32 (zero diagnostics) on both `build-dbg` and `build`:

| Fixture | Shape | tg | ISA bytes | insn | VGPR | SGPR | USER_SGPR | RSRC1/2/3 | Mode |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| `const_global_f32.ll` | `addrspace(2) constant [8 x float]` LUT | 64×1×1 | 228 | 57 | 16 | 108 | 4 | `202C0001/00000089/00000040` | default + dylib |
| `atomic_hist_u32.ll` | `air.atomic.global.{fetch_add,load,store}` | 64×1×1 | 148 | 37 | 16 | 108 | 6 | `202C0001/0000008C/00000030` | default + dylib |
| `quad_cospi_f32.ll` | `air.{cospi,sinpi}.f32` + `air.quad_{broadcast,shuffle_xor}` | 64×1×1 | 200 | 50 | 16 | 108 | 4 | `202C0001/00000088/00000040` | default + dylib |
| `tex_copy_2d_f32.ll` | `air.{get_width,get_height,read,write}_texture_2d` | 8×8×1 | 252 | 63 | 16 | 108 | 2 | `202C0001/00000985/00000040` | opt-in (fail-closed by default) |
| `tex_sample_2d_f32.ll` | `air.sample_texture_2d` (`T#`+`S#`) + `air.write_texture_2d` | 8×8×1 | 200 | 50 | 16 | 108 | 2 | `202C0001/00000985/00000040` | opt-in (fail-closed by default) |

All four Phase 6 E2E fixtures (`vecadd_f32.ll`, `scale_bias_f32.ll`, `accum_f32.ll`, `matmul_128_f32.ll`) continue to match their exact Phase 6 ISA/RSRC/PM4 signatures.

---

## 5. Reproducing

```sh
# No-Mesa offline contract + RAW privacy audit (always runs in `make test`)
nice -n 15 make check-stage3-air-nir-phase7

# Full Mesa integration (run against both build-dbg and build)
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg   # then $MESA_DIR/build
nice -n 15 make stage3-air-nir-phase7-dry-run

# Read-only real AIR cache scan
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --buffer-only --top=35 --crash-sites
```
