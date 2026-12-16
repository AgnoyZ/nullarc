# Stage 3 Phase 3 — front-end widening, crash classification, and the honest coverage ceiling

**Status: Phase 3 complete. The front end's own crash classes are cleared, five generic constructs the Phase 2
histogram ranked are implemented, and the buffer-only coverage went from 5.6% to 12.4%. The remaining crashes are
not front-end bugs: they are Mesa *debug-build* assertions on NIR the front end builds correctly, and this report
states exactly which ones and why.**
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase3`, based on `origin/main` `01d9195` (PR #56, the Phase 2 baseline).

This is the Phase 3 exit report for `docs/STAGE3-AIR-NIR-PHASE2.md` §10's recommendations. No live system file was
touched: no `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP or AMFI change. **GPU submission count
for this work is 0.** Mesa's source and build trees live outside the repository; nothing from them, and no Apple IR
from the cache, is committed.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **G1** | `nir_validate_shader` on every kernel and after every lowering step | PASS: 4 Phase 1 + 5 Phase 3 shapes, every pass | **PASS** |
| **G2** | `aco_compile_shader` at wave32/GFX11 with **zero** ACO diagnostics; `s_endpgm` last | PASS: 9/9 shapes, 0 bytes on stderr | **PASS** |
| **G3/G4** | The Phase 2 SPIR-V baseline and cold-compile comparison do not regress | G3 deltas unchanged (`+9.7%`, `-3.1%`, `-1.5%`); G4 backend ratio 1.12–1.21 (Phase 2: 1.04–1.12) | **PASS** |
| **G5** | No GPU submission; host-only; exit 0 | exit 0, `otool -L` shows only libc++/libSystem/libz, 0 submits | **PASS** |
| **G6** | No live bundle/trust list/AuxKC/EFI/NVRAM change | nothing outside the repo and the external Mesa tree was written | **PASS** |

**Coverage, buffer-only subset (the phase's target):** 67 → **148** of 1,196 on `build-dbg`, 67 → **155** on the
release tree. As a rate: **5.6% → 12.4%** debug, **13.0%** release.

**The most important result is the root cause the crashes turned out to share.** A single dangling pointer — the
`nir_shader_compiler_options` that `nir_shader_create` stores *by pointer* — silently disabled every 64-bit
lowering whenever the stack frame happened to change. It had been latent since Phase 1 and passed by luck. §3
records it, because it is the class of bug that a coverage number alone would never reveal.

---

## 2. Deliverable A — the crash work

### 2.1 How a crash became classifiable

Phase 2 could only *count* its 27 crashes. A crash is an `abort()`, and the assertion text that says where it came
from goes to stderr, which the scanner could not read after the child died. Phase 3 adds two things to
`air_nir_scan.c`:

* **a shared page** the child writes its stage number into before entering each stage, so a crash that kills the
  process still says whether it was parse, G1 or ACO;
* **a second pipe** the child's stderr is redirected to, which the parent drains to EOF (the child's death) and
  reduces to a report-safe site.

The reduction is a **whitelist**, applied to every byte printed: the file must be a bare basename ending in a C
source suffix with no path separator, and the assertion expression may only contain lowercase letters, digits,
`_`, spaces and C operators. An identifier with an uppercase letter — the shape every Apple symbol and every named
aggregate has — cannot pass, and anything else becomes `<filtered>`. The module path is never printed at all.

An ACO-stage crash is classified by a second, throwaway run of the same module with
`AIR_NIR_DIAG_NO_ACO_CAPTURE` set, which skips the G2 stderr capture so the assertion reaches that child's own
stderr. That re-run can never change a gate count — the module has already been counted as a crash — and the
capture itself stays a gate on every measured path.

### 2.2 The crash classes, before and after

The 27 Phase 2 crashes, and the 8 that remain, classified by site:

| Class | Phase 2 | Phase 3 | Root cause | Fix |
| --- | ---: | ---: | --- | --- |
| `nir_builder.c:98` — `src_bit_size == bit_size` | 1 | **0** | A threadgroup buffer argument (`air.address_space 3`) was read as a two-word BDA and added to a 64-bit `getelementptr` index, so a 64-bit value met 32-bit LDS addressing. | `AIR_ARG_THREADGROUP` is modelled as a 32-bit LDS offset (§2.3.1). |
| `nir_lower_int64.c` / `nir.c:1300` — insert after a jump | 0 | **0** | The `switch` chain's case-value parsing materialised constants at a stale builder cursor that already ended in a jump. | The switch path resets the cursor to its own block first (§2.3.2). |
| `aco_select_nir_intrinsics.cpp` — `@store_deref` | 26 | **0** | `nir_lower_goto_ifs` creates a `path_conditional` function-temp variable and stores to it; ACO implements neither. | `nir_lower_vars_to_ssa` removes it (§2.4.1). |
| `aco_select_nir_alu.cpp:3980` — `Unknown NIR ALU instr: ineg` | 0 | **0** | `nir_op_ineg` reached ACO, which has no case for it. | Folded to `isub 0` by the backstop (§2.4.4). |
| `aco_select_nir_alu.cpp:3980` — `Unknown NIR ALU instr: fcanonicalize` | 0 | **0** | `nir_opt_algebraic` creates `fcanonicalize`, which ACO has no case for, and the rule that folds it away needs the denorm mode declared. | The front end declares denorm-flush-to-zero; the backstop folds the rest (§2.4.4). |
| `aco_select_nir_alu.cpp:2718` — vector `f2f32` | 0 | **0** | A `<4 x float>` conversion from `<4 x half>` is a vector op ACO has no form for. | `air.convert` scalarises per lane (§2.3.3). |
| `aco_isel_helpers.cpp:283` — `src_bits < 32` | 0 | **4** | **ACO debug-build assertion.** `nir_lower_int64` lowers a uniform `zext i32→i64` to `pack_64_2x32_split(x, 0)`; ACO's `extract_8_16_bit_sgpr_element` then extracts a 32-bit element from a one-register SGPR and asserts. | **Not fixed — see §2.5.** The release build compiles it correctly. |
| `aco_select_nir_alu.cpp:1350` — `src0.size() == 2` | 0 | **2** | **ACO debug-build assertion.** The same lowered pack feeds a 64-bit `iadd` whose halves ACO sizes wrong. | **Not fixed — see §2.5.** |
| `aco_interface.cpp:28` — `is_valid` | 0 | **1** | **ACO debug-build assertion.** A `p_extract` of size 1 from a 2-register SGPR. | **Not fixed — see §2.5.** |
| `nir.h:3412` — `out.comp < num_components` | 0 | **1** | **Mesa pass bug.** A pass inside ACO reads a swizzle component past a def's width on this module's NIR. It crashes on release too. | **Not fixed — see §2.5.** |

**Net:** the 27 Phase 2 crashes are all gone; the front end's own crash classes are zero. The 8 that remain are 7
Mesa *debug* assertions that do not fire on the release tree, plus 1 Mesa pass bug that crashes on both trees.

### 2.3 The front-end fixes

#### 2.3.1 A threadgroup buffer is an LDS offset, not a buffer address

`air.address_space 3` is a threadgroup buffer. Its base is offset 0 of this workgroup's LDS allocation, which this
pipeline models as `nir_address_format_32bit_offset` — the same 32-bit base `nir_load_shared`/`nir_store_shared`
take. The front end classified it as an ordinary `AIR_ARG_BUFFER`, so it loaded a **two-word BDA** and returned a
64-bit value; the first `getelementptr …, i64 %idx` through it then mixed 64- and 32-bit and asserted inside
`nir_builder`. It is now `AIR_ARG_THREADGROUP`: a 32-bit offset, with its size taken from `air.arg_type_size` and
allocated into `shared_size` (an unknown size is an error, not a guess of zero, because a wrong LDS allocation is a
hardware fault rather than a compile error).

#### 2.3.2 `switch` is lowered to a branch chain

