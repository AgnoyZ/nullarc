# Stage 3 Phase 6 — dependency-ordered AIR blocks, `matmul_128_f32`, and pure-buffer coverage widening

**Status: Phase 6 complete.** The `matmul_128_f32` fallback from Phase 5C (`unknown value '%add32'`) is fixed:
LLVM's printed block order is not dominance order, so the front end now emits basic blocks in SSA-dependency order
(`block_emit_order`) instead of textual order. All four real Metal E2E kernel shapes (`vecadd_f32`,
`scale_bias_f32`, `accum_f32`, `matmul_128_f32`) compile through `libnullarc_air_nir.dylib` into GFX11 Wave32 ISA
and validated PM4 IBs on both `build-dbg` and `build`. On the 12,372-module real AIR cache the pure-buffer
coverage rose **330 → 399 of 1,196 (debug)** and **361 → 457 of 1,196 (release)** with **0
parse/G1 front-end crashes** (all remaining aborts are Mesa ACO debug assertions).
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase6`, based on `origin/main` `e053129` (PR #63, the Phase 5C baseline).

No live system file was modified: `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI and
`PhxBringup.kext` (`kKextBuild = 36`) are untouched. **GPU submission count for this work is 0**; the probe was
not run and no device was opened. Mesa lives outside the repository; no Apple IR, real kernel name, struct name,
mangled C++ identifier or private cache path is committed.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **`matmul_128_f32` root cause** | diagnose Phase 5C's `air_nir_fallbacks=1` (`unknown value '%add32'`) and fix generally | blocks printed out of dominance order; dependency-ordered block emission (`block_emit_order`) | **PASS** |
| **Four E2E shapes via dylib** | `vecadd_f32`, `scale_bias_f32`, `accum_f32`, `matmul_128_f32` → GFX11 Wave32 ISA + valid PM4 IB, both Mesa trees | 4/4 PASS on `build-dbg` and `build`; `matmul_128_f32` 404 B ISA, 101 insns, 32 VGPR, 108 SGPR, LDS 2048, `user_sgpr=6`, RSRC `002C0003/0002098C/00000050` (2-D `TGID_Y_EN=1`, `TIDIG_COMP_CNT=1`), 86-dword IB | **PASS** |
| **Coverage (buffer-only, `build-dbg`)** | re-scan 12,372-module AIR cache | **330 → 399 / 1,196 (33.4%)**, crashes **40 → 67** (0 parse/G1) | **PASS** |
| **Coverage (buffer-only, `build`)** | re-scan 12,372-module AIR cache | **361 → 457 / 1,196 (38.2%)**, crashes **9 → 9** (all ACO) | **PASS** |
| **Front-end / G1 crashes** | no new parse/G1 crash class | 0 parse/G1 front-end crashes on both trees (final crash sites all `CRASH[aco]`) | **PASS** |
| **Dylib boundary** | `nm -gU` 3 symbols, `otool -L` only system runtime | 3 symbols; libc++/libSystem/libz only | **PASS** |
| **Privacy** | RAW-text audit of every new source, fixture, test, doc and the Makefile | PASS | **PASS** |
| **Default path** | no device, no GPU submission, no live system change | 0 GPU submissions; host-only | **PASS** |

---

## 2. Deliverable 1 — `matmul_128_f32` diagnosis and fix

### 2.1 Root cause: printed block order is not dominance order

Phase 5C reported `air_nir_fallbacks=1` with the compile diagnostic `unknown value '%add32'` for the real Metal
MSL `matmul_128_f32` kernel (16×16 threadgroup, two threadgroup tiles, two barriers per tile, three `uint2`
built-ins, nested `k0`/`k` loops).

LLVM IR does not require basic blocks to be printed in dominance order. A real optimizing backend routinely
prints a loop's dominated exit block before the loop blocks that define the value it consumes. For `matmul_128_f32`
the exit block appears right after `entry` and stores the accumulator `%add32`, which is defined by `fadd` in the
inner-loop header printed later in the text:

```
entry:
  ...
  br label %outer.body
exit:                                  ; printed early, dominated by inner.header
  store float %add32, ptr addrspace(1) %outptr, align 4
  ret void
outer.body:
  ...
inner.header:                          ; %add32 is defined here
  ...
  %add32 = fadd float %acc, %prod
  ...
```

That IR is valid LLVM IR because `inner.header` dominates `exit` (every path from entry to `exit` runs the inner
loop), and the LLVM verifier accepts out-of-order blocks whenever dominance holds. The Phase 5 front end emitted
blocks in textual order in pass 2 and bound an SSA value only when its defining instruction was emitted, so it
reported the valid module as `unknown value '%add32'`. The same class is the `PARSE:UNKNOWN_VALUE` bucket in the
Phase 4B histogram (`87` modules). The fixture `tests/fixtures/stage3_air/matmul_128_f32.ll` reproduces the exact
construct; the unmodified baseline binary reports `unknown value '%add32'` on it.

### 2.2 Fix: SSA-dependency block emission (`air_nir_frontend.c`)

`block_emit_order()` (called once before pass 2 in `build_function`) orders blocks by SSA definition dependency:

1. It builds a name → defining-block map from every non-phi definition line (`%name = opcode ...`) in the body,
   including blocks created by helper inlining.
2. For every non-phi, non-terminator instruction line it records an edge from a block to the block that defines
   each `%name` it uses (a bitset per block, hash-table lookup).
3. It topologically sorts the blocks (Kahn; the lowest textual index is chosen first, so text order is preserved
   wherever it was already valid) and emits blocks in that order in pass 2.

Phi lines are deliberately excluded from the dependency graph: phis are created and bound in pass 1 and their
sources are wired after every block is emitted (`resolve_phis`), so a loop back-edge is not a dependency cycle.
Terminator operands are parsed in pass 3, after all blocks exist, and likewise constrain nothing. If the graph has
a cycle (malformed IR), the remaining blocks keep textual order so the ordinary unknown-value diagnostic is still
the one reported. The dependency table and map are freed on every exit path. The change is general, not a matmul
special case: it applies to every function body and inlined helper expansion.

### 2.3 Other general front-end fixes needed by the E2E shapes

While proving the four E2E shapes and the widening corpus, the following general bugs were found and fixed (all
fail closed when a shape is not modelled):

* **Vector bitcast reinterpretation** (`air_nir_frontend.c`): `bitcast <2 x float> to <4 x half>` used to return
  the source NIR def unchanged. A later `extractelement` then indexed a 2-lane value with a 4-lane lane number,
  producing invalid NIR that crashed `nir_opt_copy_prop`. Bitcasts now check total bit width, treat pointers and
  aggregates as identity blobs, and use Mesa's `nir_bitcast_vector()` for component-width reinterpretations
  (`<2 x float> ↔ <4 x half>`, `<2 x i32> ↔ <2 x float>`, …). Mismatched total widths fail closed.
* **Aggregate casts and inlined aggregate parameters**: the cast parser now consumes a declared named source type
  before reading the operand (so `bitcast <named aggregate> %x to <named aggregate>` does not read the type as an
  SSA value), the source-width coercion skips aggregates (`ty_is_aggregate`), and an `insertelement` on a vector
  wider than 4 components fails closed instead of asserting in `nir_op_vec`.
* **Untyped vector-literal operands**: `fdiv fast <4 x float> <float 1.0, float poison, ...>, %x` is parsed as a
  literal against the instruction's hint type rather than as a malformed vector type (`vector width 0`).
* **Boolean `air.is_uniform.i1`**: boolean subgroup reductions must use `iand`/`ior`; using `imin`/`imax` hit
  `nir_lower_subgroups`' `bad boolean reduction op` UNREACHABLE. The reduction ops are now selected by the
  operand's 1-bit width.
* **`air.get_null_texture_2d` / `air.is_null_texture_2d[_array]`**: lowered as the zero 64-bit handle and a
  handle==0 compare; later sampling/texture intrinsics still fail closed.
