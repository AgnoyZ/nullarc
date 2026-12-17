# Stage 3 Phase 4B — module-internal helper inlining, the overflow argument-table ABI, and the mechanical widening

**Status: Phase 4B complete. The inliner, >16-word argument-table ABI and mechanical widenings pass 12/12
`--dry-run` on both Mesa trees, buffer-only coverage rose 12.4% → 27.6% debug / 13.0% → 30.2% release, and
all 12 cases — including Case 11 `helper_inline_basic` and Case 12 `wide_arg_buffer` — are bit-exact on the
live 780M on both `mesa-min/build-dbg` and `mesa-min/build` with 0 fault counters and WindowServer PID 204
unchanged. The first hardware attempt of Case 12 exposed a real ABI defect (USER_DATA SGPR registration order)
that hung the GPU and was fixed in `f185005`; §5.2 records the root cause, the fail-closed invariant added,
and the verified rerun.**
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase4b`, based on `origin/main` `59ee55e` (PR #58/#59, the Phase 0–4A baseline).

No live system file was modified: `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI and
`PhxBringup.kext` (`kKextBuild = 36`) are untouched. No sysctl, kill switch or boot script was changed. All
builds and corpus scans were run with `nice -n 15`.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Inliner** | module-internal helper calls inlined; recursion/depth/budget fail closed as `AIR_NIR_ERR_UNSUPPORTED` | `helper_inline_basic.ll` (3-level chain, multi-ret phi, tail call, pointer/scalar args, helper `alloca`) G1+G2 PASS; recursion/depth/budget refusals covered by contract tests | **PASS** |
| **Overflow arg table** | `<=16` words keep the direct layout byte-for-byte; `>16` words / `>8` buffers / `>8` scalars switch to `USER_DATA[0:1]` table GPUVA (`user_sgpr = 2`) | Phase 4A 10 cases' RSRC1/2/3 and ISA unchanged; `wide_arg_buffer.ll` (9 buffers + 4 scalars = 22 words) `user_sgpr=2`, `uses_arg_buffer=1`, `arg_buffer_bytes=88` | **PASS** |
| **Mechanical widening** | `llvm.assume`, constant-small `llvm.memset`/`memcpy`, `air.sign`, `freeze`, `fcmp ugt`, operand attrs, scalar cast gap, splat, aggregate values | all implemented fail-closed; `p4b` synthetic fixtures + full corpus | **PASS** |
| **G1** | `nir_validate_shader` on every kernel and after every lowering step | all 10 synthetic fixture files (3 Phase 1 + 5 Phase 3 + 2 Phase 4B; 12 shapes), both trees | **PASS** |
| **G2** | `aco_compile_shader` wave32/GFX11, zero diagnostics, `s_endpgm` last | 10/10 fixture files, 0 bytes stderr, both `build-dbg` and `build` | **PASS** |
| **Offline dry run** | 12 cases compile, G1, G2, PM4 encode, CP walk, arg-table layout; no device | **12/12 PASS** on `build-dbg` and `build` | **PASS** |
| **Coverage (buffer-only)** | full 12,372-module cache scan, `build-dbg` and `build` | **330 / 1,196 (27.6%)** debug; **361 / 1,196 (30.2%)** release | **PASS** |
| **Front-end crashes** | no new front-end crash class | **0** parse/G1 front-end crashes (all remaining aborts are Mesa ACO debug assertions, §5) | **PASS** |
| **Live hardware 12/12** | 12/12 bit-exact on 780M, 0 faults, WindowServer PID unchanged | **12/12 PASS on both `build-dbg` and `build`**: all output words bit-exact (4096/4096, 64/64, 256/256, …), 0 fault counters preflight/per-submit/post-run, WindowServer PID **204** unchanged, gates **1/1/1/1/1** | **PASS** |

---

## 2. Deliverable 1 — module-internal helper inliner (`air_nir_frontend.c`)

### 2.1 Where it sits

The front end is a line-oriented LLVM-IR-text parser: `build_function()` receives the entry body as text lines
and lowers them block by block. Inlining therefore happens **on the text, before the body is split into
blocks**, in `register_module_functions()` + `inline_module_body()` / `inline_expand_lines()` /
`inline_expand_call()`:

1. `register_module_functions()` scans every `define ... @f(...) { ... }` in the module (not only the
   `!air.kernel` entry), records its parameter names and types and its body lines. `declare`-only symbols are
   not registered, so they remain fail-closed external calls.