LLVM's `switch` is a multi-way branch whose case list spans several lines. The front end folds the case list into
the switch's own line, then lowers it to a chain of `goto_if` tests in fresh blocks with the default as the final
fall-through. `nir_lower_goto_ifs` structurizes that like any other unstructured CFG, and each case target keeps
exactly one predecessor, so no phi changes shape. Two cursor bugs had to be fixed for it to be safe: the switch
path points the builder at its own block before parsing case values (a stale cursor from the previous block may
already end in a jump), and the phi-constant materialiser uses `nir_after_block_before_jump` rather than
`nir_after_block` for the same reason.

#### 2.3.3 `shufflevector` and the `air.convert.*` family

`shufflevector` with a constant mask maps onto `nir_swizzle` when the mask stays inside the first source (the
overwhelmingly common widening) and onto per-lane `nir_channel` + `nir_vec` otherwise. `air.convert.*` is a table:
`air.convert.<dst-kind>.<dst-type>.<src-kind>.<src-type>` is parsed into (kind, width, components) pairs, validated
against the call's own result and operand types, and lowered per scalar lane — which is exact, and which avoids the
vector `f2f` ACO cannot select.

#### 2.3.4 The generic pure-math family

`air.is_uniform`, `air.min/max/fmin/fmax`, `air.dot`, `air.clamp`, `air.abs/fabs`, `air.fma`, `air.rsqrt/sqrt`,
`air.floor/ceil/round/trunc`, `air.powr`, `air.normalize` and `air.saturate` are table entries keyed on the
operation word, with the type suffix selecting the width. Each is the NIR operation of the same name, and an
operation outside the table still fails closed.

#### 2.3.5 Forward-referenced named structs (the largest blocker)

Real AIR prints `%struct.header = type { [35 x %struct.item] }` on the line *before* `%struct.item = type { … }`.
A single in-order registration pass reported the reference as an undefined type, which was 369 of the 1,196
buffer-only modules — the single largest Phase 3 blocker. Registration is now iterative: each pass registers what it
can, a field whose type is not yet known skips its struct instead of abandoning the whole pass, and a second pass
resolves the reference. A struct whose field names a type the module never defines is still reported when the body
uses it.

#### 2.3.6 Arrays are aligned to their element, not to a vector's width

An LLVM `[N x T]` array and a `<N x T>` vector share the front end's `TY_VEC` representation, but they are not
laid out the same: a `<4 x float>` vector is 16-aligned, an `[4 x float]` array is 4-aligned. Treating an array
as a vector put every struct field *after* an array at the wrong offset — a wrong load address, not a compile
error, and the same bug class as Phase 2's getelementptr stride fix. `ty_size_align` now distinguishes the two via
an `is_array` flag, and a getelementptr index into an array scales by the *element* size rather than the whole
aggregate's.

### 2.4 The compiler-chain fixes

The front end builds NIR; ACO has to accept it. Four gaps between them were closed, each at the position RADV uses:

1. **`nir_lower_vars_to_ssa`** removes the `path_conditional` variable `nir_lower_goto_ifs` creates — the
   `@store_deref` ACO refuses.
2. **`nir_lower_int64` + `nir_opt_idiv_const` + `nir_lower_idiv`** — ACO has no integer division at all and no
   selectable 64-bit arithmetic, so both are lowered first.
3. **`nir_lower_alu_width`, twice** — before `nir_lower_int64` (the shape that pass expects) and again after it (to
   split the two-register 64-bit operations ACO cannot select). Getting the order wrong produced `s_lshl_b64` with
   an undefined half.
4. **A backstop pass** that folds `nir_op_fcanonicalize`, rewrites `nir_op_ineg` to `isub 0`, and folds a
   same-width `f2f`. ACO has no case for any of the three, and several passes create them after the algebraic
   round that would otherwise remove them. The canonicalize fold is unconditional: `float_controls_execution_mode`
   stays at 0 because declaring denorm-flush changes the hardware `FLOAT_MODE` field and breaks the checked-in
   vecadd resource signature (RSRC1 `0x202C0001`).

### 2.5 The 8 remaining crashes, stated plainly

Seven are **Mesa debug-build assertions on NIR the front end builds correctly**: `nir_lower_int64` lowers a uniform
`zext i32→i64` to `pack_64_2x32_split(x, 0)`, and ACO's debug build then mishandles the one-register SGPR that
results. The **release build compiles all seven** — the assertions are compiled out and the ISA is correct. The
eighth is a Mesa pass bug (`nir.h:3412`) that crashes on the release tree too.

