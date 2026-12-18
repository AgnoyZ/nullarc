# Stage 3 Phase 8 — zero-crash ACO hardening, > 70% pure-buffer coverage & opt-in 2D texture widening

**Status: Phase 8 complete.** All **57 Mesa `build-dbg` ACO crashes** and **17 release `build` ACO crashes** from Phase 7 have been eliminated (**0 crashes** on both trees across the full 1,196 pure-buffer corpus, and **0 crashes** across the bounded opt-in 2D texture scan). Pure-buffer coverage on the 12,372-module read-only AIR cache rose from **710 → 858 / 1,196 (59.4% → 71.7%, +12.3 pp)** on Mesa `build-dbg` and **746 → 891 / 1,196 (62.4% → 74.5%, +12.1 pp)** on Mesa `build` (release). On a bounded 2,000-file window of the same cache with opt-in 2D textures (`--tex-only --allow-textures --timeout=2`), **492 / 744 (66.1%)** texture compute modules compiled cleanly through G1/G2 Wave32 with **0 crashes**, while the standard `libnullarc_air_nir.dylib` v1 C ABI remains strictly fail-closed on texture kernels by default.

Date: 2026-12-18.
Branch: `AgnoyZ/stage3-air-nir-phase8` (Item 121).

No live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no `--live` probe was run. All new fixtures are hand-written MIT synthetic IR with zero proprietary symbols or private cache paths.

---

## 1. Result summary

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Pure-buffer coverage (`build-dbg`)** | re-scan 12,372-module AIR cache (`--buffer-only --timeout=2`) | **710 → 858 / 1,196 (71.7%, +12.3 pp)** | **PASS** |
| **Pure-buffer coverage (`build`, release)** | re-scan 12,372-module AIR cache (`--buffer-only --timeout=2`) | **746 → 891 / 1,196 (74.5%, +12.1 pp)** | **PASS** |
| **Compiler / ACO crashes (pure-buffer)** | eliminate all 57 debug / 17 release `CRASH[aco]` | **0 crashes** on `build-dbg`, **0 crashes** on `build` | **PASS** |
| **Opt-in 2D texture scan (`build`, release)** | bounded `--tex-only --allow-textures --timeout=2 --limit=2000` | **492 / 744 (66.1%)**, **0 crashes** (44.9s) | **PASS** |
| **Phase 6 + Phase 7 + Phase 8 MIT fixtures** | 4 Phase 6 + 5 Phase 7 + 2 Phase 8 fixtures through G1/G2 Wave32 | **11/11 PASS** on both `build-dbg` and `build`, zero ACO diagnostics | **PASS** |
| **2D texture fail-closed default** | standard dylib rejects texture kernels | **PASS** (default dylib & harness return negative status; opt-in compiles cleanly) | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` 3 symbols; `otool -L` system runtime only | 3 symbols (`_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`); `libc++`, `libSystem`, `libz` only | **PASS** |
| **Privacy** | strict RAW-text audit + `.github/scripts/privacy_audit.py --diff origin/main` | **0 violations** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; host-only | **PASS** |

---

## 2. Corpus scan measurements (12,372-module read-only AIR cache)

### 2.1 Pure-buffer compute corpus (`Phase 7 → Phase 8`)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --buffer-only --timeout=2 --top=35 --crash-sites
```

