# Item 319 — opt-in single-block compute uint buffer read/add/write AIR decode (original C)

- **Status:** CPU-only original C decoder subset + original hand-authored bitcode fixtures + real external-Mesa
  frontend/NIR/ACO ISA/ABI evidence; no LLVM code/imports/tools for decoding, no translator/SPIR-V/Vulkan/RADV
  dependency, no production activation, no runtime caller, no gateway/loader/cache change, no shared Makefile/CI/
  audit edit, no GPU/Metal/IOKit/live-system access, no install/deployment/reboot.
- **Base:** `origin/main` including `144a555` (PR #274 merge). New branch from origin/main; previous branches
  preserved.
- **Scope:** advances the original C decoder past constant returns to a useful single-basic-block compute kernel
  shape: `out[i] = in[i] + k` and in-place `buf[i] = buf[i] + k` over an `i32`/`uint` buffer with
  `thread_position_in_grid`, canonical LLVM IR text, decoded semantic model and observable results. The exact
  target operation is supported for the validated modern version-2 bitcode encoding and canonical text; the
  remaining blocker is Apple-generated AIR (below).

## 1. Apple Metal compiler availability and fixture provenance

Genuine AIR input from MSL needs Apple's `xcrun metal`. It is unavailable on this host:

| Check | Result |
| --- | --- |
| `xcrun --sdk macosx --find metal` | `xcrun: error: unable to find utility "metal"` (exit 72) |
| `/Library/Developer/CommandLineTools` | no `metal`/`metallib` tool |

No installation was attempted. Therefore **all committed fixtures are original hand-authored bitcode**, not
Apple-generated AIR; every golden text and expected semantic/ISA result is written independently in the test
harness. The installed `clang` (Apple clang 21) was used only outside the repository tests, under ignored
`build/`, as a controlled reference bitcode input generator to confirm the modern version-2 function record
codes and operand layouts before hand-authoring the fixtures. No LLVM tool decoded bitcode; the record
inspection was an original standalone bitstream dumper, and the decoder/tests use only the original C code here.

Blocker pinpointed: without `xcrun metal` there is no Apple-produced AIR to compare against; older Apple AIR
record-code dialects (for example older GEP record IDs) are not claimed. The exact implemented operation uses
the modern version-2 record IDs validated in the reference (`INST_CAST=3`, `INST_BINOP=2`, `INST_LOAD=20`,
`INST_GEP=43`, `INST_STORE=44`, `INST_RET=10`) with fixed explicit relative value IDs in every fixture.

## 2. Canonical syntax verified with the actual frontend first

Before decoder work, the canonical text shape was compiled through the real external
`libnullarc_air_nir.dylib` (AIR front end -> NIR validation -> ACO Wave32) for:

- in-place `read_write` buffer + `thread_position_in_grid`:
  `zext i32 -> i64`, `getelementptr inbounds i32, ptr addrspace(1) %0, i64 %idx`,
  `load i32, ptr addrspace(1) %p, align 4`, `add i32 %v, k`,
  `store i32 %r, ptr addrspace(1) %p, align 4`, `ret void`;
- two buffers (`air.write` output, `air.read` input) with `sext` and `thread_position_in_grid`;
- `getelementptr inbounds nuw` / `getelementptr nuw`, `add nuw nsw`,
  `load volatile ... align 8` / `store volatile ... align 8`;
- a direct pointer `load`/`add`/`store` kernel with no `thread_position_in_grid` and one `read_write` buffer.

All compiled with `NULLARC_AIR_NIR_OK`, zero diagnostics, non-zero ISA ending in `s_endpgm` and matching
expected argument ABI (for example in-place one buffer: 18 instructions / 72 B, `user_sgpr=2`, one buffer slot
at offset 0 size 2 words; two buffers: 25 instructions / 100 B, `user_sgpr=4`, two slots at offsets 0 and 2).

## 3. Opt-in decoder subset (`nvmtl_air_decode.{h,c}`)

New flag **`NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS = 4u`** (bit 1 / `2u` remains reserved/unknown because the pinned
Item 316 regression asserts `2u` is rejected; `FLOAT_VECTOR` remains `1u`; flags `0`, `1`, `2` behavior and all
existing fixture outputs are unchanged). `NVMTL_AIR_SEMANTIC_FLAGS_KNOWN` becomes `1u | 4u`. The flag is
independent of and combinable with `FLOAT_VECTOR`; the decoder remains unwired with no production caller.

With `BUFFER_OPS` the checked subset additionally accepts:

- **Module function shape:** `!air.kernel` only, one defined function, one basic block (`DECLAREBLOCKS [1]`),
  at most 8 parameters; each parameter is either `ptr addrspace(1)` (buffer) or `i32`
  (`thread_position_in_grid`). Integer widths under this flag are narrowed to `i32`/`i64` and pointer address
  spaces to `1`; `i24`, `ptr addrspace(2)` etc fail closed.
- **Checked type/value/instruction decoding:** function records are decoded with checked relative value IDs
  (`relative = next_value_id - referenced_value_id`, `relative > 0`, bound/kind checks; function value cannot be
  an instruction operand). Preserved fields: `type_id`, operand `kind`/`index`, flags, alignment bytes,
  address space, GEP element type, pointer root.
  - `INST_CAST` (record 3): `zext`/`sext` only, source `i32` -> destination `i64`.
  - `INST_GEP` (record 43): one `i64` index, `i32` element, pointer base in addrspace(1), one of wire flags
    `0`, `3` (`inbounds`), `4` (`nuw`), `7` (`inbounds nuw`); decoded to canonical `INBOUNDS`/`NUW` flags.
  - `INST_LOAD` (record 20): loaded `i32`, pointer addrspace(1), alignment code (0 = unspecified, otherwise
    `1 << (code-1)` bytes), boolean volatile flag.
  - `INST_BINOP` (record 2): integer `add` (opcode 0) of two `i32` values, flags `nuw`/`nsw` (raw 1/2/3).
  - `INST_STORE` (record 44): `i32` value to pointer addrspace(1), alignment and volatile preserved.
  - `INST_RET` (record 10): void return; instructions after `RET` or a non-void instruction function are
    refused.
  - Every other opcode, flag, operand count/type, pointer source (only pointer parameters or prior GEPs),
    relative ID or instruction count limit fails closed with a structured error (`MALFORMED`,
    `INVALID_REFERENCE`, `UNSUPPORTED_SEMANTIC`, `SEMANTIC_LIMIT`).
- **Checked metadata decoding:** exact canonical buffer descriptor (16 operands: index `i32`, `air.buffer`,
  `air.location_index` with contiguous binding and count 1, `air.read`/`air.write`/`air.read_write`,
  `air.address_space 1`, `air.arg_type_size 4`, `air.arg_type_align_size 4`, `air.arg_type_name`/`uint`,
  `air.arg_name`/bare identifier) and thread-position descriptor (6 operands: index, `air.thread_position_in_grid`,
  `air.arg_type_name`/`uint`, `air.arg_name`/bare identifier). Compute outputs must be empty; all metadata
  records must be reachable from the `!air.kernel` entry. Memory access is cross-checked against descriptor
  access: a load needs `read`/`read_write`, a store needs `write`/`read_write` (root pointer argument is
  propagated through GEPs). Descriptors decoded into `nvmtl_air_sem_arg_t` preserve access, address space,
  binding, size/alignment and names; instructions are in `fn->insts[]` with SSA/value references.
- **Canonical text emitter:** emits the same subset with pointer types `ptr addrspace(1)`, preserved
  flags (`inbounds`, `nuw`, `nuw nsw`, `volatile`), preserved `align N`, canonical constants and SSA numbering.
  Existing Item 303/312/316 text output is byte-identical (all pinned regressions pass unchanged).
- **Bounds:** `NVMTL_AIR_SEM_MAX_INSTRS = 16`; metadata array capacity is 64 only under `BUFFER_OPS` to hold
  two canonical buffer descriptors plus thread-position in a kernel (the pinned pre-existing 32-record cap is
  preserved for flags `0`/`FLOAT_VECTOR` so Item 303 regression behavior is unchanged). Other limits unchanged.

No cache namespace/key/contract changed (`NVMTL_CACHE_CONTRACT_VERSION` remains `a1`), no gateway/loader/
production file was edited, and no new decoder symbol is exported (compiled object exports only
`_nvmtl_air_decode_*`).

## 4. Fixtures, independent expected text and observable outputs

`tests/test_item319_air_buffer_ops.c` emits original controlled bitcode with fixed record codes and fixed
relative operand IDs (`build/` reference bytecode is not committed). Positive fixtures:

| Fixture | Shape | Independent golden text | Observable decoded result |
| --- | --- | --- | --- |
| `item319_add_one` | in-place `read_write` buffer + `thread_position_in_grid`; `zext`, `inbounds` GEP, load/add `1`/store align 4 | `kGoldenAddOne` | evaluator wraps `0xffffffff -> 0`, `10 -> 11`, `0 -> 1`, `0x80000000 -> 0x80000001` |
| `item319_add_seven` | same, addend `7` from **function-body** constants block, `add nuw nsw` | `kGoldenAddSeven` | `0xffffffff -> 6`, `10 -> 17`, ... (distinct from add one) |
| `item319_add_two_buffers` | `out` write / `in` read buffers, `sext`, two GEPs, add 7 | `kGoldenTwoBuffers` | `out = {8,9,10,11}` from `in = {1,2,3,4}`; input buffer unchanged |
| `item319_add_flagged` | two buffers, `inbounds nuw` and `nuw` GEPs, `volatile` load/store align 8, add 42 `nuw nsw` | `kGoldenFlagged` | `out = {43,44,45,46}`; flags/align/addrspace preserved in model/text |
| `item319_add_at0` | direct pointer load/add 9/store, no grid builtin, one `read_write` buffer | `kGoldenAt0` | offset 0 `100 -> 109`, other words unchanged |

The independent tiny evaluator interprets the decoded semantic model (`insts[]`, operand kinds, `arg_info[]`
bindings/access) and checks the buffer results above; this is a separate observable result from the ISA
evidence. A wrapped-container variant of `item319_add_one` decodes to the same text.

Negative tests cover: old flags `0`/`FLOAT_VECTOR` still refuse instructions; bit 1 and unknown bit 3 flags
rejected (`ERR_ARG`); `i24`/`ptr addrspace(2)` types; cast trunc/wrong count/dest/source/relative 0/out-of-range/
function operand; GEP multiple indices/too few operands/nusw/unknown flag/elem i64/i32 index/non-pointer base;
load i64/non-pointer/wrong count/align overflow/volatile non-boolean; binop sub/unknown flag/pointer operand/
wrong count; store wrong count/non-pointer/pointer value/volatile non-boolean; instruction after RET/second RET/
multiple blocks/non-void instruction function/instruction limit; and metadata: store to read-only buffer, load
from write-only buffer, unknown access key, address_space 2, size/align not 4, type_name `float`, location
count 2, non-contiguous location, descriptor index mismatch, truncated descriptor, thread-position type/key/name,
unsupported `i64` parameter, non-empty compute outputs, unreachable metadata record, fragment stage.

## 5. Verification and measured release/debug parity

Run (CPU-only, `nice -n 15`):

```sh
# Hermetic (no Mesa): ASan/UBSan decode/text/evaluator/negative checks + static/symbol audits
nice -n 15 python3 -B tests/test_item319_air_buffer_ops.py

# With external Mesa release and debug builds (auto-detects $MESA_DIR/build and $MESA_DIR/build-dbg):
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item319_air_buffer_ops.py

# Or one explicit build:
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 python3 -B tests/test_item319_air_buffer_ops.py
```

The runner always builds the C harness under `-fsanitize=address,undefined -fno-sanitize-recover=all`, audits
the decoder object symbols and production unwired rules, and (when Mesa is given) builds
`libnullarc_air_nir.dylib` via `tools/stage3_air_nir_poc/build_dylib.sh` for each variant, audits `otool -L`/
`nm` dependencies/exports, links the harness to the dylib, compiles **decoder text and independent golden
text**, and compares ISA bytes/ABI/digests plus release-vs-debug evidence lines.

Measured on this host (release and debug builds produced byte-identical evidence lines; 518 checks each):

| Fixture | ISA bytes | Instructions | VGPR/SGPR | user_sgpr | buffers | slots | FNV-1a ISA digest | last dword |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `item319_add_one` | 72 | 18 | 16 / 108 | 2 | 1 | 1 | `b39b93c9` | `bfb00000` (`s_endpgm`) |
| `item319_add_seven` | 72 | 18 | 16 / 108 | 2 | 1 | 1 | `13ec2f57` | `bfb00000` |
| `item319_add_two_buffers` | 100 | 25 | 16 / 108 | 4 | 2 | 2 | `d032b5f1` | `bfb00000` |
| `item319_add_flagged` | 100 | 25 | 16 / 108 | 4 | 2 | 2 | `8f5d77d0` | `bfb00000` |
| `item319_add_at0` | 44 | 11 | 16 / 108 | 2 | 1 | 1 | `ef465e55` | `bfb00000` |

For every fixture decoded text and golden text produce byte-identical ISA and identical ABI (`arg_abi` DIRECT,
slots buffer index/offset/size 0/0/2 and 1/2/2), all five digests are distinct, and release vs debug evidence
is identical. Focused regressions run separately: Item 302 dependency audit PASS, Item 303 boundary/semantic
PASS, Item 312 frontend integration PASS (hermetic 139 checks / Mesa 331 checks), Item 316 real decode PASS
(hermetic 184 / Mesa 667 checks), Item 317 gateway PASS (hermetic 895 / Mesa 1157 checks); privacy audit diff
vs `origin/main`, full and explicit 5-file scans report 0 violations; fresh unfiltered offline CI JSON with
`--jobs 1` (`nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1 --json`) reported `overall PASS`,
99/99 suites passed, 0 failed/timed_out/skipped (duration 1627.489 s, generated `2026-12-26T12:01:05Z`).

## 6. Remaining gaps / not claimed

- **Hand-authored vs Apple-generated AIR:** no Apple `.air` was generated (`xcrun metal` unavailable, no
  install). Fixtures are hand-authored in the modern version-2 record layout validated against the installed
  clang 21 reference; real Apple AIR metadata/module-flag records, other bitcode versions/dialects, larger
  types, multiple blocks, calls/intrinsics, workgroup/LDS/private address spaces, floats/vectors in this subset,
  atomics, textures, dynamic offsets and general LLVM IR remain unsupported/fail closed.
- **No GPU execution:** ISA/ABI evidence is offline CPU-only NIR/ACO output; no packet submission or hardware
  result is claimed. The tiny evaluator is a test-side semantic check, not a GPU run.
- **Wiring:** decoder stays opt-in, unwired, with no gateway/loader/cache/production change; standalone cache
  namespace activation remains separate.