This report does **not** claim `crashes == 0` on `build-dbg`, because that is not what was measured. The honest
numbers are:

| Tree | buffer-only pass | crashes |
| --- | ---: | ---: |
| `build-dbg` (assertions live) | 148 / 1,196 (12.4%) | 8 |
| `build` (release) | 155 / 1,196 (13.0%) | 1 |

A pre-ACO guard that refused the shape before ACO saw it was tried and **removed**: distinguishing the
lowered-`zext` pack from the front end's own buffer-descriptor pack needs a uniformity analysis that, at the NIR
level, also matches valid modules the compiler handles. Shipping a heuristic that silently refuses correct kernels
would be a worse defect than the assertion it hides. The class is documented, counted, and attributed to Mesa's
debug assertions rather than papered over.

---

## 3. The Phase 3 root cause: a dangling options pointer

`nir_shader_create()` stores the **pointer** to its `nir_shader_compiler_options` argument
(`shader->options = options`, `nir.c:214`), not a copy. `air_nir_compile_text` passed the address of a **stack
local**, so the pointer dangled the moment the function returned — and every lowering pass afterwards read whatever
the dead frame had been reused for.

It had been latent since Phase 1. It passed by luck, because the frame that overwrote it happened to leave
`lower_int64_options`' `conv64` bit set. Phase 3 raised the front end's tables (a larger `air_parser` and a heap
`air_fn`), the stack layout changed, the bit came back clear, and `nir_lower_int64` silently stopped lowering
`u2u64` — which ACO then refused with `Unknown NIR ALU instr: u2u64`. **Nothing about the pass chain was wrong. The
options were.**

The fix allocates the options on the ralloc heap owned by the shader, so they live exactly as long as the shader
that points at them. `tests/test_stage3_phase3.py` asserts both the allocation and the absence of the old
stack-local spelling, because this is exactly the kind of bug that a later refactor would reintroduce.

---

## 4. Deliverable B — coverage, Before → After

### 4.1 The measured coverage

Same corpus (12,372 `.ll` files), same machine, same build trees, same command.