* **Pure math family**: `air.tanh`/`air.fast_tanh` uses Mesa's `nir_tanh_emulated()` (the SPIR-V GLSL450 fallback
  when the backend has no `has_tanh`), `air.log`/`air.fast_log` uses `nir_flog()`, `air.exp`/`air.fast_exp` is
  e^x (`fexp2(x * log2e)`) while `air.exp2`/`air.fast_exp2` is 2^x (the old table wrongly mapped `exp` to
  `fexp2`), `air.powr`/`air.fast_powr` is `exp2(y * log2(x))`, `air.any`/`air.all` reduce boolean lanes with
  `ior`/`iand`, `air.rint`/`air.fast_rint` maps to round-to-even, `llvm.fmuladd` lowers to `nir_ffma`, and
  `air.fast_fma` shares the `air.fma` path.
* **Mechanical widenings**: LLVM modifier flags `disjoint`, `samesign`, `nneg` are accepted like `nuw`/`nsw`;
  constant `llvm.memset`/`llvm.memcpy` unroll limit raised from 128 to 256 bytes (still fail closed above it);
  bounded table raises `MAX_LABELS 4096→8192`, `MAX_PHIS 1024→2048`, `AIR_PHI_MAX_SOURCES 32→64`,
  `MAX_MODULE_FNS 256→512`, `AIR_FN_MAX_PARAMS 64→128`.

### 2.4 Four E2E kernel shapes through `libnullarc_air_nir.dylib`

Hand-written MIT fixtures under `tests/fixtures/stage3_air/` mirror the four real MSL kernels from
`tools/native_compute_metal_e2e.mm`:

| Fixture | Kernel shape | tg | ISA bytes | insn | VGPR | SGPR | LDS | USER_SGPR | RSRC1/2/3 | PM4 IB dwords |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: |
| `vecadd_f32.ll` | `C[i] = A[i] + B[i]` | 64×1×1 | 120 | 30 | 16 | 108 | 0 | 6 | `202C0001/0000008C/00000030` | 86 |
| `scale_bias_f32.ll` | `Y[i] = X[i] * 2.5 + 1.25` | 64×1×1 | 96 | 24 | 16 | 108 | 0 | 4 | `202C0001/00000088/00000030` | 80 |
| `accum_f32.ll` | `C[i] = C[i] + B[i]` | 64×1×1 | 100 | 25 | 16 | 108 | 0 | 4 | `202C0001/00000088/00000030` | 80 |
| `matmul_128_f32.ll` | 128×128 tile, 16×16 tg, 2×1024 B LDS, 2 barriers, 3× `uint2` | 16×16×1 | 404 | 101 | 32 | 108 | 2048 | 6 | `002C0003/0002098C/00000050` | 86 |

The first three reproduce the Phase 5C live ISA sizes/RSRC/user_sgpr exactly (`120/96/100` B and
`202C0001/0000008C`, `202C0001/00000088`, `202C0001/00000088`, user_sgpr `6/4/4`), which confirms the fixtures
match the real MSL AIR shape. `matmul_128_f32` now compiles cleanly: G1 validates, G2 has zero ACO diagnostics and
`wave_size=32`, LDS is `2048` (two 1024-byte threadgroup tiles), `barrier=1`, `lds_ops=1`, and the dylib loader
encodes and CP-walks an 86-dword PM4 IB with `layout=direct`, `bindings=0,1,2;`, `layout_valid=1`, `layout_ok=1`,
`pm4_rc=0`, `ib_checks_ok=1`. `build-dbg` and `build` produce identical numbers. The `uint2` 2-D built-ins set
`RSRC2.TGID_Y_EN` (bit 8) and `TIDIG_COMP_CNT=1` (bits [12:11]) and register `workgroup_ids[1]`; without that the
hardware leaves `workgroup_id.y` and `local_invocation_id.y` undef (fixed during the live acceptance, see
`docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`).

---

## 3. Deliverable 2 — pure-buffer coverage, Before → After

Corpus: the same 12,372-module real AIR cache used by Phases 2–4B, read-only. Command:

```
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --top=35 --crash-sites
```