2. A call line (`call`, `tail call`, `musttail call`, with any calling-convention hints) to a registered helper
   is expanded in place:
   * each actual argument is bound to the helper parameter by an identity instruction
     `%__inl<scope>_p<i> = bitcast <arg-type> <arg-value> to <arg-type>`, emitted at the call site. This keeps
     the argument's own declared type (needed for pointer address spaces 0/1/2/3, scalars and vectors) and
     avoids textual type substitution inside the helper body;
   * every SSA name and block label of the helper body gets a unique `__inl<scope>_` prefix. Named aggregate
     types (`%struct.*`, `%class.*`, …) are module-scope type names and are **not** renamed; a branch or phi
     predecessor that names LLVM's implicit unnamed entry block (`%<unnamed-arg-count>`) maps to the synthesised
     `__inl<scope>_entry` block;
   * the caller block is split: bindings + `br label %entry`, the renamed helper body, then a fresh
     `__inl<scope>_cont` block. Each `ret <value>` in the helper becomes `br label %cont` and contributes a
     source to a `phi` at the continuation that defines the call's destination SSA value; `ret void` becomes a
     plain branch. `unreachable` remains a terminator;
   * successor phis whose predecessor was the split caller block are re-pointed at the continuation label
     (`phi_rewrite_pred()`), and calls in nested helpers are expanded recursively in the same pass;
   * an `alloca` inside a helper is parsed normally after expansion, so `alloc_scratch()` gives each expansion
     its own independent offset in the shader's scratch area (`helper_inline_basic` reports scratch = 256 B/wave
     for its inlined `alloca i32`).