| Metric | Phase 7 (`build-dbg`) | Phase 8 (`build-dbg`) | Phase 7 (`build`, release) | Phase 8 (`build`, release) |
| --- | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` (buffer-only) | 710 | **858** | 750 | **891** |
| `pass_g1_validate` (buffer-only) | 710 | **858** | 750 | **891** |
| `pass_g2_aco_zero_diag` (buffer-only) | 710 (59.4%) | **858 (71.7%)** | 746 (62.4%) | **891 (74.5%)** |
| `crashes` (buffer-only) | 57 | **0** | 17 | **0** |
| `TIMEOUT:2s` (per-module cap) | n/a | 40 | n/a | 8 |
| `scan_seconds` | — | 339.3s | — | 212.1s |

Note: Under `--timeout=2`, 40 very large modules on unoptimized `build-dbg` (and 8 on optimized release `build`) hit the 2-second per-module wall-clock cap cleanly (`SIGALRM` -> `TIMEOUT:2s`) rather than crashing. Every non-timed-out module either passed G2 ACO with zero diagnostics or failed closed with a clean error code.

### 2.2 Top remaining pure-buffer blockers (Phase 8, `build` release)

| Blocker | Count | Share of 1,196 | Category |
| --- | ---: | ---: | --- |
| `UNSUPPORTED:CALL:<non-generic>` | 205 | 17.1% | external declarations (visible function refs, uninlined external helpers) |
| `UNSUPPORTED:CALL:llvm.agx3.*` | 57 | 4.8% | Apple-GPU-specific `agx3` edgecheck / emask intrinsics |
| `UNSUPPORTED:INLINE:budget` | 16 | 1.3% | helper expansions above the line budget |
| `TIMEOUT:2s` | 8 | 0.7% | per-module 2s wall-clock cap on release |
| `PARSE:LIMIT` | 7 | 0.6% | parser table capacity bounds |
| `PARSE:vector` / `PARSE:a` / `PARSE:UNKNOWN_GLOBAL` | 9 | 0.8% | remaining complex constant/global forms |
| `UNSUPPORTED:AIR_INTR:air.convert.f.v16*` | 2 | 0.2% | 16-wide vector BF16/FP16 conversion intrinsics |

### 2.3 Bounded opt-in 2D texture scan (`build`, release)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --tex-only --allow-textures --timeout=2 --limit=2000 --top=25 --crash-sites
```

| Metric | Phase 8 (`build`, release, 2,000-file window) |
| --- | ---: |
| `files_scanned` | 2,000 (of 12,372) |
| `non_compute` | 1,075 |
| `compute_total` | 925 |
| `compute_has_tex` (`attempted`) | 744 |
| `pass_parse` | **492 (66.1%)** |
| `pass_g1_validate` | **492 (66.1%)** |
| `pass_g2_aco_zero_diag` | **492 (66.1%)** |
| `crashes` | **0** |
| `TIMEOUT:2s` | 1 (0.1%) |
| `scan_seconds` | 44.9s |

Top remaining blockers in the 744-module texture window: non-2D texture/resource kinds failing closed (`NO_KERNEL:no-air.kernel` 163 / 21.9%, `UNSUPPORTED:ARG:imageblock` 4 / 0.5%), `air.get_read_sampler` (35 / 4.7%), recursive helpers (`UNSUPPORTED:INLINE:recursive` 28 / 3.8%), and 2D gather intrinsics (`air.gather_texture_2d.*` / `air.gather_depth_2d.*`, 16 / 2.2%).

---

## 3. Summary of Phase 8 changes

### 3.1 Zero-crash Mesa ACO hardening (`air_nir_compiler.c`)

1. **1-bit boolean integer casts** (`lower_fcanonicalize`): rewrites scalar and vector `u2uN(b1)` to `nir_b2iN` and `i2iN(b1)` to `nir_bcsel(src, -1, 0)`, preventing ACO `p_extract` assertions requiring 8/16-bit sources.
2. **Post-subgroup intrinsics-to-args pass** (`PASS_SUBGROUP`): re-runs `ac_nir_lower_intrinsics_to_args` after `nir_lower_subgroups` so newly synthesized `load_subgroup_invocation` ops lower to `mbcnt_amd` before ACO instruction selection.
3. **GFX11 memory access alignment splitting** (`PASS_SHARED`): runs `ac_nir_lower_mem_access_bit_sizes(nir, GFX11, false)` to split unaligned/oversized shared, global, and scratch memory ops that previously hit `visit_load_shared` alignment assertions.
4. **`flrp` + late algebraic lowering & vector `ineg` backstop** (`PASS_CONST`, `lower_fcanonicalize`): adds `nir_lower_flrp(nir, 16 | 32 | 64, false)` and `nir_opt_algebraic_late(nir)`, and extends the `nir_op_ineg` -> `isub(0, a)` backstop to packed vectors (e.g. `16x2`).