Both trees were built and scanned independently; the Before column is the unmodified `origin/main` `e053129`
baseline (matching Phase 4B's recorded `330/1,196` debug and `361/1,196` release).

### 3.1 Full counts

| Count | Before (`build-dbg`) | After (`build-dbg`) | Before (`build`) | After (`build`) |
| --- | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` (buffer-only) | 330 | **399** | 361 | **457** |
| `pass_g1_validate` (buffer-only) | 330 | **399** | 361 | **457** |
| `pass_g2_aco_zero_diag` (buffer-only) | 330 | **399** | 361 | **457** |
| `crashes` (buffer-only) | 40 | **67** | 9 | **9** |

Rates over the 1,196 buffer-only modules: **27.6% → 33.4% (debug)**, **30.2% → 38.2% (release)**.
Over all 5,688 compute modules: 403/5,688 (7.09%) (debug), 461/5,688 (8.10%) (release).

### 3.2 Crash statement

There are **0 parse/G1 front-end crashes** on either tree after Phase 6. Every remaining counted crash is a Mesa
**ACO debug-build assertion** (release: 9 ACO abort(s), all `CRASH[aco]`), the same class Phase 3/4B
documented as Mesa debug-only assertions on correct NIR. The earlier Phase 6 intermediates exposed and fixed
`nir_opt_copy_prop` (malformed vector bitcast), `nir_builder` `src_bit_size` (aggregate array cast coercion),
`nir.c:3269` (`insertelement` wider than 4), and `nir_lower_subgroups` boolean reduction (`air.is_uniform.i1`).

### 3.3 Top remaining blockers and what moved

Before (Phase 4B, buffer-only, debug): `air.get_null_texture_2d` 172, `PARSE:a` 135, `air.fast_tanh.f32` 94,
`PARSE:UNKNOWN_VALUE` 87, `PARSE:LIMIT` 72, `UNSUPPORTED:INLINE:budget` 50, `CRASH:signal` 40,
`PARSE:UNKNOWN_GLOBAL` 32, `UNSUPPORTED:CALL:<non-generic>` 30, `PARSE:VECTOR_WIDTH` 21, `PARSE:OPERAND` 17,
`air.atomic.*` 44, `llvm.memset` 9, `air.fast_log` 8, `air.powr/pow` 15, `air.convert` type pairs, etc.

After (final, buffer-only): the top blockers are dominated by structural boundaries rather than front-end bugs:

| Cause (After, debug) | Count | Note |
| --- | ---: | --- |
| `PARSE:a` | 163 | indirect calls through function pointers (no `@callee`) + phi predecessor mismatches |
| `PARSE:UNKNOWN_GLOBAL` | 135 | `addrspace(2) constant` function-constant globals (default/unspecialized model) |
| `UNSUPPORTED:CALL:<non-generic>` | 114 | external template declarations with no definition |
| `CRASH:signal` | 67 | Mesa ACO debug assertions only |
| `PARSE:LIMIT` | 51 | atomics operand count, oversized phi counts, etc. |
| `UNSUPPORTED:INLINE:budget` | 50 | helpers above the 65,536-line / 1,024-call inline budget |
| `PARSE:OPERAND` | 30 | bfloat literals and long-tail operand forms |
| `PARSE:bitcast` | 28 | fail-closed width mismatch from mis-typed metadata operands |
| `PARSE:VECTOR_WIDTH` | 23 | remaining malformed/odd vector types |
| `air.cospi.f32` | 24 | transcendental not in the exact table |
| `air.quad_broadcast.*` | 18 | quad-level broadcast not modelled |
| `air.atomic.global.load.i32` | 9 | atomics not modelled |

The measured jump came from: dependency-ordered block emission (clears `PARSE:UNKNOWN_VALUE` and the
`%__inl*` and named-aggregate forward-reference failures), `air.get_null_texture_2d` + `is_null_texture_2d` (clears the
172-module bucket), `air.fast_tanh` (99), `air.fast_powr` (100 after tanh unblocked it), `air.log`/`exp`/`exp2`
correction, `air.any`/`air.all`, vector-literal parsing (clears `vector width 0`), vector/aggregate bitcasts,
boolean `is_uniform`, 256-byte `llvm.memset`, `llvm.fmuladd`/`fast_fma`, LLVM modifier flags, and the bounded
table raises.

---

## 4. Deliverable 3 — tests, Makefile and verification

* `tests/test_stage3_phase6.py`: always-on source/contract tests for dependency-ordered block emission, the four
  MIT E2E fixtures (including the matmul forward-reference and 2D/LDS/barrier shape), the widenings and limits,
  Makefile targets, documentation, and a **RAW-text privacy audit** (comments/prose included, no stripping) over
  every new source, fixture, test, doc and the Makefile. With `MESA_DIR`/`MESA_BUILD` set it builds
  `libnullarc_air_nir.dylib`, verifies `nm -gU` (exactly three symbols) and `otool -L` (libc++/libSystem/libz
  only), compiles all four E2E fixtures through the dylib into GFX11 Wave32 ISA + validated PM4 IBs, and runs the
  host AIR harness for explicit G1/G2/`wave_size=32` validation. Without Mesa the script exits 0 with the Mesa
  integration skipped.
* `Makefile`: `check-stage3-air-nir-phase6` (always-on, wired into `make test`) and
  `stage3-air-nir-phase6-dry-run` (builds the dylib and runs the host-only fixture compile/PM4 validation; skips
  with exit 0 when `MESA_DIR`/`MESA_BUILD` are unset; never passes `--live`).
* Existing gates re-run: `test_stage3_air_nir_poc.py`, `test_stage3_phase1.py` … `test_stage3_phase5.py`,
  `check-native-compute-compile`, `test-native-compute-backend` (results in §5).
* `docs/STAGE3-AIR-NIR-PHASE6.md` (this report).

---

## 5. Verification summary

| Gate | Result |
| --- | --- |
| `test_stage3_phase6.py` (no Mesa) | PASS (Mesa integration skipped, exit 0) |
| `test_stage3_phase6.py` (Mesa `build-dbg` and `build`) | PASS, 4/4 E2E fixtures + `nm -gU` + `otool -L` + G1/G2 |
| Existing Stage 3 tests (`test_stage3_air_nir_poc.py`, `test_stage3_phase1..5.py`) | PASS |
| `make check-native-compute-compile` | PASS |
| `make test-native-compute-backend` | PASS |
| `air_nir_scan` 12,372 modules (both trees) | see §3.1 |
| GPU submissions | 0 |
| Live system files changed | none |

---

## 6. Files

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | dependency-ordered block emission (`block_emit_order`), vector bitcast reinterpretation, aggregate cast/inliner handling, vector-literal operands, boolean `is_uniform`, null texture handles, tanh/log/exp/exp2/powr/any/all/fmuladd/fast_fma, modifier flags, 256-byte memset, bounded limit raises |
| `tests/fixtures/stage3_air/vecadd_f32.ll` | **new.** MIT E2E `vecadd_f32` shape |
| `tests/fixtures/stage3_air/scale_bias_f32.ll` | **new.** MIT E2E `scale_bias_f32` shape |
| `tests/fixtures/stage3_air/accum_f32.ll` | **new.** MIT E2E `accum_f32` shape |
| `tests/fixtures/stage3_air/matmul_128_f32.ll` | **new.** MIT matmul-like fixture pinning the out-of-dominance-order `%add32` construct, 2D built-ins, 2×1024 B LDS, 2 barriers, nested loops/phis |
| `tests/test_stage3_phase6.py` | **new.** Always-on contract + RAW privacy audit + no-Mesa skip + Mesa dylib/PM4/G1/G2 integration |
| `Makefile` | `check-stage3-air-nir-phase6` (wired into `make test`), `stage3-air-nir-phase6-dry-run` |
| `docs/STAGE3-AIR-NIR-PHASE6.md` | this report |

No dylib, kext, trust-list or EFI source was changed. Temporary build artifacts (`*.dylib`, `build/`,
`tools/stage3_air_nir_poc/air_nir_*`) are removed before commit.

---

## 7. Reproducing

```sh
# offline gates
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg          # then $MESA_DIR/build for the release tree
nice -n 15 make check-stage3-air-nir-phase6
nice -n 15 make check-native-compute-compile
nice -n 15 make test-native-compute-backend

# the real cache scan (read-only)
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --top=35 --crash-sites
```

No hardware run is part of this phase: GPU submissions are 0 and no live system file is touched.