3. **Fail-closed boundaries** (all return `AIR_NIR_ERR_UNSUPPORTED`, via the parser's `unsupported` flag):
   * direct or indirect recursion (callee already on the active inline stack);
   * depth beyond `AIR_INLINE_MAX_DEPTH = 8`;
   * more than `AIR_INLINE_MAX_CALLS = 1024` expansions, more than `AIR_INLINE_MAX_LINES = 65536` expanded
     lines, or more than `AIR_MAX_SPLITS = 512` block splits;
   * a callee that is not a module definition, not `air.*`, and not a modelled `llvm.*` intrinsic;
   * a call whose argument count differs from the definition, whose argument list is malformed, or whose
     argument type cannot be parsed.
   An unsupported construct *inside* a helper propagates its own first error message unchanged (the helper text
   goes through the same `emit_instr()` parser).
4. **Aggregate values** are modelled as scratch blobs: an aggregate SSA value carries the 32-bit byte offset of
   a scratch allocation and its real `air_type` for layout. `insertvalue` copies the blob and stores the leaf
   at the struct/array field offset; `extractvalue` loads (or sub-offsets) the leaf; aggregate `load`/`store`
   copies bytes between the blob and the addressed memory; aggregate helper parameters bind through the same
   identity bitcast; aggregate phi values use the 32-bit blob offset. `helper_inline_basic.ll` exercises the
   scalar/pointer/vector path; the aggregate path is exercised on the real corpus (no new crash).

### 2.2 Fixture — `tests/fixtures/stage3_air/helper_inline_basic.ll`

Hand-written minimal MIT module with four helpers:

* `clamp_add(v, limit)` — two `ret`s merged by the continuation phi;
* `add(y)` called by `scale3(x)` — a nested call;
* `store_result(base, idx, val)` (pointer addrspace(1), i64, i32 parameters; contains `alloca i32`, a
  `tail call` to `scale3`, and a call to `clamp_add`);
* tied together by the kernel body with a `tail call void @store_result`.

Semantics: for `tid < count`, `v = tid > 50 ? 50 : tid + 7`, `n = v*3 + 5`, `out[tid] = n > 1000 ? 1000 : n + 7`.
G1 + G2 pass: 60 instructions, 16 VGPR, 108 SGPR, `user_sgpr=3`, scratch 256, RSRC
`202C0001/00000087/00000040`.

---

## 3. Deliverable 2 — overflow argument-table ABI (`air_nir_abi.h`, `air_nir_frontend.c`, `air_nir_compiler.c`)

### 3.1 Decision rule and backward compatibility

At compile time the front end counts buffer and scalar metadata arguments:

* **Direct USER_DATA**: `buffers <= 8`, `scalars <= 8`, and `2*buffers + scalars <= 16`. This branch is
  unchanged from Phase 0–4A: buffers are 2-word AC_ARGs in metadata order, then scalars as 1-word AC_ARGs,
  `uses_arg_buffer = 0`, `arg_buffer_bytes = 0`, `user_sgpr = 2*buffers + scalars`. All 10 Phase 4A cases keep
  identical RSRC1/2/3 and ISA (phase4a dry-run output unchanged).
* **Indirect argument table**: any of those bounds is exceeded. `uses_arg_buffer = 1`; `user_sgpr = 2`;
  `USER_DATA[0:1]` is the 64-bit GPUVA of an 8-byte-aligned table BO; the front end registers one 2-word
  `AC_ARG_SGPR` (`arg_buf_arg`) and loads each buffer BDA / scalar with `nir_load_global` from
  `arg_buf_va + offset` (lowered by `ac_nir_lower_global_access`).
* Table bounds: at most `AIR_NIR_MAX_ARG_BUFFERS = 31` buffers and `AIR_NIR_MAX_ARG_SCALARS = 32` scalars, and
  `arg_buffer_bytes <= AIR_NIR_ARG_BUFFER_MAX_BYTES = 1024`; beyond that compilation fails closed with
  `AIR_NIR_ERR_UNSUPPORTED`.

### 3.2 Exact table layout (exported in `air_nir_abi.h`)

Entries are laid out in `!air.kernel` metadata order over buffer and scalar arguments (sysval, threadgroup
arguments are not in the table):

| Argument kind | Alignment | Size | Content |
| --- | --- | --- | --- |
| buffer (`air.buffer`, address_space 1/2) | 8 | 8 bytes | 64-bit buffer device address |
| scalar (by-value `air.arg_type_name`, no address space) | 4 | 4 bytes | 32-bit value (one USER_DATA word) |

The table is padded to an 8-byte multiple; `stats.arg_buffer_bytes` is that padded size. The offset of every
argument is exported by:

```c
unsigned air_nir_arg_buffer_slots(const air_nir_shader *sh, air_nir_arg_slot *out, unsigned max);
/* air_nir_arg_slot { kind, index, offset, size }; kind = AIR_NIR_ARG_SLOT_BUFFER (index = N-th buffer,
 * AIR_NIR_ARG_SLOT_SCALAR (index = M-th scalar), size = 8 or 4.  Returns 0 in direct mode. */
```

Example, `wide_arg_buffer.ll` (9 buffers + 4 scalars, 22 direct words):

| Slot | kind | index | offset | size |
| --- | --- | ---: | ---: | ---: |
| b0..b7 | buffer | 0..7 | 0, 8, …, 56 | 8 |
| out | buffer | 8 | 64 | 8 |
| s0..s3 | scalar | 0..3 | 72, 76, 80, 84 | 4 |

Padded table size: **88 bytes** (`STAGE3-PHASE4B` probe expects `arg_buffer_bytes = 88`, `uses_arg_buffer = 1`,
`user_sgpr = 2`). The lowered NIR shows `@load_global_amd (base=0, 8, …, 56, 64)` for the buffers and
`(base=72, 76, 80, 84)` for the scalars (64-bit loads with `align_mul=8`, 32-bit with `align_mul=4`).

### 3.3 Fixture — `tests/fixtures/stage3_air/wide_arg_buffer.ll`

9 buffers (8 inputs + `out`) and 4 scalars, plus `thread_position_in_grid`. G1 + G2 pass: 146 instructions,
32 VGPR, 108 SGPR, `user_sgpr=2`, RSRC `202C0003/00000084/00000070`.

---

## 4. Deliverable 3 — mechanical widenings and coverage

### 4.1 Mechanical widenings (each fail-closed on the unsupported forms)

| Construct | Lowering | Fail-closed boundary |
| --- | --- | --- |
| `llvm.assume(i1)` | no-op; balanced argument list consumed | malformed argument list |
| `llvm.memset.p0.i64` | constant length `1..128` bytes unrolled into byte stores through the ordinary scratch/shared/global store paths | non-constant length, non-constant fill, length 0 or >128, pointer operand not a pointer |
| `llvm.memcpy.p0.p0.i64` | constant length `1..128` bytes unrolled into byte loads + stores | non-constant length, length 0 or >128 |
| `air.sign.*` | `nir_op_fsign` (float) / `nir_op_isign` (i16/i32) | unsupported integer width/type |
| `freeze` | identity of its operand (the front end never turns a defined value into poison; `undef` stays a NIR undef) | unparsable operand |
| `fcmp ugt/uge/ult/ule` | `fltu`/`fgeu` with the operand swap that expresses "unordered or ordered relation"; `ueq`→`fequ`, `one`→`fneo`, `ord`→`ford`, `uno`→`funord` | unknown predicate |
| operand attributes | `skip_operand_attrs` consumes `noundef`, `nonnull`, `noalias`, `readonly`, `writeonly`, `immarg`, `align N`, `dereferenceable(N)`, `captures(...)`, `byval/sret/elementtype(...)`, quoted attributes between a type and its value | none needed (attributes carry no value semantics here) |
| scalar type-conversion gap | a cast's declared source type is authoritative: an operand whose NIR def is wider than the LLVM declaration (a sysval the metadata typed `uint` while the parameter is `i16`) is converted to the declared source width before `zext`/`sext`/`trunc`/`fptrunc`/`fpext` | mismatched widths still refused |
| `splat (...)` | constant-expression splat: scalar operand replicated to the vector context (hint type or `<N x T>` prefix), up to 4 lanes | scalar context or >4 lanes |
| vector literal elements | `undef`/`poison` → zero element, `true`/`false` → 0/1, hex float literals (`0xH...` half; `0x` + 16 hex digits = double bit pattern of the exact float value; <=8 digits = f32 bits) | unparsable element |
| aggregate values | scratch-blob model for `insertvalue`, `extractvalue`, aggregate `load`/`store`, helper aggregate parameters and aggregate phis | aggregate literal other than undef/zeroinitializer, nested aggregate insertvalue, non-constant aggregate index |
| `air.get_simdgroup_size` | constant 32 (this pipeline is wave32-only; any other wave size is refused at ABI entry) | non-integer or unsupported width result |
| pointer load/store & `icmp` on pointers | pointer value loaded at its address-space width; pointer compares use the 32/64-bit address width instead of a zero-width conversion (which asserted in `nir_builder.c:98`) | none |
| subtle SIMD delta width | `air.simd_shuffle*`/`broadcast` delta/lane operands are coerced to 32-bit integers (AIR declares them `i16`; handing NIR a 16-bit delta asserted inside the subgroup pass) | none |

### 4.2 Coverage, Phase 1 → Phase 2 → Phase 3 → Phase 4B

Same corpus (12,372 `.ll` files), same host, same command:
`nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<cache> --top=25 --crash-sites`.

| Count | Phase 1 | Phase 2 | Phase 3 dbg | Phase 3 rel | **Phase 4B dbg** | **Phase 4B rel** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` | 4 | 71 | 152 | 159 | **334** | **365** |
| `pass_g1_validate` | 4 | 71 | 152 | 159 | **334** | **365** |
| `pass_g2_aco_zero_diag` | 4 | 71 | 152 | 159 | **334** | **365** |
| of which buffer-only | 4 | 67 | 148 | 155 | **330** | **361** |
| crashes (counted) | — | 27 | 8 | 1 | **40** | **9** |

Rates over the 1,196 buffer-only modules: **0.33% → 5.6% → 12.4% → 27.6% (debug)** /
**13.0% → 30.2% (release)**. Over all 5,688 compute modules: **0.07% → 1.25% → 2.67% → 5.87% (debug)** /
**2.80% → 6.42% (release)**.

What moved the number:

* **Inlining**: the Phase 3 #1 blocker `UNSUPPORTED:CALL:<non-generic>` (283, 23.7%) is down to **30** (2.5%); the
  remaining 30 are calls to external template symbols with no definition in the module, correctly fail-closed.
* **Argument table**: `UNSUPPORTED:ARG:user-data-words` (179, 15.0%) and `scalar-count` are gone (0).
* **Mechanical widenings**: `PARSE:OPERAND` 193 → **17** (only `bfloat` literals left), `PARSE:an` 72 → 0,
  `UNSUPPORTED:CALL:llvm.memset.p0.i64` 30 → **9** (only 200/256-byte blocks above the 128-byte unroll limit),
  `PARSE:zext` 6 → 0, `UNSUPPORTED:PRED:ugt` 3 → 0, `freeze` 4 → 0, `air.sign.*` 10 → 0, `llvm.assume` 34 → 0.

### 4.3 Phase 4B remaining histogram — Top-25 (buffer-only, debug tree)

| Cause | Count | % | Kind / note |
| --- | ---: | ---: | --- |
| `UNSUPPORTED:AIR_INTR:air.get_null_texture_2d` | 172 | 14.4% | a texture handle the buffer-only subset still reaches through shared helpers; compute texture model is Phase 4C |
| `PARSE:a` | 135 | 11.3% | 87 indirect calls through a function pointer (no `@callee`), 48 phi predecessors the CFG does not contain |
| `UNSUPPORTED:AIR_INTR:air.fast_tanh.f32` | 94 | 7.9% | transcendental; ACO has no direct `ftanh` select, needs a verified lowering (out of scope) |
| `PARSE:UNKNOWN_VALUE` | 87 | 7.3% | a non-phi SSA value used in a block printed before its defining block (block-order/dominance limitation of the one-pass emitter) |
| `PARSE:LIMIT` | 72 | 6.0% | >4 atomic operands (44), >256 function definitions (6), >64 function parameters (4), phi limits, etc. |
| `UNSUPPORTED:INLINE:budget` | 50 | 4.2% | helpers whose fully expanded body exceeds the 65,536-line / 1,024-call budget |
| `CRASH:signal` | 40 | 3.3% | **all Mesa ACO assertions** (see §4.4); 0 front-end crashes |
| `PARSE:UNKNOWN_GLOBAL` | 32 | 2.7% | `addrspace(2) constant` module globals (not modelled as addressable constants) |
| `UNSUPPORTED:CALL:<non-generic>` | 30 | 2.5% | external declaration-only template calls |
| `PARSE:VECTOR_WIDTH` | 21 | 1.8% | `<0 x T>` vector type |
| `PARSE:OPERAND` | 17 | 1.4% | `bfloat` literal operand |
| `UNSUPPORTED:AIR_INTR:<non-generic>` | 10 | 0.8% | unmodelled named AIR intrinsics |
| `UNSUPPORTED:AIR_INTR:air.atomic.global.load.i32` | 9 | 0.8% | atomics |
| `UNSUPPORTED:CALL:llvm.memset.p0.i64` | 9 | 0.8% | constant length 200/256 B > 128 B unroll limit |
| `PARSE:expected` | 8 | 0.7% | unparsable literal forms |
| `UNSUPPORTED:AIR_INTR:air.fast_log.f32` | 8 | 0.7% | transcendental outside the table |
| `UNSUPPORTED:AIR_INTR:air.fast_tanh.v4f32` | 5 | 0.4% | transcendental |
| `air.convert.f.v4f16.s.v4i8` / `v4f32.s.v4i8` | 4 / 4 | 0.3% | convert type pair |
| `air.fast_powr.f32` / `air.pow.f32` | 4 / 4 | 0.3% | transcendental/power family |
| `air.convert.f.f32.u.i1` / `v4bf16` / `v4i16` | 3 / 3 / 3 | 0.3% | convert type pair |
| `air.fast_pow.f32` | 3 | 0.3% | power family |
| 30 more causes | ≤ 3 each | — | long tail |

### 4.4 Crashes: no new front-end crash class

Phase 4B exposed and **fixed** every front-end crash it reached (each is now a fail-closed error or correct code):
the vector-literal `poison` inside `insertelement` width mismatch (`nir_builder.c:98`), `icmp` on pointers
(zero-width conversion), `zext` with a metadata-wider sysval, GEP through a generic `ptr` argument whose AIR
metadata has addressspace 1, subgroup delta widths (`nir_lower_subgroups`), and renamed struct type names
(`%struct.*` treated as SSA by the inliner). Remaining counted crashes are **Mesa ACO debug-build assertions**
only:

| Crash site (debug tree) | Count | Class |
| --- | ---: | --- |
| `aco_isel_helpers.cpp:279` (`src_bits < 32`) | 20 | Mesa debug assertion (the Phase 3 64-bit SGPR class) |
| `aco_interface.cpp:28` (`is_valid`) | 13 | ACO internal IR validation assertion in the debug build |
| `nir.h:3412` (`out.comp < out.def->num_components`) | 3 | Mesa pass bug (also on release) |
| `aco_select_nir_alu.cpp:97` (`elem_size > 0`) | 2 | ACO debug assertion on 64/16-bit forms |
| `<filtered>` (non-generic ACO assertion expression) | 1 | ACO debug assertion |
| `aco_isel_helpers.cpp:283` (`src_bits < 32`) | 1 | Mesa debug assertion |

Release tree: 9 aborts, all `CRASH[aco]:<filtered>` (the same class with assertions compiled out/ACO
validation); **no parse or G1 front-end crash on either tree**.

---

## 5. Deliverable 4 — live probe (`tools/stage3_live_probe/air_nir_live_probe.c`) and hardware status

The probe keeps its 10 Phase 4A cases unchanged and appends **Tier 5**:

* Case 11 `helper_inline_basic` — grid 4×1×1, tg 64×1×1, count=200; CPU reference: for tid<200,
  `v = tid>50?50:tid+7; n = v*3+5; out[tid] = n>1000?1000:n+7`, remaining slots must stay poisoned.
  Compile: 60 instructions, scratch 256, `user_sgpr=3`, RSRC `202C0001/00000087/00000040`.
* Case 12 `wide_arg_buffer` — grid 1×1×1, tg 64×1×1, 9 buffers + 4 scalars (`{1000,2000,3000,4000}`),
  `out[tid] = b0[tid]+…+b7[tid]+s0+s1+s2+s3`. The probe allocates a **second VMID B BO** for the argument
  table (`nvmtl_phxn_c_bo_alloc`), fills it from the exported `air_nir_arg_buffer_slots()` layout (buffer BDAs
  at 0..64, scalars at 72..84), passes the table's 64-bit GPUVA in `USER_DATA[0:1]`, frees the table BO after
  the fence, and checks `uses_arg_buffer == 1`, `arg_buffer_bytes == 88`, `user_sgpr == 2`. Compile: 146
  instructions, 32 VGPR, 108 SGPR, RSRC `202C0003/00000084/00000070`.

`--dry-run` on **both** Mesa trees: **12/12 PASS** (`DRY … PASS`), no device opened, IB walked by
`nvmtl_pm4_validate_ib()`.

### 5.1 Live hardware verification — 12/12 bit-exact on the 780M (both trees)

Tiered run on the fixed commit `f185005` at euid 501, `kKextBuild = 36`, with the display zero-copy gates
restored (`1/1/1/1/1`, `hwcursor=1`): first `--only=helper_inline_basic` and `--only=wide_arg_buffer`
individually, then the full 12-case run. `build-dbg` and `build` produced identical numbers and identical
bit-exact readbacks. Each submission re-sampled all five fault counters and WindowServer before/after; every
one was `0` and PID **204** unchanged.

| # | Case | tg / grid | insn | VGPR | SGPR | LDS | USER_SGPR | Scratch | RSRC1/2/3 | IB dwords | Bit-exact |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: | --- |
| 1 | `vecadd` | 64×1×1 / 64×1×1 | 34 | 16 | 108 | 0 | 7 | 0 | `202C0001/0000008E/00000030` | 89 | **4096/4096** |
| 2 | `simdgroup_reduce@64x1x1` | 64×1×1 / 64×1×1 | 63 | 64 | 108 | 256 | 5 | 0 | `002C0007/0001008A/00000040` | 83 | **64/64** |
| 3 | `simdgroup_reduce@48x1x1` | 48×1×1 / 64×1×1 | 64 | 64 | 108 | 256 | 5 | 0 | `002C0007/0001008A/00000040` | 83 | **64/64** |
| 4 | `switch_select` | 64×1×1 / 64×1×1 | 50 | 16 | 108 | 0 | 4 | 0 | `202C0001/00000088/00000040` | 80 | **4096/4096** |
| 5 | `shufflevector_shapes` | 64×1×1 / 4×1×1 | 45 | 16 | 108 | 0 | 6 | 0 | `202C0001/0000008C/00000030` | 86 | **256/256** |
| 6 | `air_math_family` | 64×1×1 / 1×1×1 | 91 | 64 | 108 | 0 | 4 | 0 | `202C0007/00000088/00000050` | 80 | **64/64** |
| 7 | `threadgroup_buffer` | 64×1×1 / 1×1×1 | 28 | 16 | 108 | 256 | 4 | 0 | `002C0001/00010088/00000030` | 80 | **64/64** |
| 8 | `parser_shapes` | 64×1×1 / 4×1×1 | 43 | 16 | 108 | 0 | 6 | 0 | `202C0001/0000008C/00000030` | 86 | **256/256** |
| 9 | `ptr_phi_store@cond=1` | 64×1×1 / 1×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000007/00000030` | 84 | **64/64** |
| 10 | `ptr_phi_store@cond=0` | 64×1×1 / 1×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000007/00000030` | 84 | **64/64** |
| 11 | `helper_inline_basic` | 64×1×1 / 4×1×1 | 60 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000087/00000040` | 84 | **256/256** |
| 12 | `wide_arg_buffer` | 64×1×1 / 1×1×1 | 146 | 32 | 108 | 0 | 2 | 0 | `202C0003/00000084/00000070` | 74 | **64/64** (`arg_buf=88`) |

Representative live output (`build-dbg`; `build` identical):

```
preflight: euid=501 WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0
           phx_uma_vram_faults=0 phxfb_zc_faults=0 zc_gates=1/1/1/1/1
LIVE helper_inline_basic        PASS insn=60 vgprs=16 sgprs=108 lds=0 user_sgpr=3 scratch=256
     rsrc=202C0001/00000087/00000040 ib=84 dwords out=0x12000 256/256 bit-exact seq=1937921
LIVE wide_arg_buffer            PASS insn=146 vgprs=32 sgprs=108 lds=0 user_sgpr=2 scratch=0
     rsrc=202C0003/00000084/00000070 ib=74 dwords out=0x12800 64/64 bit-exact seq=1941158 arg_buf=88
after    : euid=501 WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0
           phx_uma_vram_faults=0 phxfb_zc_faults=0 zc_gates=1/1/1/1/1
RESULT: PASS - 12 live case(s) bit-exact on the 780M, 0 faults, WindowServer PID 204 unchanged,
         zero-copy gates online
```

The Phase 4A ten cases kept their exact instruction counts, RSRC words and readbacks. Case 11 confirms the
inliner end-to-end on hardware: the two-return `clamp_add` phi, the nested `scale3`→`add` call chain, the
pointer/scalar/`i64` arguments and the inlined helper `alloca` (scratch 256 B/wave, real scratch base and
`TMPRING_SIZE`) all produce the CPU reference 256/256. Case 12 confirms the overflow argument-table ABI: the
kernel reads all 8 buffer BDAs and 4 scalars from the 88-byte table BO passed in `USER_DATA[0:1]` and writes
64/64 bit-exact output.

### 5.2 Hardware-exposed defect and fix (`f185005`): USER_DATA SGPR registration order

The first live attempt of Case 12 (before `f185005`) passed G1/G2 and `--dry-run` but **hung the GPU**: the
probe reported `FAIL fence did not retire`, the kernel hang counter rose, the zero-copy watchdog tripped and
rewrote its kill switch, and the host rebooted (all counters reset to 0; WindowServer stayed on PID 204). No
other live submission was attempted until the cause was fixed and the owner re-armed the host.

Root cause: `ac_add_arg()` assigns each AC_ARG's physical SGPR offset (`args[].offset`) **in registration
order**, and ACO's `p_startpgm` binds an argument to that same physical SGPR. `RSRC2.USER_SGPR = 2` makes the
CP load `COMPUTE_USER_DATA_0/1` into **s0/s1**, and the hardware system SGPRs (TGID_X, TG_SIZE) follow directly
after. The initial indirect-ABI code registered `arg_buf_arg` **after** `workgroup_ids[0]`/`tg_size`, so for
`wide_arg_buffer` (which reads `thread_position_in_grid`) the AC_ARG offsets were:

* `workgroup_ids[0]` at offset 0 (s0) — but s0 was actually the low half of `arg_buf_va`;
* `arg_buf_arg` at offset 1 (s1/s2) — high half of the table VA plus the hardware TGID_X;

so the `nir_load_global` of the table used a garbage address and faulted. Offline G1/G2/dry-run could not see
it because the NIR and ISA are well formed and the resource signature is unchanged.

Fix in `f185005` (`air_nir_frontend.c`):

1. register `arg_buf_arg` **before** the system-value AC_ARGs, so it owns s0/s1;
2. register system values in RADV's order (`radv_shader_args.c:669/674`): `workgroup_ids[0]` (TGID) then
   `tg_size`;
3. add a compile-time invariant that fails closed (`AIR_NIR_ERR_NIR`) unless the argument-table AC_ARG has
   `file == AC_ARG_SGPR`, `size == 2`, `offset == 0`, and the system-value offsets equal
   `user_sgprs`, `user_sgprs + has_wg_id`; the lowered NIR now shows the table load at `arg base=0`
   (`%6 = @load_scalar_arg_amd (base=0)` → `pack_64_2x32_split`), workgroup id at `base=1`, local id VGPR at
   `base=2`. This invariant makes the same reorder impossible to compile silently again (pinned by
   `tests/test_stage3_phase4b.py::AbiTests::test_ac_arg_registration_order_puts_user_data_first_and_is_checked`).

After the fix, `wide_arg_buffer` compiled to 146 instructions (shorter than the pre-fix 148 because the
corrected argument layout no longer feeds the bogus-address path) and passed live 64/64 bit-exact on both Mesa
trees; Cases 1–11 were re-run against the fixed build.

Manual live commands (explicit owner approval and hardware gate required; never invoked by `make`):

```
MESA_DIR=$MESA_DIR MESA_BUILD=$MESA_BUILD sh tools/stage3_live_probe/build.sh build/tools/air_nir_live_probe
nice -n 15 build/tools/air_nir_live_probe --dry-run
nice -n 15 build/tools/air_nir_live_probe --live --only=helper_inline_basic
nice -n 15 build/tools/air_nir_live_probe --live --only=wide_arg_buffer
# then the 10 Phase 4A cases one tier at a time, and finally:
nice -n 15 build/tools/air_nir_live_probe --live
# release tree:
MESA_DIR=$MESA_DIR MESA_BUILD=$MESA_DIR/build sh tools/stage3_live_probe/build.sh \
    build/tools/air_nir_live_probe-release
nice -n 15 build/tools/air_nir_live_probe-release --live
```

---

## 6. Tests and commands

Always-on (no Mesa, no GPU):

```
make check-native-compute-compile
make test-native-compute-backend
make check-stage3-air-nir-poc check-stage3-air-nir-phase1 check-stage3-air-nir-phase2 \
     check-stage3-air-nir-phase3 check-stage3-air-nir-phase4a check-stage3-air-nir-phase4b
make stage3-air-nir-phase4b-dry-run          # without MESA_DIR/MESA_BUILD: prints skipping, exit 0
make test
```

With the external Mesa tree (host-only; `--live` is never invoked by `make`):

```
export MESA_DIR=/path/to/mesa-min
export MESA_BUILD=$MESA_DIR/build-dbg
make stage3-air-nir-phase4b-dry-run
python3 -B tests/test_stage3_phase4b.py       # builds the probe, runs --dry-run and G1/G2 for the new fixtures
# release tree:
export MESA_BUILD=$MESA_DIR/build
make stage3-air-nir-phase4b-dry-run
python3 -B tests/test_stage3_phase4b.py
```

---

## 7. Next step: Phase 4C (compute texture descriptor model) vs Phase 5 (standalone dylib opt-in)

The Phase 4B histogram makes the ordering decision concrete:

* **Phase 4C — compute texture descriptor model.** `air.get_null_texture_2d` (172, 14.4%) and the
  `air.get/sample/write_texture_*` family are the largest remaining bucket, and 4,492 of 5,688 compute modules
  carry an image resource. A descriptor-table model (a table BO of buffer+texture descriptors, one uniform
  ABI) would address both the 172 buffer-only modules that construct/forward texture handles and the 4,492
  texture-bearing modules — an order of magnitude more headroom than any parse/intrinsic table. This is a
  design decision (descriptor format, immutable vs sampled layout, resource-index binding) before it is a front
  end task.
* **Phase 5 — standalone `libnullarc_air_nir.dylib` opt-in.** The inliner and argument-table ABI now make the
  front end useful for real kernels (27.6% debug / 30.2% release of buffer-only), and the fail-closed contract
  is unchanged. Packaging it as an opt-in dylib with its own CDHash is the integration step, but it should wait
  for the Phase 4C descriptor decision so the ABI does not change twice. It also remains subject to the
  AGENTS.md live-plugin replacement rules; no live bundle was touched here.

Between them, the highest-leverage mechanical follow-ups are `air.fast_tanh`/`fast_log` (a verified polynomial or
exp-based lowering; 94 + 8 modules) and block-order/forward SSA emission (`PARSE:UNKNOWN_VALUE`, 87 modules).
Neither is a prerequisite for 4C/5.

---

## 8. Files

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | helper registry + fail-closed inliner, overflow arg-table ABI lowering, mechanical widenings, aggregate scratch blobs, splat, pointer/width fixes |
| `tools/stage3_air_nir_poc/air_nir_abi.h` | appended `uses_arg_buffer` / `arg_buffer_bytes` stats fields; `air_nir_arg_slot` + `air_nir_arg_buffer_slots()` ABI |
| `tools/stage3_air_nir_poc/air_nir_internal.h` | argument-table bounds and shader fields; `arg_buf_off` per argument |
| `tools/stage3_air_nir_poc/air_nir_compiler.c` | stats export and `air_nir_arg_buffer_slots()` |
| `tools/stage3_air_nir_poc/air_nir_scan.c` | scan cause rules for inliner refusals / scalar-count / budget |
| `tools/stage3_live_probe/air_nir_live_probe.c` | 12 cases (Tier 5 added), argument-table VMID B BO, layout fill and gate |
| `tests/fixtures/stage3_air/helper_inline_basic.ll` | **new.** MIT inliner fixture |
| `tests/fixtures/stage3_air/wide_arg_buffer.ll` | **new.** MIT >16-word argument-table fixture |
| `tests/test_stage3_phase4b.py` | **new.** Always-on contract tests + Mesa dry-run/G1/G2 |
| `tests/test_stage3_phase2.py`, `tests/test_stage3_phase4a.py` | updated for the appended stats assignment / 12-case probe |
| `Makefile` | `check-stage3-air-nir-phase4b`, `stage3-air-nir-phase4b-dry-run`, added to `make test` |
| `docs/STAGE3-AIR-NIR-PHASE4B.md` | this report |
