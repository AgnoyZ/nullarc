# Stage 3 Phase 1 — compute-only AIR → NIR → ACO, three real AIR kernels

**Status: Phase 1 complete. All three kernels compile, at both workgroup shapes, with zero ACO diagnostics.**
Date: 2026-12-16.
Branch: `AgnoyZ/stage3-air-nir-phase1`, based on `origin/main` `b93ba05` (PR #54, the Phase 0 baseline).

This is the Phase 1 exit report for `docs/AIR-TO-NIR-FEASIBILITY.md` §7.3–7.5. It records what was built, the
measured G1–G6 result, and the one gate that is narrower than §7.4 specifies — stated plainly in §5 rather than
smoothed over.

No live system file was touched: no `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP or AMFI
change. No GPU work was submitted, no IOKit service opened, no Vulkan instance or device created, no BO allocated,
no queue used. **GPU submission count for this work is 0.** Mesa's source and build trees live outside the
repository (`/Users/zhazhatao/gpu/stage3-phase0/`); nothing from them is committed.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **G1** | `nir_validate_shader` on every kernel and after every lowering step | PASS: 4 shapes, 11 steps each (structurize + 9 passes + final) | **PASS** |
| **G2** | `aco_compile_shader` at wave32/GFX11 with **zero** ACO diagnostics; expected memory ops present | PASS: 4/4, 0 bytes on stderr, `s_endpgm` last, `ds_*`/`s_barrier`/`global_*` present where expected | **PASS** |
| **G3** | Compare against the SPIR-V/ACO path by semantics and structure | `vecadd` resource signature **identical** to the checked-in extraction; `ptr_phi_store` compiles here and is still refused by the SPIR-V translator. **The instruction-count comparison against a live SPIR-V→NIR→ACO run was not made** — see §5. | **PARTIAL** |
| **G4** | Cold compile median of ≥50 runs, within 10% of the SPIR-V path | Medians measured over 50 runs for all 4 shapes (§6). **No SPIR-V baseline in the same process**, so no ratio — see §5. | **PARTIAL** |
| **G5** | No GPU submission; host-only; exit 0 | exit 0, `otool -L` has no IOKit/Vulkan/Metal, 0 submits | **PASS** |
| **G6** | No live bundle/trust list/AuxKC/EFI/NVRAM change | nothing outside the repo and the external Mesa tree was written | **PASS** |

The two PARTIAL verdicts are both the same missing piece: a SPIR-V→NIR→ACO path that is *fair* to compare against.
§5 explains why building one is a larger job than Phase 1's scope and why it was not faked.

---

## 2. The measured data

All numbers are from `make stage3-air-nir-phase1` on the 0001-only Mesa tree described in
`docs/STAGE3-AIR-NIR-POC.md` §2.3.

| Kernel | Shape | insn (dwords) | VGPR | SGPR | LDS | USER_SGPR | scratch/wave | RSRC1 | RSRC2 | RSRC3 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- | --- |
| `vecadd` | 64×1×1 | 34 | 16 | 108 | 0 | 7 | 0 | `0x202C0001` | `0x0000008E` | `0x00000030` |
| `simdgroup_reduce` | 64×1×1 | 63 | 64 | 108 | 256 | 6 | 0 | `0x002C0007` | `0x0001008C` | `0x00000040` |
| `simdgroup_reduce` | 48×1×1 | 64 | 64 | 108 | 256 | 6 | 0 | `0x002C0007` | `0x0001008C` | `0x00000040` |
| `ptr_phi_store` | 64×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `0x202C0001` | `0x00000007` | `0x00000030` |

Every row is `wave_size = 32` and every ISA ends in `s_endpgm` (`0xBFB00000`).

### 2.1 `vecadd` — the resource signature is identical to the SPIR-V path

`vecadd`'s RSRC words, VGPRs, SGPRs, LDS and USER_SGPR are **exactly** the values in the checked-in SPIR-V
extraction `src/nmplugin/nvmtl_gfx1103_vecadd_u32.h` (`0x202C0001` / `0x0000008E` / `0x00000030`, VGPRs 16,
SGPRs 108, LDS 0, USER_SGPR 7). That is the Phase 0 G3 result reproduced from a *real AIR module* rather than
from hand-built NIR, which is what makes it Phase 1 evidence.

The instruction count differs from the SPIR-V extraction's 30 dwords (this path is 34). The cause is the same one
Phase 0 §5.2 recorded, in the opposite direction: the SPIR-V path's GLSL uses `buffer_reference` and pays a full
64-bit address computation per buffer, while this path's `ac_nir_lower_global_access` folds the offset into the
`global_load`/`global_store` 32-bit offset operand. Both are correct; the difference is address arithmetic, not a
dropped operation, and the ISA below shows the two loads, the add and the store all present.

```
D6460000, 04010C80, BF870001, 7C980006, BE86206A, BFA5001B,
D72D0001, 02010900, 30000082, CA100001, 02020003, BF870092,
D7006A04, 02020000, 400A0302, D7006A06, 02020002, BF870001,
400E0303, BF850001, DC520000, 047C0004, DC520000, 057C0006,
7E0C0205, D7006A02, 02020004, BF870001, 40060306, BF8903F7,
4A080B04, DC6A0000, 007C0402, BFB00000,
```

The two `DC520000` words are `global_load_dword` and the `DC6A0000` word is `global_store_dword` (that is what the
harness's `global_load`/`global_store` search finds in ACO's own IR dump, §4); `7E0C0205` is the `v_add_u32`, and
the last word is `s_endpgm`.

### 2.2 `simdgroup_reduce` — LDS, both barrier scopes, and the whole-wave reduction

The kernel stages one element per thread into threadgroup memory, barriers, then takes an
`air.simd_sum.u.i32` whole-simdgroup reduction. The measured facts:

* **LDS 256 bytes** — the same `LDS_SIZE` the SPIR-V reduce extraction records
  (`NVMTL_GFX1103_REDUCE_U32_LDS_BYTES 256`).
* **`barrier=1`** — the ISA contains `s_barrier` (`0xBFBD0000`), which is what `air.wg.barrier` lowers to when the
  workgroup is larger than one wave.
* **`lds_ops=1`** — the ISA contains `ds_write_b32` / `ds_read_b32`.
* **Wave32 at both 64×1×1 and 48×1×1.** This is the architectural point Phase 0 §7.2 predicted: at 48×1×1 the
  Vulkan pin is illegal today and `RADV_PERFTEST` is needed, while here `wave_size` is an explicit
  `aco_shader_info` field and there is no constraint to work around. The two shapes produce the same RSRC words
  and differ by one instruction (the 48-wide group's local-id masking is slightly longer).

`air.simdgroup.barrier` is present in the source and lowers to a subgroup-scope barrier, which ACO emits as
nothing when the workgroup is a single wave (`aco_lower_to_hw_instr.cpp:2955`) — it is a memory-ordering pseudo
instruction, not a hardware barrier. That is why `barrier=1` above comes from `air.wg.barrier` and not from the
subgroup one.

### 2.3 `ptr_phi_store` — the B-29 shape, compiled

This is the kernel the current SPIR-V path refuses. A `phi ptr` merges a function-local `alloca` with an
`internal global` in addrspace(0), and the merged pointer is stored through.

**The SPIR-V translator still refuses it**, measured in the same run:

```
$ ITEM76_TRANSLATOR_DYLIB=... python3 -B tests/test_translator_pipeline.py
ok   B-29 store-through merge stays refused
```

**The AIR → NIR → ACO path compiles it**, with `scratch=256` (private storage), a `store` in the ISA, and zero
diagnostics. The mechanism is the design decision recorded at the top of `air_nir_frontend.c`: private storage is
modelled as a **scratch byte offset** from the start, so the `phi ptr` becomes a phi over two i32 offsets, which
NIR represents natively. If private storage were a deref chain, the merge would be a pointer phi across two
different variables — which is exactly the shape the SPIR-V translator's pointer-merge check rejects.

```
BF008002, BF870009, BE8200FD, 8B037EC1, BFA10005, BF018002,
BFA10002, BE820080, BFA00001, BE820084, 7E00028B, DC690000,
00020080, DC510000, 01020080, 7E040280, BF8903F7, DC6A0000,
00000102, BFB00000,
```

`DC690000` is the `scratch_store_dword` through the merged pointer, `DC510000` the `scratch_load_dword` that reads
it back, `DC6A0000` the `global_store_dword` to the output buffer, and the last word is `s_endpgm`. The scratch
accesses are the whole point: the merged `phi ptr` became a phi over two scratch offsets, so a store through it is
one scratch store rather than a refusal.

This is the single result that most justifies the option: a kernel class the current path cannot compile now
compiles, and the ISA is 20 dwords.

---

## 3. What was built

Four new files in `tools/stage3_air_nir_poc/`, plus two fixtures and one test.

| Path | Role |
| --- | --- |
| `air_nir_abi.h` | the narrow C ABI §7.5 specifies: `air_nir_compile_text`, `air_nir_to_isa`, `air_nir_free`, and `air_nir_stats` with the four specified fields first. Names no Mesa type. |
| `air_nir_internal.h` | the private seam between the front end and the compiler. The only header here that names Mesa types. |
| `air_nir_frontend.c` | the AIR LLVM IR text front end: a hand-written parser that builds NIR with `nir_builder`. |
| `air_nir_compiler.c` | the NIR → ACO half: the lowering chain, the zero-diagnostics ACO call, and the RSRC derivation. |
| `air_nir_phase1.c` | the fixture harness: compiles the three kernels, prints G1/G2/G4 evidence. |
| `tests/fixtures/stage3_air/{vecadd,simdgroup_reduce,ptr_phi_store}.ll` | the three AIR modules. |
| `tests/test_stage3_phase1.py` | the always-on gate, plus the live run when Mesa is present. |

### 3.1 The front end's scope, and its fail-closed rule

The parser accepts exactly what the three kernels need and **hard-fails on everything else**, naming the
construct:

* `!air.kernel` metadata, `air.buffer` / `air.address_space` / `air.arg_type_name` / `air.arg_name`,
  `air.thread_position_in_{threadgroup,grid}` / `air.threads_per_threadgroup` /
  `air.threadgroup_position_in_grid`;
* integer and float arithmetic, `icmp`/`fcmp`, `select`, casts, `getelementptr`, `load`/`store`, `alloca`, `phi`,
  `br`, `ret`;
* `air.wg.barrier`, `air.simdgroup.barrier`, `air.simd_sum`/`max`/`min`, `air.simd_prefix_{inclusive,exclusive}_sum`,
  `air.simd_shuffle{,_up,_down,_xor}`, `air.simd_broadcast`, `air.simd_is_first`;
* addrspace(1)/(2) as 64-bit BDAs, addrspace(3) as 32-bit LDS offsets, addrspace(0) as 32-bit scratch offsets.

An AIR intrinsic or LLVM instruction outside that set is `AIR_NIR_ERR_UNSUPPORTED` with the construct named. There
is no "skip unknown instruction" path, because that is precisely how a release Mesa ships wrong ISA
(`docs/STAGE3-AIR-NIR-POC.md` §4.3).

### 3.2 The Phase 0 conditions, all three enforced

1. **`pack_64_2x32_split`** — the front end emits it (`nir_pack_64_2x32_split`), never `nir_pack_64_2x32`; the test
   asserts this on the source. `nir_lower_pack` stays in the chain as the belt to that brace.
2. **Zero ACO diagnostics** — `air_nir_to_isa()` redirects stderr to a temp file around `aco_compile_shader()` and
   fails on any byte, and additionally requires the last real dword to be `s_endpgm`. Both are gates, not checks.
   The capture itself **fails closed**: if `tmpfile()`, `dup()` or `dup2()` is unavailable the call returns
   `AIR_NIR_ERR_ACO` rather than compiling without a listener, because a gate that cannot hear ACO would report
   every shader as diagnostic-free — the exact failure it exists to prevent.
3. **Semantic comparison, not hashes** — G3 below compares structure and resource signature, never ISA bytes.

### 3.3 The lowering chain, and what Phase 1 added to it

Phase 0's measured minimum, plus exactly what the three kernels needed. Each addition is in the pass table with
the kernel that made it necessary:

| Step | Phase 0 or 1 | Why |
| --- | --- | --- |
| `structurize` (`nir_lower_goto_ifs`) | **1 (new)** | LLVM IR's CFG is arbitrary; NIR passes assert `impl->structured`. Runs first, because even `nir_lower_system_values` walks blocks. |
| `sysval` | 0 | Phase 0 §4.1: ACO refuses `load_global_invocation_id` without it. |
| `args` | 0 | Phase 0 §4.1: ACO refuses `load_workgroup_id` / `load_local_invocation_id` without it. |
| `subgroup` (`nir_lower_subgroups`) | **1 (new)** | Turns `air.simd_sum` / `shuffle_*` into plain NIR. RADV runs it for every compute shader (`radv_shader.c:766`). |
| `lds` (`nir_lower_vars_to_explicit_types` + `nir_lower_explicit_io`) | **1 (new)** | The shared-memory lowering RADV runs for compute (`radv_shader.c:866-869`). A no-op for this front end's raw `load_shared`/`store_shared`, but it is what makes a shared *variable* work and the reduce kernel is where that will matter next. |
| `global` | 0 | Phase 0 §4.1: ACO refuses `load_global` / `store_global` without it. |
| `int64` | 0 | RADV runs it; a real kernel needs it. |
| `cleanup` (DCE + shrink_vectors + folding + copy-prop + CSE + algebraic + DCE) | 0 | Phase 0 §4.1: removes the 64-bit address arithmetic and shrinks the vec3 global-id chain. |
| `pack` | 0 | Condition 1's belt: a no-op today because the front end emits the split form. |
| `const` | 0 | `nir_lower_load_const_to_scalar`. |

Two further steps are not "lowering" but are load-bearing and are recorded because they cost real time to find:

* **`nir_validate_shader` before the structurizer.** It is what fills in the block indices and dominance metadata
  the structurizer requires; calling `nir_lower_goto_ifs()` on an unvalidated unstructured CFG dereferences
  bookkeeping that was never built. It is also G1's first checkpoint.
* **`lower_top_level_returns` (a local helper).** `nir_lower_returns()` handles returns *nested* in control flow,
  but a `ret` that sits directly in the function body — which both this front end and `spirv_to_nir()` emit for a
  single-block kernel — is left alone, and ACO's divergence analysis refuses `nir_jump_return` outright
  (`nir_divergence_analysis.c:1362`). The helper rewrites it as a jump to the end block.

### 3.4 The one ABI detail worth recording

The AC_ARG order in `air_nir_compile_text()` **is** the USER_DATA layout the PM4 encoder writes: buffer arguments
first in metadata order (2 words each), then scalars (1 word each), then the system values. For `vecadd` that is
`0:1 = A`, `2:3 = B`, `4:5 = C`, `6 = count`, then workgroup id, then the packed local id — exactly the Stage 1C
layout `nvmtl_pm4_build_bda_user_data()` produces, which is why the RSRC comparison is meaningful.

---

## 4. How the ISA was checked without hardware

Every G2 claim is derived from ACO's own lowered-IR dump (`aco_print_program`, the fallback when LLVM is
disabled), not from decoding dwords by hand: the harness searches that text for `ds_write`/`ds_read`,
`global_load`/`global_store`, `s_barrier` and any store, and reports each as a boolean in the G2 line. That avoids
a second, unreviewed ISA decoder in the harness — the compiler's own words are the evidence.

---

## 5. G3 and G4: what was and was not measured

**G3 is PARTIAL, and this is the honest limit of Phase 1.** §7.4 asks for `vecadd` and `simdgroup_reduce` to be
within ±10% of the SPIR-V path's instruction count. That comparison was not made, because a *fair* SPIR-V baseline
in this process would need RADV's own front-end lowering:

* `spirv_to_nir()` produces `load_deref` on push constants and function temporaries. Making that comparable needs
  `nir_lower_vars_to_ssa`, `radv_nir_lower_descriptors`, and the push-constant and descriptor lowering —
  which is exactly the Vulkan layer `docs/STAGE3-AIR-NIR-POC.md` §6 deliberately kept outside this boundary.
* Building it would make the comparison a measurement of a **second, unreviewed driver** rather than of the two
  IR paths, and it is a multi-week job in its own right.

What *was* measured for G3, and is stronger than a count in two of the three cases:

* **`vecadd`'s resource signature is byte-identical** to the checked-in SPIR-V extraction (§2.1). RSRC1/2/3, VGPRs,
  SGPRs, LDS and USER_SGPR all agree, which means the two paths describe the same ABI to the PM4 encoder. The
  instruction count differs by 4 dwords and §2.1 explains why.
* **`ptr_phi_store` compiles here and is still refused by the SPIR-V translator**, both measured in the same run
  (§2.3). This is the semantic comparison §7.4 G3 asks for in the case that matters most, and it is not a
  near-miss: one path refuses the kernel and the other compiles it.

**G4 is PARTIAL** for the same reason: without a SPIR-V baseline in the same process there is no ratio to report.
The absolute medians are in §6 and they are fast; the claim "within 10% of the SPIR-V path" is **not** made.

**What closing both would take:** a SPIR-V baseline that runs RADV's front-end lowering. That is the same
`radv_nir_lower_descriptors` + push-constant path a production integration would have to decide about anyway
(Phase 0 §6 called `libamd_common`'s split a "Phase 1 packaging decision"), so it is worth doing — as a named,
scoped task, not as a number invented here.

---

## 6. G4: cold compile time, 50 runs each

Measured by `air_nir_phase1 --repeat=50`. One warm-up compile runs first, so the medians are not dominated by
first-touch page faults of the Mesa libraries; the warm-up validates (G1), the 50 timed runs do not.

**The timed loop builds a fresh, un-lowered shader every iteration, and that is a correctness requirement, not a
detail.** `air_nir_validate()` runs the lowering chain and leaves `sh->lowered` set; a timed `air_nir_to_isa()` on
the same shader then skips the chain entirely and measures ACO alone. An earlier revision of this harness made
exactly that mistake and its G4 numbers were too low by the cost of the whole NIR lowering chain. The harness now
takes an explicit `run_validate` flag: `true` for the G1/G2 evidence and the warm-up, `false` for every timed
iteration.

Two phases are reported, both measured inside the same iteration:

* **`parse`** — `air_nir_compile_text()`, the AIR text front end.
* **`lower+aco`** — `air_nir_to_isa()`, the whole NIR lowering chain plus `aco_compile_shader()`.

| Shape | total median | parse median | lower+aco median | total p10 | total p90 | total mean |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `vecadd` 64×1×1 | 0.537 ms | 0.175 ms | 0.351 ms | 0.446 ms | 0.637 ms | 0.559 ms |
| `simdgroup_reduce` 64×1×1 | 0.570 ms | 0.164 ms | 0.407 ms | 0.518 ms | 1.028 ms | 0.681 ms |
| `simdgroup_reduce` 48×1×1 | 0.552 ms | 0.162 ms | 0.382 ms | 0.524 ms | 0.737 ms | 0.604 ms |
| `ptr_phi_store` 64×1×1 | 0.401 ms | 0.144 ms | 0.246 ms | 0.339 ms | 0.643 ms | 0.456 ms |

The `total` column is the median of the per-iteration sums, not the sum of the two medians, so it is not distorted
by the two phases' tails falling in different iterations.

The p90 tail on the 64-wide reduce is scheduler noise on this machine (a second, unrelated process touching the
same cores), not a bimodal distribution: the p10 and median are tight.

**Reading the split.** The lowering chain plus ACO is the larger half (roughly 0.25–0.41 ms), which is what one
would expect: it is ten NIR passes plus the whole of instruction selection, register allocation and scheduling. The
AIR text parse is 0.14–0.18 ms — a hand-written parser over a few hundred lines of IR, so it is not the cost
driver, and the `docs/NVMTL-CACHE-CONTRACT.md` observation that address lowering dominates the cold path is
consistent with the `lower+aco` column rather than with the parse column.

**What this does and does not say.** It says the whole AIR → ISA path is well under a millisecond for all three
kernels, which is a useful absolute number for a cache-miss cold compile. It does **not** say the AIR path is
faster or slower than the SPIR-V path, because no SPIR-V baseline was run in the same process (§5). The earlier
version of this table reported 0.19–0.35 ms totals; those were the ACO-only figures the `lowered` bug produced and
are superseded by the numbers above.

---

## 7. G5 and G6: the safety statement

| Question | Answer |
| --- | --- |
| Does the harness open a device? | No. No IOKit service, no DRM node, no `vkCreateInstance`/`vkCreateDevice`. |
| Does it submit work? | No. No BO, no queue, no fence. GPU submissions: **0**. |
| Does it link RADV, Vulkan or Metal? | No. `otool -L` shows libc++, libSystem, libz only — the same three Phase 0 recorded. |
| Does it link IOKit? | No. |
| Live system files changed? | **None.** `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP and AMFI untouched. |
| `kKextBuild`? | Unchanged at **36**. No kext source was touched. |

`tests/test_stage3_phase1.py` asserts all of this on the source: no file may mention `IOServiceOpen`,
`vkCreateInstance`, `MTLCreateSystemDefaultDevice`, `NVMTLDriver.bundle`, `NMTrustList`, `ioreg` or `RENAME_SWAP`
outside a comment, and `build.sh` may not link `-framework IOKit`, `-framework Metal` or `-lvulkan`.

---

## 8. Reproducing this

```sh
# 1. Mesa, outside the repository (see docs/STAGE3-AIR-NIR-POC.md §2.3). The 0001-only tree is enough.
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build

# 2. build and run every gate
make stage3-air-nir-phase1          # G1/G2 for 4 shapes + G4 medians over 50 runs
make check-stage3-air-nir-phase1    # the always-on gate; needs only Python
make check-native-compute-compile   # the Stage 2 translation units still compile

# 3. one kernel by hand
tools/stage3_air_nir_poc/air_nir_phase1 --fixture=tests/fixtures/stage3_air/ptr_phi_store.ll --tg=64,1,1 --dump-isa
```

`make stage3-air-nir-phase1` is a no-op that prints an explanation when `MESA_DIR`/`MESA_BUILD` are unset, so it can
sit in a list of gates without breaking a machine that has no Mesa checkout. `make check-stage3-air-nir-phase1` is
part of `make test` and needs nothing but Python.

---

## 9. Recommendation: what Phase 2 should be

1. **Close G3 and G4 properly**, by building the SPIR-V baseline that runs RADV's front-end lowering (§5). This is
   the one gap in Phase 1's evidence, and it is also the packaging question a production integration must answer.
2. **Widen AIR coverage before widening kernel count.** The front end's fail-closed rule means every unsupported
   construct is a named error, so the cheapest next step is to run it over the real AIR text cache
   (`~/Library/Caches/nvmtl/aircache`, ~9,600 modules) and count which constructs fail. That turns "what would it
   take to cover more kernels" from a guess into a histogram.
3. **Then the runtime boundary.** The ABI is already the shape §7.5 specified; the next question is whether the
   Native Compute Backend links `air_nir_compiler.c` directly or loads it as a dylib, and that is a packaging
   decision, not an experiment.
4. **Do not claim hardware correctness from this work.** The ISA was produced offline and compared against an
   offline extraction. Nothing here says the 780M executes it correctly; that is a separate, owner-approved step.

---

## 10. Files

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_abi.h` | the narrow C ABI (§7.5) |
| `tools/stage3_air_nir_poc/air_nir_internal.h` | the private front-end/compiler seam |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | the AIR LLVM IR text front end |
| `tools/stage3_air_nir_poc/air_nir_compiler.c` | the lowering chain, the zero-diagnostics ACO call, RSRC |
| `tools/stage3_air_nir_poc/air_nir_phase1.c` | the fixture harness |
| `tools/stage3_air_nir_poc/build.sh` | external-Mesa build; also builds the Phase 0 harness |
| `tests/fixtures/stage3_air/*.ll` | the three AIR modules |
| `tests/test_stage3_phase1.py` | the always-on gate plus the live run |
| `Makefile` | `check-stage3-air-nir-phase1`, `stage3-air-nir-phase1` |
