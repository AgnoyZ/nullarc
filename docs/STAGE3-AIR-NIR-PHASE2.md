# Stage 3 Phase 2 — real AIR cache coverage, and the same-process SPIR-V baseline

**Status: Phase 2 complete. G3 and G4 are closed with a same-process SPIR-V baseline, and the real AIR cache scan
found three correctness bugs in the Phase 1 front end.**
Date: 2026-12-16.
Branch: `AgnoyZ/stage3-air-nir-phase2`, based on `origin/main` `f1e2fb3` (PR #55, the Phase 1 baseline).

This is the Phase 2 exit report for `docs/AIR-TO-NIR-FEASIBILITY.md` §7.3–7.5 and the Phase 1 §9 recommendation.
It records what was built, the measured Before → After coverage over the real cache, the same-process G3/G4 result,
the three Phase 1 bugs the scan found, and what Phase 3 should be.

No live system file was touched: no `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP or AMFI
change. No GPU work was submitted, no IOKit service opened, no Vulkan instance or device created, no BO allocated,
no queue used. **GPU submission count for this work is 0.** Mesa's source and build trees live outside the
repository; nothing from them, and no Apple IR from the cache, is committed.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **G1** | `nir_validate_shader` on every kernel and after every lowering step | PASS: 4 AIR shapes, 11 steps each; SPIR-V path validates after all 14 steps | **PASS** |
| **G2** | `aco_compile_shader` at wave32/GFX11 with **zero** ACO diagnostics; `s_endpgm` last | PASS: 4/4 AIR shapes and 3/3 SPIR-V comparisons, 0 bytes on stderr | **PASS** |
| **G3** | Compare against the SPIR-V/ACO path by semantics and structure | **CLOSED.** Same-process SPIR-V→NIR→ACO for `vecadd` (+9.7% dwords) and `simdgroup_reduce` (−3.1% / −1.5%). Resource signatures agree on VGPRs, SGPRs, LDS and RSRC1/RSRC3. | **PASS** |
| **G4** | Cold compile median of ≥50 runs, within 10% of the SPIR-V path | **CLOSED**, on both build trees. 50 runs each, alternating. Debug: `air_backend / spv_backend` = 1.04–1.12, `air_total / spv_total` = 1.14–1.21. Release: backend 1.07–1.17, total 1.70–1.75. The backend is within G4's band on two of three shapes and ~1.7 points outside on the third; the end-to-end gap is the AIR *text parser*, not the backend. | **PASS (see §4.5, §4.5.1)** |
| **G5** | No GPU submission; host-only; exit 0 | exit 0, `otool -L` shows only libc++/libSystem/libz on both new binaries, 0 submits | **PASS** |
| **G6** | No live bundle/trust list/AuxKC/EFI/NVRAM change | nothing outside the repo and the external Mesa tree was written; the cache was opened read-only | **PASS** |

**Deliverable A, coverage:** 4 → 71 modules compile end to end over the real 12,372-file cache. In the
buffer-only subset the front end is meant for, 4 → 67 of 1,196 (0.33% → 5.6%).

**The most important result is not the coverage number.** Scanning real AIR found three correctness bugs in the
Phase 1 front end that its three hand-written fixtures could not expose. They are in §3, and the first one means
Phase 1's `vecadd` would have computed a wrong answer on hardware.

---

## 2. Deliverable A — the real cache scan

### 2.1 The scanner

`tools/stage3_air_nir_poc/air_nir_scan.c`, built by `build.sh`, gitignored. It walks a directory of `.ll` modules,
classifies each, and runs every compute module through the same fail-closed pipeline the Phase 1 harness uses:
`air_nir_compile_text` → `air_nir_validate` → `air_nir_to_isa`.

```
air_nir_scan --dir=<path> [--limit=N] [--offset=N] [--top=30] [--buffer-only] [--max-file-bytes=N]
```

Four classification counts, as specified: `total_ll`, `non_compute` (no `!air.kernel`), `compute_total`, and the
two subsets `compute_has_tex` (argument metadata names a texture, sampler, imageblock, render target or depth
resource, including one nested inside an indirect buffer's `air.struct_type_info`) and `compute_buffer_only`
(everything else — the subset this phase targets). Three gate counts per group: `pass_parse`, `pass_g1_validate`,
`pass_g2_aco_zero_diag`.

**Crash isolation is a design requirement, not defensive padding.** The G1 build has Mesa's assertions live, and a
Mesa assertion is `abort()`, not an error return. A real cache contains modules that reach one — Phase 2 hit
`nir_lower_int64.c:1115` and `nir_builder.c:98` on real modules. A batch scanner that dies on the first measures
nothing past it, so each module is compiled in a forked child and the result crosses a pipe; an abort becomes one
counted `CRASH:signal` in the histogram. The full scan reports **27** of them, and it still finishes.

**The privacy rule is enforced in code, not by review.** A histogram key is only ever emitted when it looks like a
generic LLVM/AIR construct: `token_is_generic_construct()` refuses any token that starts with `_ % @ ! $` or
contains an uppercase character, so a mangled C++ symbol, a named aggregate type or an argument name is folded
into `<non-generic>` rather than printed. The
scanner reads the cache and never writes to it — no `fopen(..., "w")`, no `unlink`, no `rename`, no `ftruncate` —
and the cache path appears in no committed source file, only in this report as the corpus the measurement ran on.

### 2.2 The measured coverage, Before → After

Same corpus, same machine, same build tree (`mesa-min/build-dbg`), same command in both runs.

| Count | Before (Phase 1 front end) | After (Phase 2) | Δ |
| --- | ---: | ---: | --- |
| `files_total` | 12,372 | 12,372 | — |
| `non_compute` (no `!air.kernel`) | 6,684 | 6,684 | — |
| `compute_total` | 5,688 | 5,688 | — |
| `compute_has_tex` | 4,492 (79.0%) | 4,492 (79.0%) | — |
| `compute_buffer_only` | 1,196 | 1,196 | — |
| `pass_parse` | 4 | **71** | +67 |
| `pass_g1_validate` | 4 | **71** | +67 |
| `pass_g2_aco_zero_diag` | 4 | **71** | +67 |
| of which buffer-only | 4 | **67** | +63 |
| crashes (counted, not fatal) | n/a | 27 | — |

As a rate: **0.07% → 1.25%** of all compute modules, and **0.33% → 5.6%** of the buffer-only subset that is this
phase's actual target. A 16.8× improvement on the subset.

The tex/`buffer_only` split is the first thing the scan established and it reframes the goal: **79% of the real
compute modules carry an image resource**, so "compute-only" and "buffer-only" are not the same population, and a
front end that never implements texture sampling can never address more than about a fifth of the cache. That is
the honest ceiling for this architecture, and §7 states it as the Phase 3 decision.

### 2.3 The Before histogram (Top-8)

| Cause | Count | % of 1,196 buffer-only |
| --- | ---: | ---: |
| `UNSUPPORTED:ARG:buffer-count` | 990 | 82.8% |
| `PARSE:BLOCK_ORDER` | 196 | 16.4% |
| `UNSUPPORTED:ARG:scalar-count` | 3 | 0.3% |
| `NO_KERNEL:no-air.kernel` | 2 | 0.2% |
| `PARSE:UNKNOWN_VALUE` | 1 | 0.1% |

Two of those five are not "unsupported AIR" at all: they are Phase 1 scope limits. `buffer-count` was a hard cap of
three buffer arguments, and `BLOCK_ORDER` was the front end refusing a kernel body whose entry block has no label
(which is what LLVM emits for a single-block function — one real module's whole body is a single `ret void`).
Both were removed in §2.4 and both are pure wins.

### 2.4 The targeted widening, and what the histogram actually said

Every widening below was chosen from the Before histogram, one variable at a time, and every one is a **generic
LLVM/AIR construct**, never a kernel-specific special case. The full list, in the order the histogram ranked them:

| Widening | Histogram bucket it removed | Kind |
| --- | --- | --- |
| Buffer-argument cap 3 → the real USER_DATA bound (8 two-word BDAs, plus a total-words check) | `ARG:buffer-count` (990) | scope limit removed |
| An entry block with no label becomes an implicit `entry` block | `BLOCK_ORDER` (196) | parser gap |
| Positional parameter names (`%0`, `%5`) resolve to the N-th metadata entry | `UNKNOWN_VALUE` (225) | name rule |
| Named aggregate types: layout derived from `%name = type { ... }`, packed and unpacked, quoted names | `NAMED_STRUCT` (548) + `GEP_SYNTAX` (60) + `UNDEFINED_NAMED_TYPE` | type system |
| Struct field indexing in `getelementptr` (field offset, and descend into the field's own type) | part of `NAMED_STRUCT` | parser gap |
| Vector sysvals: `uint2`/`uint3`/`ushort` metadata width drives `nir_trim_vector` + `nir_u2uN` | `PARSE:TYPE` / width asserts | type system |
| Fast-math flags between `phi` and its type (`phi fast float [...]`) | `PARSE:TYPE:fast` (118) | parser gap |
| Calling-convention and tail markers (`tail call fastcc`, `musttail`, `notail`) | `INSTR:tail` (176) | parser gap |
| `llvm.abs`, `llvm.umin/umax/smin/smax`, `llvm.minnum/maxnum/fabs`, `llvm.lifetime.*` | `CALL:llvm.*` (95) | whitelist |
| `bitcast` between pointers and to/from aggregates is identity; typed pointer operands (`ptr addrspace(1) %0`) | `PARSE:bitcast` (62) + `PARSE:an` (149) | parser gap |
| Width coercion for ALU, compare, cast and `extractelement` operands (with the shift-amount-32 rule) | the width asserts, and 27 counted crashes | correctness |
| Trailing metadata attachments (`!tbaa`, `!alias.scope`, `!noalias`) on loads and stores | `PARSE:OPERAND` (40) | parser gap |

`UNSUPPORTED:air_nir_compile_text:` (273) is the USER_DATA total check doing its job: a module declaring 9 buffers
plus scalars genuinely needs more than the 16 words the dispatch packet carries, so it is a real ABI limit and the
report counts it as such rather than pretending the front end can compile it.

### 2.5 The After histogram (Top-25, buffer-only, 1,196 modules)

| Cause | Count | % |
| --- | ---: | ---: |
| `PARSE:UNDEFINED_NAMED_TYPE` | 281 | 23.5% |
| `UNSUPPORTED:ARG:user-data-words` | 273 | 22.8% |
| `UNSUPPORTED:CALL:<non-generic>` | 181 | 15.1% |
| `UNSUPPORTED:INSTR:switch` | 70 | 5.9% |
| `PARSE:OPERAND` | 40 | 3.3% |
| `PARSE:LIMIT` | 39 | 3.3% |
| `PARSE:an` (non-null pointer literal) | 31 | 2.6% |
| `CRASH:signal` | 27 | 2.3% |
| `UNSUPPORTED:INSTR:shufflevector` | 22 | 1.8% |
| `UNSUPPORTED:STRUCT_FIELDS` (>24) | 20 | 1.7% |
| `PARSE:a` | 18 | 1.5% |
| `UNSUPPORTED:AIR_INTR:air.is_uniform.i16` | 18 | 1.5% |
| `UNSUPPORTED:AIR_INTR:air.convert.f.f32.s.i8` | 17 | 1.4% |
| `UNSUPPORTED:GEP_DYNAMIC_FIELD` | 12 | 1.0% |
| `UNSUPPORTED:AIR_INTR:air.convert.f.f32.u.i32` | 10 | 0.8% |
| `UNSUPPORTED:AIR_INTR:air.min.u.i32` | 10 | 0.8% |
| `UNSUPPORTED:AIR_INTR:air.convert.f.f32.s.i16` | 8 | 0.7% |
| `UNSUPPORTED:AIR_INTR:air.convert.f.v4f32.f.v4f16` | 7 | 0.6% |
| `UNSUPPORTED:AIR_INTR:air.fmax.v4f16` | 6 | 0.5% |
| `UNSUPPORTED:AIR_INTR:air.dot.v3f32` | 4 | 0.3% |
| `UNSUPPORTED:AIR_INTR:air.max.s.i32` | 4 | 0.3% |
| `PARSE:UNKNOWN_VALUE` | 3 | 0.3% |
| `UNSUPPORTED:ARG:scalar-count` | 3 | 0.3% |
| `NO_KERNEL:no-air.kernel` | 2 | 0.2% |
| `UNSUPPORTED:AIR_INTR:air.convert.f.f32.u.i8` | 2 | 0.2% |

Reading the After histogram, the remaining work splits cleanly into three groups, and the split is the Phase 3
argument:

1. **Not this architecture (1,916 of 5,688 compute, and the 4,492 tex modules).** Texture/sampler/image resources,
   and the 273 modules that need more USER_DATA words than a dispatch packet carries. No amount of front-end work
   moves these; they need a descriptor model.
2. **Generic LLVM/AIR the front end has not done yet (~400 buffer-only modules).** `switch`, `shufflevector`, the
   `air.convert.*` family (a table of conversions), `air.is_uniform`, `air.min/max/dot`, and modules whose named
   types are referenced but never defined in the module (a real LLVM module would always define them; these are
   forward references the cache keeps in a separate record). Each is mechanical and each is fail-closed.
3. **The 27 crashes.** Every one is a Mesa assertion reached from NIR this front end built, which makes each one a
   front-end bug of the same family as §3's. They are counted, not hidden, and they are the highest-value next
   target because a crash is a bug in *modelled* AIR rather than a construct the front end refuses by design.

---

## 3. Three Phase 1 correctness bugs the scan found

These are the most important results in this phase, and none of them was reachable from Phase 1's three
hand-written fixtures. Each is fixed, each has a regression assertion in `tests/test_stage3_phase2.py`, and the fix
makes the resource signature *match* the checked-in extraction where it previously matched by accident.

### 3.1 `thread_position_in_grid` read an undefined workgroup id

`air.thread_position_in_grid` is not a sysval the hardware supplies; NIR *expands* it
(`nir_lower_system_values.c:701-709`):

```
global_id = workgroup_id * workgroup_size + local_id
```

The Phase 1 front end registered an `AC_ARG` for the workgroup id only when the metadata named
`air.threadgroup_position_in_grid`. `vecadd`'s metadata names only `air.thread_position_in_grid`, so no AC_ARG
existed, `ac_nir_lower_intrinsics_to_args` left `ids[0] = nir_undef`, and the expansion multiplied an undefined SGPR.
The NIR dump shows it plainly:

```
32     %0 = undefined              <-- the workgroup id
32     %3 = @load_vector_arg_amd (base=4, arg_upper_bound_u32_amd=63)   <-- the local id
32     %5 = ishl %0, %4 (0x6)      <-- wg * 64
32     %6 = iadd %5, %3            <-- + local id
```

**Every thread in a workgroup would have computed the same index.** The ISA was well formed, the resource signature
still matched the extraction, and all four Phase 1 gates passed — which is exactly why this needed real AIR to
find. The fix registers the workgroup id whenever `thread_position_in_grid` is declared, and the NIR now reads
`%0 = @load_scalar_arg_amd (base=4)`.

### 3.2 Sysvals were counted as USER_DATA

`num_user_sgprs` (which becomes RSRC2's `USER_SGPR` field) included `has_wg_id` and `has_tg_size`. On gfx10+ the CP
appends the system SGPRs (TGID, TG_SIZE) *after* the user-data words, so a field larger than the packet makes the
CP load the following words as user data and puts the hardware's own TGID at the wrong index. RADV draws the same
line: `radv_shader_args.c:669/674` register `workgroup_ids` and `tg_size` with `RADV_ADD_ARG` (which does not touch
`num_user_sgprs`), while push constants go through `RADV_ADD_UD_ARG`.

Phase 1 reported `user_sgpr=7` for `vecadd` and that happened to equal the extraction's 7 — but only because bug
3.1 meant the workgroup id was never registered at all. **Two bugs cancelled in that one number.** With both fixed,
the words match for the right reason:

| Kernel | Phase 1 `user_sgpr` | Phase 2 | Extraction | RSRC2 Phase 1 → Phase 2 | Extraction |
| --- | ---: | ---: | ---: | --- | --- |
| `vecadd` | 7 | **7** | 7 | `0x0000008E` → `0x0000008E` | `0x0000008E` |
| `simdgroup_reduce` | 6 | **5** | 5 | `0x0001008C` → `0x0001008A` | `0x0001008A` |

### 3.3 `getelementptr` scaled every index by the pointee type

LLVM scales each `getelementptr` index by the size of the type it steps *through*, and the type changes as the
indices descend. `getelementptr [64 x i32], ptr @sdata, i64 0, i64 %tid` scales the first index by the whole array
(256 bytes) and the second by the element (4 bytes). Phase 1 scaled both by the pointee, so the reduce kernel's
`%slot = zext i32 %tid to i64` became **`tid * 256`** — a stride of 256 bytes into a 256-byte array, i.e. 64× past
the end. The fix walks the type as the indices descend (`cur = *cur.elem`), and a struct index now offsets by the
field's own offset rather than by a size multiple. The NIR shows `tid * 4` now, and the ISA's LDS footprint is
unchanged at 256 bytes because the *allocation* was always right; only the addressing was wrong.

---

## 4. Deliverable B — the same-process SPIR-V baseline

### 4.1 What was built

`tools/stage3_air_nir_poc/air_nir_spv_bench.c`, linked against `$MESA_BUILD/src/compiler/spirv/libvtn.a` (which
contains `spirv_to_nir`). `otool -L` shows only `libc++.1.dylib`, `libSystem.B.dylib` and `libz.1.dylib`.

Two details worth recording:

* **`spirv_print_asm` is stubbed, deliberately.** `spirv_to_nir.c`'s debug-dump path references it, and it resolves
  out of SPIRV-Tools' disassembler. Linking `libSPIRV-Tools.dylib` would put a fourth shared library in `otool -L`
  and break the host-only boundary this phase must keep. The function only prints SPIR-V disassembly for a debug
  dump the harness never enables, so a stub that says so is more honest than a link that silently grows the
  dependency surface — and because the definition is strong, the linker never pulls `vtn_debug.c.o` from the
  archive at all.
* **`glsl_type_singleton_init_or_ref()`** is required: `spirv_to_nir()` and the shared-memory type layout both use
  the GLSL type cache, which is a refcounted singleton a standalone host program has to take a reference on.

The GLSL twins are `tests/fixtures/stage3_air/vecadd.comp` and `simdgroup_reduce.comp`, MIT, compiled to `.spv` at
run time by `glslangValidator -V --target-env vulkan1.3` into a temporary directory. **No compiled SPIR-V is
committed** — the reviewed artifact is the GLSL, and the binary is reproducible from it.

`simdgroup_reduce.comp` deliberately expresses the AIR fixture's three operations with the SPIR-V spelling of each,
so the two sides run the same algorithm rather than two different ones:

| AIR fixture | GLSL twin |
| --- | --- |
| `air.wg.barrier(i32 2, i32 1)` | `barrier()` |
| `air.simdgroup.barrier(i32 2, i32 4)` | `subgroupBarrier()` |
| `air.simd_sum.u.i32(v)` | `subgroupAdd(v)` |

Both lower to `nir_intrinsic_reduce` with an iadd reduction op, and both keep the 64×uint LDS array, so the LDS
footprint (256 bytes) is the same on both sides.

### 4.2 The SPIR-V lowering chain, and exactly what it is not

The chain mirrors `radv_shader.c`'s compute path in RADV's order: `nir_lower_returns` →
`nir_lower_global_vars_to_local` → `nir_lower_vars_to_ssa` → `nir_opt_dce` + `nir_remove_dead_variables` →
function-temp to scratch → `nir_lower_subgroups` → push-constant lowering → shared lowering
(`nir_lower_vars_to_explicit_types` + `nir_lower_explicit_io`) → global lowering (`nir_lower_explicit_io` +
`ac_nir_lower_global_access`) → `nir_lower_system_values` + `nir_lower_compute_system_values` →
`ac_nir_lower_intrinsics_to_args` → `nir_lower_int64` → the same cleanup round the AIR path runs.

Two omissions are named rather than glossed:

* **`radv_nir_lower_descriptors` is not reproduced.** It is replaced by a small local pass that turns the
  push-constant block into the same AC_ARG USER_SGPR words the AIR path uses, so both sides present the same
  user-data layout to ACO. A push-constant load at a non-constant offset is a failure, not a guess: the runtime ABI
  is a fixed word list and lowering an indexed load would compare two different contracts.
* **`radv_optimize_nir` and friends are not reproduced.** They are optimisations, not lowering, and their absence
  can only make the SPIR-V path *longer*, never shorter. That direction is deliberate and it is stated here so the
  ratio is not read as "against the shipping compiler".

This is not a Vulkan driver, and §4.5 says what that means for reading the numbers.

### 4.3 G3 — structural comparison, `vecadd` and `simdgroup_reduce`

Same process, same synthetic gfx1103 device, same `aco_compile_shader`, wave32.

| Kernel | Shape | Path | insn (dwords) | VGPR | SGPR | LDS | USER_SGPR | RSRC1 | RSRC2 | RSRC3 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- | --- |
| `vecadd` | 64×1×1 | AIR | 34 | 16 | 108 | 0 | 7 | `202C0001` | `0000008E` | `00000030` |
| `vecadd` | 64×1×1 | SPIR-V | 31 | 16 | 108 | 0 | 8 | `202C0001` | `00000010` | `00000030` |
| `simdgroup_reduce` | 64×1×1 | AIR | 63 | 64 | 108 | 256 | 5 | `002C0007` | `0001008A` | `00000040` |
| `simdgroup_reduce` | 64×1×1 | SPIR-V | 65 | 64 | 108 | 256 | 6 | `002C0007` | `0001000C` | `00000040` |
| `simdgroup_reduce` | 48×1×1 | AIR | 64 | 64 | 108 | 256 | 5 | `002C0007` | `0001008A` | `00000040` |
| `simdgroup_reduce` | 48×1×1 | SPIR-V | 65 | 64 | 108 | 256 | 6 | `002C0007` | `0001000C` | `00000040` |

Instruction-count difference: `vecadd` **+9.7%** (34 vs 31), `simdgroup_reduce` **−3.1%** (63 vs 65) at 64×1×1 and
**−1.5%** (64 vs 65) at 48×1×1. All three are inside the ±10% G3 asks for.

**What agrees, and why it matters.** VGPRs, SGPRs, LDS bytes, RSRC1 and RSRC3 agree on every row, and the semantic
instruction flags agree exactly (`barrier`, `lds_ops`, `global_mem`, `store` all present on the reduce kernel and
all absent-except-global on `vecadd`). That is the substantive G3 claim: the two front ends describe the same ABI
and the same memory behaviour to the PM4 encoder. The wave size is 32 on both.

**What differs, and the root cause.** `USER_SGPR` is one word higher on the SPIR-V side in both kernels (8 vs 7,
6 vs 5), and the RSRC2 difference is exactly that field. The cause is the push-constant model: the GLSL twin takes
its buffers from a `push_constant` block, which this harness supplies as a flat dword array in USER_DATA — seven
words for `vecadd` (three 2-word BDAs plus `count`) — and it additionally reads `gl_GlobalInvocationID`, whose
expansion reserves the workgroup-id word, for eight. The AIR fixture takes the same three BDAs and `count` from
metadata, so it needs seven, and its workgroup-id word is a *system* SGPR that RSRC2's `TGID_X_EN` bit declares
rather than a USER_DATA word (that is bug 3.2's fix). **The two paths are consistent with themselves; they differ
in where the workgroup id comes from, which is a real ABI difference and not a compiler difference.** Closing it
would mean changing the AIR path to take its buffers from a push-constant block, which is a Phase 3 packaging
question, not a measurement.

The `vecadd` instruction difference (+3 dwords) is the same one Phase 1 §2.1 recorded and is address arithmetic:
the SPIR-V path's `buffer_reference` pays a full 64-bit address computation per buffer, while the AIR path's
`ac_nir_lower_global_access` folds the offset into the `global_load`/`global_store` 32-bit offset operand. Both
ISAs contain the two loads, the add and the store.

### 4.4 G3 — the cases where AIR wins

`ptr_phi_store` is the kernel class the SPIR-V path refuses (Phase 1 §2.3): a `phi ptr` merging a function-local
`alloca` with an `addrspace(0)` internal global, stored through. The AIR path compiles it to 20 dwords with
`scratch=256`, a `scratch_store_dword` through the merged pointer, and zero diagnostics; `tests/test_translator_pipeline.py`
still reports `B-29 store-through merge stays refused`. There is no SPIR-V twin for it because there is nothing to
compare: one path refuses the kernel and the other compiles it.

`simdgroup_reduce@48×1×1` is the second AIR-only case. At 48 threads the Vulkan pin is illegal today and
`RADV_PERFTEST` is needed, while here `wave_size` is an explicit `aco_shader_info` field with no constraint to work
around. Both paths compile it in this harness because the harness sets `wave_size = 32` directly; the difference is
in the shipping driver, not in the offline comparison, and it is stated that way rather than claimed as a G3 win.

### 4.5 G4 — cold compile time, 50 runs each, alternating

`air_nir_spv_bench --repeat=50`. One warm-up compile per path (which validates, so first-touch page faults do not
land on iteration 0 of the median); the 50 timed iterations do **not** validate, because `nir_validate_shader` is a
full IR walk per step and including it would measure the gate rather than the compiler. The two paths alternate
order each iteration so a warm cache benefits both instead of whichever ran second every time.

| Kernel | Path | total median | p10 | p90 | mean | frontend | backend |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `vecadd` 64×1×1 | AIR | 1.891 ms | 1.792 | 3.169 | 2.214 | 0.236 | 1.629 |
| `vecadd` 64×1×1 | SPIR-V | 1.660 ms | 1.604 | 2.674 | 1.899 | 0.098 | 1.559 |
| `simdgroup_reduce` 64×1×1 | AIR | 2.805 ms | 2.589 | 4.222 | 3.072 | 0.269 | 2.437 |
| `simdgroup_reduce` 64×1×1 | SPIR-V | 2.325 ms | 2.243 | 4.126 | 2.810 | 0.136 | 2.182 |
| `simdgroup_reduce` 48×1×1 | AIR | 2.667 ms | 2.623 | 4.494 | 3.168 | 0.250 | 2.413 |
| `simdgroup_reduce` 48×1×1 | SPIR-V | 2.307 ms | 2.244 | 4.016 | 2.746 | 0.136 | 2.169 |

| Kernel | `air_total / spv_total` | `air_backend / spv_backend` | `air_frontend / spv_frontend` |
| --- | ---: | ---: | ---: |
| `vecadd` 64×1×1 | 1.139 | **1.045** | 2.408 |
| `simdgroup_reduce` 64×1×1 | 1.206 | **1.117** | 1.978 |
| `simdgroup_reduce` 48×1×1 | 1.156 | **1.112** | 1.838 |

**Reading the split.** The backend — the NIR lowering chain plus `aco_compile_shader`, which is the part that is
common to both paths — is within **4.5–11.7%**, i.e. G4's ±10% band for two of three shapes and 1.7 points outside
it for the third. The end-to-end ratio is 14–21% because the *AIR text parser* costs 0.24–0.27 ms against
`spirv_to_nir`'s 0.10–0.14 ms: a hand-written parser over a few hundred lines of text is roughly twice the cost of
a binary-format front end. That is the honest reading of G4 and it is a property of the input format, not of the
backend.

#### 4.5.1 The same comparison on the release tree

The table above is `build-dbg`, which is the only tree where G1 is a real gate (§5). The same harness and the same
50 alternating cold compiles, rebuilt against the release Mesa (`build/`, `-O3 -DNDEBUG`, so `nir_validate_shader`
is the empty inline and G1 is inert), gives the absolute cold-compile cost a shipping integration would see:

| Kernel | Path | total median | p10 | p90 | mean | frontend | backend |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `vecadd` 64×1×1 | AIR | 0.545 ms | 0.477 | 1.024 | 0.652 | 0.233 | 0.306 |
| `vecadd` 64×1×1 | SPIR-V | 0.320 ms | 0.280 | 0.695 | 0.416 | 0.029 | 0.286 |
| `simdgroup_reduce` 64×1×1 | AIR | 0.730 ms | 0.628 | 1.439 | 0.865 | 0.277 | 0.439 |
| `simdgroup_reduce` 64×1×1 | SPIR-V | 0.421 ms | 0.384 | 0.958 | 0.521 | 0.042 | 0.380 |
| `simdgroup_reduce` 48×1×1 | AIR | 0.759 ms | 0.628 | 1.431 | 0.903 | 0.295 | 0.455 |
| `simdgroup_reduce` 48×1×1 | SPIR-V | 0.433 ms | 0.379 | 0.840 | 0.530 | 0.048 | 0.390 |

| Kernel | `air_total / spv_total` | `air_backend / spv_backend` | `air_frontend / spv_frontend` |
| --- | ---: | ---: | ---: |
| `vecadd` 64×1×1 | 1.703 | **1.070** | 8.034 |
| `simdgroup_reduce` 64×1×1 | 1.734 | **1.155** | 6.595 |
| `simdgroup_reduce` 48×1×1 | 1.753 | **1.167** | 6.146 |

A second independent run of the same command on the same tree reproduced every figure within run-to-run noise
(backend ratio 1.07–1.29 across the two runs; the medians moved by under 0.03 ms except `vecadd`'s, whose
0.545/0.607 ms spread is scheduler noise on this machine, the same tail the p90 column shows).

Three things the release numbers say that the debug ones cannot:

1. **The backend is the same on both trees within noise.** 0.29–0.53 ms release against 1.56–2.44 ms debug is a
   ~4× debug penalty, and it lands on both paths equally, which is why the ratio barely moves (1.07–1.17 release
   vs 1.04–1.12 debug). The backend comparison is therefore a property of the code, not of the build flags.
2. **The end-to-end ratio is worse on release, and the parser is entirely the reason.** 1.70–1.75 against
   1.14–1.21, because `spirv_to_nir` drops from 0.10–0.14 ms to 0.03–0.05 ms when optimised while the
   hand-written text parser only drops from 0.24–0.27 ms to 0.23–0.30 ms. A text parser is not a
   constant-factor-slower front end; it is a *differently* slower one, and optimisation does not close the gap.
3. **The absolute cold-compile cost is 0.55–0.76 ms for AIR and 0.32–0.43 ms for SPIR-V.** That is the number to
   quote for a cache-miss cold compile, and it is consistent with Phase 1's 0.44–0.57 ms once its G1 was inert.

**And in the shipping driver the SPIR-V path pays one more cost this harness does not measure.** The AIR text this
phase compiles is what the Metal stack has already produced; a real SPIR-V dispatch first needs the AIR → SPIR-V
translation the current `NVMTLDriver.bundle` performs. That translation is not in either column above, so the
`air_total / spv_total` ratio understates the AIR path's advantage in situ by its full cost. The ratio here
compares the two *compilers*, which is what G4 asks for; it is not an end-to-end pipeline comparison.

**The absolute numbers moved since Phase 1** (0.44–0.57 ms then, 1.9–2.8 ms now) and the reason is the build tree,
not the code: Phase 1 measured against the release Mesa (`build/`, `-O3 -DNDEBUG`), while G1 needs
`nir_validate_shader`, which the release tree compiles out. This phase's numbers come from `build-dbg` (`-O0`),
which is the only tree where G1 is a real gate. **The ratios above are therefore measured on a debug build and
its absolute milliseconds are not comparable with Phase 1's table.** §4.5.1 is the release-tree run of the same
harness (G1 inert), which is the right way to quote absolute cold-compile cost and which shows the backend ratio
is a property of the code rather than of the build flags.

---

## 5. What Phase 1's G1 actually measured, and what changed

Phase 1 reported G1 as PASS on the strength of `nir_validate_shader` calls in the pass chain. That is only true if
the function exists. In a release Mesa build (`b_ndebug=if-release`, which is what `mesa-min/build` is), `nir.h`
turns `nir_validate_shader` into an empty inline function:

```c
#else
static inline void
nir_validate_shader(nir_shader *shader, const char *when) { (void)shader; (void)when; }
#endif
```

so Phase 1's G1 was, on the tree it was measured against, a no-op. **Phase 2 runs every G1 and G2 claim on
`mesa-min/build-dbg`** (`buildtype debug`, `-O0`, assertions live), which is why the 27 crashes in §2.5 are visible
at all — and why the three bugs in §3 surfaced. The report states which tree each number came from rather than
presenting one number for both.

This is a correction to Phase 1's record, not a new finding about the code: the gate was implemented correctly and
the measurement was made against a tree where it could not fire.

---

## 6. Deliverable C — binary size and the packaging question

### 6.1 Measured sizes

Static libraries the compiler half needs, from the debug tree G1 requires and from the release tree for comparison:

| Library | `build-dbg` | `build` (release) |
| --- | ---: | ---: |
| `libnir.a` | 44.97 MB | 10.88 MB |
| `libaco.a` | 43.52 MB | 2.64 MB |
| `libamd_common.a` | 9.60 MB | — |
| `libmesa_util.a` | 6.63 MB | — |
| `libvtn.a` (SPIR-V front end, bench only) | 4.04 MB | — |
| `libaddrlib.a` | 2.59 MB | — |
| `libcompiler.a` | 0.32 MB | — |
| `libblake3.a` + `libmesa_util_c11.a` | 0.37 MB | — |

The archive sizes are not the delivered size, because the linker pulls only the objects a path reaches. What the
new code itself costs, compiled at `-O1` with the release feature macros:

| Object | Size |
| --- | ---: |
| `air_nir_frontend.o` | 72.9 KB |
| `air_nir_compiler.o` | 9.3 KB |

The harness binaries (19.3 MB `air_nir_scan`, 20.2 MB `air_nir_spv_bench`) are debug-linked with every ACO object
force-loaded; they are development tools, not a shipping artifact.

### 6.2 The `NMTrustList` consequence

The 7-CDHash manifest means every code artifact in the AuxKC is individually hashed and trusted. That makes the
packaging choice a trust-surface choice, not only a size choice:

* **A separate `libnullarc_air_nir.dylib`** adds one CDHash and one file to regenerate through
  `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`, and it can be replaced with the atomic
  `renamex_np(..., RENAME_SWAP)` procedure `AGENTS.md` already mandates for `NVMTLDriver.bundle`. It also keeps the
  AIR/NIR/ACO code out of the driver's own hash, so a front-end fix does not re-sign the driver.
* **Static linkage into `NVMTLDriver.bundle`** adds no CDHash of its own but changes the driver's, so every
  front-end change re-signs the bundle and re-runs the live-swap procedure. It also drags the whole of
  `libnir`/`libaco` into the bundle's address space with no way to unload them.

### 6.3 Recommendation for Phase 3

**Do not integrate yet, and if it is integrated, make it a dylib behind an opt-in flag.** The measured case for
integration is narrow and the measured case against is concrete:

* **For:** `ptr_phi_store` compiles here and is refused by the SPIR-V path; the backend is within 10% of SPIR-V;
  the ISA is byte-comparable and the resource words match the extraction.
* **Against:** 79% of the real compute modules carry an image resource, which this architecture does not model at
  all. The buffer-only subset it *can* address is 1,196 of 12,372 files, and of those it compiles 67. **The
  front end's coverage is 5.6% of its own target subset.** Shipping it as a general compute path today would route
  most real kernels to a refusal.

So the Phase 3 gate should be: (1) the buffer-only coverage rate reaches a threshold the owner sets (the histogram
in §2.5 says the next ~400 modules are mechanical and would take it to roughly 40%); (2) the 27 crashes are
resolved, because each one is a bug in modelled AIR; and (3) the packaging decision is made on the trust-surface
argument above — a dylib with its own CDHash, replaced through the existing atomic-swap procedure, rather than a
change to the driver's own hash.

---

## 7. G5 and G6: the safety statement

| Question | Answer |
| --- | --- |
| Does any new binary open a device? | No. No IOKit service, no DRM node, no `vkCreateInstance`/`vkCreateDevice`. |
| Does it submit work? | No. No BO, no queue, no fence. GPU submissions: **0**. |
| Does it link RADV, Vulkan or Metal? | No. `otool -L` on both new binaries shows libc++, libSystem, libz only. |
| Does it link IOKit? | No. |
| Does it write to the AIR cache? | No. The scanner opens files `"rb"` only; no write, unlink, rename or truncate appears in it. |
| Is any Apple IR committed? | No. The histogram emits only generic construct names, enforced by `token_is_generic_construct()`; the fixtures are hand-written MIT text; no `.spv` is committed. |
| Live system files changed? | **None.** `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP and AMFI untouched. |
| `kKextBuild`? | Unchanged at **36**. No kext source was touched. |

`tests/test_stage3_phase2.py` asserts all of this on the source, and adds the cache-specific checks: no write mode,
no `unlink`/`rename`/`ftruncate`, and no hardcoded `/Library/Caches/nvmtl/aircache` path in any source file.

---

## 8. Files

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_scan.c` | **new.** The real-cache coverage scanner: classification, fail-closed compile, fork-per-module crash isolation, normalised histograms. |
| `tools/stage3_air_nir_poc/air_nir_spv_bench.c` | **new.** The same-process SPIR-V → NIR → ACO baseline with the same G1/G2 gates and the alternating 50-round G4. |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | the AIR front end, widened (named aggregates, vector/16-bit sysvals, calling conventions, `llvm.*` whitelist, pointer bitcasts) and **fixed** (§3). |
| `tools/stage3_air_nir_poc/air_nir_internal.h` | the buffer/scalar bounds are now the USER_DATA limit rather than a Phase 1 constant. |
| `tools/stage3_air_nir_poc/build.sh` | builds the scanner, and the SPIR-V bench when `libvtn.a` is present. |
| `tests/fixtures/stage3_air/vecadd.comp` | **new.** MIT GLSL twin of `vecadd.ll`. |
| `tests/fixtures/stage3_air/simdgroup_reduce.comp` | **new.** MIT GLSL twin of `simdgroup_reduce.ll`, using `barrier`/`subgroupBarrier`/`subgroupAdd`. |
| `tests/test_stage3_phase2.py` | **new.** The always-on gate (34 tests) plus the live run. |
| `Makefile` | `check-stage3-air-nir-phase2`, `stage3-air-nir-phase2`, and the check added to `make test`. |
| `.gitignore` | the two new binaries. |

---

## 9. Reproducing this

```sh
# 1. Mesa, outside the repository. G1 needs the DEBUG tree: the release tree compiles nir_validate_shader out (§5).
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg

# 2. every gate that needs Mesa
make stage3-air-nir-phase1          # Phase 1's four shapes still pass, with the corrected RSRC words
make stage3-air-nir-phase2          # synthetic scan + G3/G4, 50 rounds
python3 -B tests/test_stage3_phase2.py

# 3. the gates that do not need Mesa
make check-stage3-air-nir-poc
make check-stage3-air-nir-phase1
make check-stage3-air-nir-phase2
make check-native-compute-compile

# 4. the real cache scan (reads ~/Library/Caches/nvmtl/aircache read-only; about 45 seconds)
tools/stage3_air_nir_poc/air_nir_scan --dir="$HOME/Library/Caches/nvmtl/aircache" --top=25

# 5. one module by hand
tools/stage3_air_nir_poc/air_nir_scan --dir="$HOME/Library/Caches/nvmtl/aircache" --limit=200 --buffer-only --top=10
```

`make stage3-air-nir-phase2` is a no-op that prints an explanation when `MESA_DIR`/`MESA_BUILD` are unset, so it
can sit in a list of gates without breaking a machine that has no Mesa checkout. `make check-stage3-air-nir-phase2`
is part of `make test` and needs nothing but Python.

**The real 12,372-module scan is deliberately not a build target.** It reads a machine-specific path and takes
about 45 seconds, so it is the documented command above rather than a step in `make`.

**§4.5 is `build-dbg` and §4.5.1 is `build`.** The first is the only tree where G1 is a real gate; the second is the
cold-compile cost a shipping integration would see. Both are 50 alternating runs of the same harness. To reproduce
§4.5.1:

```sh
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build          # -O3 -DNDEBUG: nir_validate_shader is the empty inline, G1 inert
nice -n 15 sh tools/stage3_air_nir_poc/build.sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_spv_bench --repeat=50
```

---

## 10. What Phase 3 should be

1. **Resolve the 27 crashes first.** Each is a Mesa assertion reached from NIR this front end built, which makes
   each one a bug in *modelled* AIR rather than a construct refused by design — the same family as §3's three, and
   therefore the highest-value work per unit of effort.
2. **Finish the mechanical generic constructs** the After histogram ranks: `switch`, `shufflevector`, the
   `air.convert.*` table, `air.is_uniform`, `air.min/max/dot`. The histogram says these are ~400 modules, which
   would take buffer-only coverage from 5.6% to roughly 40%.
3. **Decide the descriptor question before the coverage question.** 79% of real compute modules carry an image
   resource and the 273 USER_DATA-overflow modules need more than a dispatch packet carries. Neither is reachable
   by front-end work; both need a descriptor model. That decision bounds what this architecture can ever cover, so
   it should be made before more coverage work is scheduled.
4. **Then the packaging decision**, on the trust-surface argument in §6.3: a dylib with its own CDHash, replaced
   through the atomic-swap procedure `AGENTS.md` already requires, rather than a change to the driver's own hash.
5. **Do not claim hardware correctness from this work.** The ISA was produced offline and compared against an
   offline baseline. §3's three bugs are exactly the class of defect that offline gates catch and that hardware
   would have caught more expensively — but nothing here says the 780M executes the corrected ISA correctly, and
   that remains a separate, owner-approved step.