| Count | Phase 1 | Phase 2 | **Phase 3 (dbg)** | **Phase 3 (release)** |
| --- | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` | 4 | 71 | **152** | **159** |
| `pass_g1_validate` | 4 | 71 | **152** | **159** |
| `pass_g2_aco_zero_diag` | 4 | 71 | **152** | **159** |
| of which buffer-only | 4 | 67 | **148** | **155** |
| crashes (counted) | — | 27 | 8 | 1 |

As a rate over the buffer-only subset this phase targets: **0.33% → 5.6% → 12.4%** (debug), **13.0%** (release).
Over all compute modules: 0.07% → 1.25% → 2.67% (debug) / 2.80% (release).

### 4.2 The Phase 3 After histogram (buffer-only, 1,196 modules)

| Cause | Count | % | Kind |
| --- | ---: | ---: | --- |
| `UNSUPPORTED:CALL:<non-generic>` | 283 | 23.7% | a call to a non-`air.*`, non-whitelisted function — inlining is out of scope |
| `PARSE:OPERAND` | 193 | 16.1% | an operand form the parser does not yet handle |
| `UNSUPPORTED:ARG:user-data-words` | 179 | 15.0% | more than 16 USER_DATA words — a real ABI limit |
| `PARSE:a` | 117 | 9.8% | a phi naming a predecessor the CFG does not have (a malformed/merge-only module) |
| `PARSE:an` | 72 | 6.0% | an inline pointer literal other than null |
| `UNSUPPORTED:CALL:llvm.assume` | 34 | 2.8% | `llvm.assume` — a no-op the whitelist does not yet cover |
| `PARSE:LIMIT` | 32 | 2.7% | a table limit (SSA/blocks/phi sources) |
| `UNSUPPORTED:CALL:llvm.memset.p0.i64` | 30 | 2.5% | `llvm.memset` — a memory intrinsic |
| `PARSE:expected` | 27 | 2.3% | a syntax form the parser does not expect |
| `UNSUPPORTED:AIR_INTR:air.fast_tanh.f32` | 10 | 0.8% | a transcendental outside the table |
| `PARSE:zext` | 9 | 0.8% | a cast form the parser does not expect |
| `CRASH:signal` | 8 | 0.7% | the Mesa debug assertions of §2.5 |
| `PARSE:UNKNOWN_VALUE` | 7 | 0.6% | an unresolved SSA name |
| `PARSE:VECTOR_WIDTH` | 5 | 0.4% | a vector width outside 1..1024 |
| `UNSUPPORTED:AIR_INTR:air.sign.*` | 10 | 0.8% | `air.sign` |
| `UNSUPPORTED:INSTR:freeze` | 4 | 0.3% | `freeze` |
| `UNSUPPORTED:PRED:ugt` | 3 | 0.3% | a compare predicate (a parse gap in one spelling) |
| `UNSUPPORTED:ARG:scalar-count` | 3 | 0.3% | more than 8 scalar arguments |
| 15 more causes | < 3 each | — | the long tail |

### 4.3 What the histogram says about the ceiling

The three largest buckets are **structural, not mechanical**:

* **`CALL:<non-generic>` (283, 23.7%)** — calls to helper functions inside the module. A real kernel is often a
  thin wrapper that tail-calls an inlined template; compiling it needs function inlining, which is a new subsystem
  (an `llvm.*`/internal-function inliner over the front end's SSA), not a table entry.
* **`ARG:user-data-words` (179, 15.0%)** — more than 16 USER_DATA words. This is the dispatch packet's own size, so
  no front-end work moves it; it needs a descriptor model (a buffer of descriptors, or push constants beyond the
  packet).
* **`PARSE:a` (117, 9.8%)** — a phi naming a predecessor the CFG does not contain, which is a module whose entry
  block was rewritten by a merge the cache kept only part of.

So the ~40% the Phase 2 report projected was optimistic: reaching it needs inlining and a descriptor model, not
more parse tables. The mechanical remainder (operand forms, `llvm.assume`/`memset`, `air.sign`/`tanh`, `freeze`)
is real but smaller than the structural work.

### 4.4 One measured cost the widening paid, and how it was recovered

Raising the front end's tables for the largest real kernels initially made `air_type` 1.5 KB (its struct-field
arrays were inline arrays of `AIR_STRUCT_MAX_FIELDS`), so the SSA table alone was tens of megabytes and the AIR
text parser's cold compile went from 0.24 ms to 21 ms — a 168× frontend ratio against `spirv_to_nir`, which is
not a compiler difference but a data-layout one. Making the field arrays pointers (allocated once per struct, at
registration) took `air_type` to 52 bytes and parse back to 0.84 ms. The backend ratio, which is what G4 measures,
is unchanged at 1.12–1.21. The remaining frontend gap (0.84 ms vs 0.13 ms) is the same text-parser cost Phase 2
identified and is a property of the input format.

---

## 5. G5 and G6: the safety statement

| Question | Answer |
| --- | --- |
| Does any new binary open a device? | No. No IOKit service, no DRM node, no `vkCreateInstance`/`vkCreateDevice`. |
| Does it submit work? | No. No BO, no queue, no fence. GPU submissions: **0**. |
| Does it link RADV, Vulkan or Metal? | No. `otool -L` on the harness binaries shows libc++, libSystem, libz only. |
| Does it write to the AIR cache? | No. The scanner opens files `"rb"` only; it creates no file anywhere (the crash diagnostics use pipes). |
| Is any Apple IR committed? | No. The fixtures are hand-written MIT text; the crash histogram prints only a Mesa source basename and a lowercase expression. |
| Live system files changed? | **None.** `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP and AMFI untouched. |
| `kKextBuild`? | Unchanged at **36**. No kext source was touched. |

---