### 3.2 Front-end & scanner widenings (`air_nir_frontend.c`, `air_nir_scan.c`)

- **BF16 (`bfloat`) support**: `0xR...` bfloat hex literals, `bf16_to_f32` / `f32_to_bf16` (RTE rounding) emulation for `air.convert.*bf16*`, `fpext`/`fptrunc`, arithmetic, and comparisons.
- **Subgroup, quad, coherent & pack/unpack intrinsics**: `air.simd_broadcast_first`, `air.simd_ballot`, `air.simd_any`, `air.simd_all`, `air.quad_shuffle_rotate_{up,down}`, `air.load.device_coherent`, `air.store.device_coherent`, `air.{pack,unpack}.{unorm,snorm}{4x8,2x16}`, `llvm.ctpop.*`, `llvm.fshl.*`, `llvm.fshr.*`, optional function-constant predicates (`air.is_function_constant_defined`, `air.normalize_function_constant_predicate`), `air.get_num_mip_levels_texture_2d`, and 8x8 simdgroup matrix / async copy lowering.
- **Scanner controls** (`air_nir_scan.c`): adds `--tex-only`, `--allow-textures`, and `--timeout=SEC` (forked child `alarm(SEC)` reporting `TIMEOUT:<N>s` cleanly).

---

## 4. Phase 8 MIT fixtures & ABI verification

All 11 MIT fixtures (4 Phase 6 + 5 Phase 7 + 2 Phase 8) compile cleanly through G1 validation and G2 ACO Wave32 (zero diagnostics) on both `build-dbg` and `build`:

| Fixture | Shape | tg | ISA bytes | insn | VGPR | SGPR | USER_SGPR | RSRC1/2/3 | Mode |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| `phase8_bf16_pack_simd.ll` | BF16 `0xR3F80` + `air.convert` + `pack/unpack.unorm4x8` + `simd_{broadcast_first,ballot}` | 64×1×1 | 416 | 104 | 16 | 108 | 4 | `202C0001/00000088/00000050` | default + dylib |
| `phase8_coherent_bool_quad.ll` | `air.{load,store}.device_coherent` + `quad_shuffle_rotate_down` + `ctpop`/`fshl` + `sext`/`zext i1` | 64×1×1 | 244 | 61 | 16 | 108 | 4 | `202C0001/00000088/00000040` | default + dylib |

Verified `libnullarc_air_nir.dylib` ABI on both `build-dbg` and `build`:
- `nm -gU`: exact 3 exported symbols (`_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`).
- `otool -L`: exact 3 system libraries (`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib`).
- Default fail-closed texture contract: `tex_copy_2d_f32.ll` and `tex_sample_2d_f32.ll` fail closed (`rc=-4`) by default on both `libnullarc_air_nir.dylib` and `air_nir_phase1`, and compile cleanly with opt-in (`--allow-textures` / `NULLARC_AIR_NIR_ENABLE_TEXTURES=1`).

---

## 5. Reproducing

```sh
# No-Mesa offline contract + RAW privacy audit (wired into `make test`)
nice -n 15 make check-stage3-air-nir-phase8
nice -n 15 make test-stage3-phase8

# Full Mesa integration (run against both build-dbg and build)
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg   # then $MESA_DIR/build
nice -n 15 make stage3-air-nir-phase8-dry-run

# Read-only real AIR cache scans
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --buffer-only --timeout=2 --top=35 --crash-sites
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --tex-only --allow-textures --timeout=2 --limit=2000 --top=25 --crash-sites
```