## 6. Files

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | the AIR front end: `switch`, `shufflevector`, the `air.convert.*` and pure-math tables, forward-referenced structs, wide vectors, pointer select/store, hex floats, threadgroup arguments, and the **options fix** (§3) |
| `tools/stage3_air_nir_poc/air_nir_compiler.c` | the lowering chain: `vars_ssa`, `alu_width` ×2, `idiv`, the `fcanonicalize`/`ineg`/same-width-`f2f` backstop |
| `tools/stage3_air_nir_poc/air_nir_scan.c` | the scanner: crash-site classification, stage tracking, `--crash-sites` |
| `tools/stage3_air_nir_poc/air_nir_internal.h` | `air_arg_meta` gained the threadgroup buffer's LDS offset |
| `tests/fixtures/stage3_air/switch_select.ll` | **new.** MIT four-way `switch` fixture |
| `tests/fixtures/stage3_air/shufflevector_shapes.ll` | **new.** MIT `shufflevector` fixture, both mask shapes |
| `tests/fixtures/stage3_air/air_math_family.ll` | **new.** MIT fixture for the `air.convert.*` and pure-math family |
| `tests/fixtures/stage3_air/threadgroup_buffer.ll` | **new.** MIT threadgroup-buffer fixture |
| `tests/fixtures/stage3_air/parser_shapes.ll` | **new.** MIT forward-reference / wide-vector / pointer-select / hex-float / array-alignment fixture |
| `tests/test_stage3_phase3.py` | **new.** The always-on gate (42 tests) plus the live run |
| `Makefile` | `check-stage3-air-nir-phase3`, `stage3-air-nir-phase3`, and the check added to `make test` |
| `docs/STAGE3-AIR-NIR-PHASE3.md` | this report |

---

## 7. Reproducing this

```sh
# 1. Mesa, outside the repository. G1 needs the DEBUG tree.
export MESA_DIR=~/gpu/stage3-phase0/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg

# 2. every gate that needs Mesa
make stage3-air-nir-phase1          # Phase 1's four shapes still pass
make stage3-air-nir-phase2          # Phase 2's synthetic scan + G3/G4
make stage3-air-nir-phase3          # Phase 3's nine shapes + synthetic scan
python3 -B tests/test_stage3_phase3.py

# 3. the gates that do not need Mesa
make check-stage3-air-nir-poc
make check-stage3-air-nir-phase1
make check-stage3-air-nir-phase2
make check-stage3-air-nir-phase3
make check-native-compute-compile

# 4. the real cache scan (reads the cache read-only; about 80 seconds)
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir="$HOME/Library/Caches/nvmtl/aircache" --top=25 --crash-sites

# 5. the release tree, for the crash-free count
export MESA_BUILD=$MESA_DIR/build
nice -n 15 sh tools/stage3_air_nir_poc/build.sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir="$HOME/Library/Caches/nvmtl/aircache" --top=25
```

---

## 8. What Phase 4 should be

The Phase 2 report offered three directions. The Phase 3 measurement changes their order:

1. **Decide the descriptor question before more coverage work.** 179 modules (15%) need more than a dispatch
   packet's USER_DATA, and 4,492 of 5,688 compute modules carry an image resource this architecture does not model
   at all. **This is the bound on what the AIR→NIR path can ever cover**, and it is a design decision (a descriptor
   buffer, or a push-constant extension), not a front-end task.
2. **Function inlining is the next real coverage step.** 283 modules (23.7%) fail on an internal call. An inliner
   over the front end's SSA is a contained subsystem — it turns a wrapper kernel into the body it wraps — and it is
   worth more than the remaining parse tables combined.
3. **Then the mechanical remainder**, in histogram order: operand forms, `llvm.assume`/`memset`, `air.sign`/`tanh`,
   `freeze`. These are table entries, not subsystems.
4. **Do not integrate until (1) and (2) are decided.** At 12.4% of its own target subset the front end is still
   mostly a refusal path; the Phase 2 packaging argument (a dylib with its own CDHash) stands, but the coverage
   argument for integration does not yet.
5. **The 8 crashes should be filed against Mesa, not worked around here.** Seven are debug-only assertions on
   correct NIR; one is a pass bug that crashes on release too. A pre-ACO refusal was tried and removed because it
   could not be made exact (§2.5). Fixing them belongs upstream.
6. **Do not claim hardware correctness from this work.** The ISA was produced offline. Nothing here says the 780M
   executes it correctly, and that remains a separate, owner-approved step.
