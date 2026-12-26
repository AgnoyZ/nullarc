# Item 303 — LLVM-free cold AIR decode: original container/record boundary

- **Status:** CPU-only original C source + hand-authored fixtures + static audit; no LLVM code, no
  third-party import, no runtime gate wiring, no default/cache-namespace change, no legacy RADV/G2
  fallback change, no GPU/Metal probe, no live-state access, no build/sign/install/deploy.
- **Owner decision:** no LLVM code. `air-runtime/libLLVM.dylib` and `air-opt` are not used by this
  module, and no LLVM source has been copied, imported, linked or wrapped.
- **Base:** `origin/main` = `3a7cdda845e429e7e3ce4d15bb7c84697c0d566f` (PR #260 / Item 302 merge).

## 1. Audit: current source and Native Metal reference

Current cold AIR decode in `src/nmplugin/NVMTLLibraryLoad.m`:

- `nvmtl_air_to_text()` (`:1197-1229`) checks the AIR text cache (`:1198-1199`, kind
  `NVMTL_CACHE_KIND_AIR_TEXT`, `legacyOK=NO`), then cold-decodes through
  `nvmtl_air_in_memory()` (`:1166-1195`) -> `nvmtl_bitcode_reader_ready()` (`:1118-1152`), which
  opens `<driver>/air-runtime/libLLVM.dylib` and calls the LLVM C API; the fallback
  `nvmtl_run_air_opt()` (`:1005-1038`) spawns `/Library/GPUBundles/nvmtl/air-opt` (`:34`).
- `NVMTLLibraryLoad.m:1476-1486` (and lazy callers `:1482`, `:1553`, `:1588`) extracts wrapped
  `0x0B17C0DE` AIR blobs and calls `nvmtl_air_to_text()`. `air-runtime/libLLVM.dylib` is an
  unvendored Homebrew LLVM 21.1.8 binary (`docs/TRANSLATOR-PIPELINE-B29-B36.md:43-56`), Apache-2.0
  WITH LLVM-exception (`THIRD_PARTY_NOTICES.md:38-42`), not source.
- The existing in-tree AIR front end (`tools/stage3_air_nir_poc/air_nir_frontend.c:2`) is a narrow
  **LLVM IR text** parser; `air_nir_dylib.c:207,284,508,580` passes `const char *ll` directly to
  `air_nir_compile_text()`. Its compiler recipe (`tools/stage3_air_nir_poc/build_dylib.sh:87`) has
  `AMD_LLVM_AVAILABLE=0` and is LLVM-free at link level, but it cannot parse LLVM bitcode.
- The existing standalone Native Metal C modules (`nvmtl_native_isa_cache.{h,c}`,
  `nvmtl_native_core_runtime.{h,c}`, `nvmtl_g2_standalone_gate.h`) were audited as the reference
  style: pure C11, bounded fixed-size records, explicit negative status enums, fail-closed bounds
  validation and strict offline ASan/UBSan tests. This module follows that style and adds no runtime
  caller.

## 2. Exact supported subset (source-backed, deliberately narrow)

`src/nmplugin/nvmtl_air_decode.{h,c}` implements the first original-code boundary:

- **Container:** raw LLVM bitcode (`'B','C',0xC0,0xDE`) or wrapper magic `0x0B17C0DE`, version 0,
  little-endian offset/size/cpu type, offset >= 20, offset + size == input size, inner raw magic
  present; input cap 64 MiB (`NVMTL_AIR_DECODE_MAX_INPUT_BYTES`).
- **Bitstream:** implicit top-level block; nested blocks up to depth 8; 2-bit initial abbreviation
  width; built-in `END_BLOCK`/`ENTER_SUBBLOCK`/`DEFINE_ABBREV`/`UNABBREV_RECORD`; block headers
  (`blockid` vbr8, new width vbr4, align32, blocklen32 in 32-bit words including `END_BLOCK` and
  alignment); local abbreviations; `BLOCKINFO`-registered global abbreviations; operand encodings
  literal, fixed, VBR, char6, array and blob.
- **Supported AIR semantic records: none yet.** Only `BLOCKINFO` structural records (`SETBID=1`,
  `BLOCKNAME=2`, `SETRECORDNAME=3`) are accepted. Any record in any other block (including
  `MODULE_BLOCK`, `TYPE_BLOCK`, `CONSTANTS_BLOCK`, `FUNCTION_BLOCK`, `METADATA_BLOCK`), any
  top-level record and any unknown `BLOCKINFO` record fails closed with
  `NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD` and exact `block_id`/`record_code` in the error struct.
  Malformed/truncated/oversize/limit input fails with the corresponding negative status.
- **Existing AIR text frontend compatibility:** not yet connectable. `air_nir_frontend.c` consumes
  LLVM IR text, while this boundary produces no IR model and no text. No semantic support is
  claimed or fabricated from synthetic fixtures.

## 3. ABI and incremental next boundaries

Public entry points now:

- `nvmtl_air_decode_scan(air, air_size, info, err)` returns `0` only for the structural subset above
  and populates container/block/abbrev/record counters; `err` carries structured diagnostics.
- `nvmtl_air_decode_status_str(status)` returns stable status text.

It is not yet a dylib ABI. The future standalone artifact (`libnullarc_air_decode.dylib`) still needs
its own versioned ABI (candidate names from the Item 301 plan: `nullarc_air_decode_abi_version`,
`nullarc_air_bitcode_to_text`, `nullarc_air_decode_free`) and a pure-C loader. Incremental order:

1. add bounded semantic schema for `MODULE`/`TYPE`/`CONSTANTS`/`FUNCTION`/`METADATA` records on top of
   this traversal (opaque pointers, address spaces, constants, GEPs, attributes, metadata);
2. reconstruct a faithful AIR module model (types, globals, functions, CFG, `!air.*` metadata and
   AIR/LLVM intrinsics);
3. emit LLVM IR text compatible with `nvmtl_entry_of`/`nvmtl_visible_of`/`nvmtl_air_names` and the
   `air_nir_frontend.c` input contract, plus equivalent simdgroup unroll or explicit fail-closed
   refusal (no silent unroll skip);
4. only then add the versioned dylib/loader behind the exact standalone gate, and prove cold/warm/
   corrupt-cache equivalence with `libLLVM`/`air-opt` absent.

## 4. Cache namespace/version implications

No cache behavior changed and no cache API is called by this module:

- Default AIR text cache key stays `<sha256(air)>.u2|u0.a1[.<p1-tag>].cll`
  (`nvmtl_profile_air_leaf`, `nvmtl_app_profile.h:391-400`), contract `NVMTL_CACHE_CONTRACT_VERSION`
  remains `"a1"`, record kind remains `NVMTL_CACHE_KIND_AIR_TEXT = 3`, and the NVC1 record header/
  checksum/256 MiB bound is unchanged.
- A future standalone decoder output must not consume LLVM-produced AIR text entries: use a distinct
  standalone cache namespace/tag (or bump the contract only when it becomes default) and cold-cache
  evidence must use a fresh `NVMTL_AIRCACHE`. Corrupt/truncated/wrong-kind/checksum/length/oversize
  cache records are already treated as misses by `nvmtl_cache_load_record`, never partially
  consumed; decoder failures must fail closed with no LLVM/air-opt fallback.

## 5. Offline verification (CPU only)

- `nice -n 15 make -j1 test-item303-air-decode-bitstream` builds/runs
  `tests/test_air_decode_bitstream.c` under ASan/UBSan and runs
  `tests/test_item303_air_decode_boundary.py` (source/static symbol audit, gate unwired check,
  cache a1 freeze, build/Makefile/offline-CI wiring).
- The standalone gate remains not wired and default-OFF; no production file calls the decoder.
- Hand-authored fixtures cover raw/wrapped containers, wrapper bounds/version/trailing errors,
  `BLOCKINFO` structural records, all abbreviation operand encodings (literal/fixed/VBR/char6/array/
  blob), local and global abbreviation lookup, truncated/malformed/oversize/limit cases, block-length
  and depth limits, and structured fail-closed rejection of unsupported semantic records.
- `tools/audit_native_g2_dependencies.py` now includes the decoder sources in its standalone-core
  scan; the existing Item 302 stage-1 audit and gate tests remain unchanged.
- Full offline CI (`nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2`) and privacy audit
  (`nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main`) are run only for
  this source change and do not authorize any hardware claim.

## 6. Remaining blockers / not claimed

PR #263 recorded the structural boundary only: no AIR semantic decode, no LLVM IR text printer,
no AIR metadata/intrinsic lowering, no opaque pointer/address-space/constant/GEP reconstruction, no
unroll/byte-GEP implementation, no dylib ABI or loader, no standalone gate wiring, no cache namespace
switch, and no hardware/runtime evidence. The follow-on 2C increment below adds only the explicitly
bounded minimal semantic subset and hand-authored fixtures; genuine AIR fixtures and hardware evidence
remain absent.

## 7. Follow-on 2C — minimal version-2 semantic subset (original C)

This follow-on PR (from merged main after PR #263) extends the same pure-C module with a separate,
checked semantic decoder. It is not a general LLVM BitcodeReader and does not use LLVM code,
external tools or imports.

### 7.1 Exact supported semantic subset

`nvmtl_air_decode_semantic()` accepts only:

- **Module:** module version record `[2]`, optional `TRIPLE`/`DATALAYOUT` strings, exactly one
  defined function, and a top-level `STRTAB_BLOCK` (`STRTAB_BLOB`) for version-2 function names.
- **Types (`TYPE_BLOCK`):** `VOID`, `INTEGER` width 1..64, `OPAQUE_POINTER [addrspace]`, and
  `FUNCTION [vararg=0, retty, paramty...]` with at most 8 parameters. Legacy typed `POINTER`,
  floats, arrays/vectors/structs, metadata/token/AMX types and >64-bit integers are refused.
- **Constants (`CONSTANTS_BLOCK`):** `SETTYPE` followed by `INTEGER` (signed-rotated bitcode
  encoding) or `NULL` (integer/pointer), at module or function scope.
- **Function body (`FUNCTION_BLOCK`):** `DECLAREBLOCKS [1]` (single basic block) and exactly one
  `INST_RET` with either no operand (void return) or one relative value operand naming a decoded
  constant or parameter with the function return type. All other instructions — including calls,
  branches, loads/stores, GEPs and any matrix/intrinsic operations — fail closed as unsupported
  semantics; an `air.simdgroup_matrix_8x8` metadata marker is explicitly refused. Multiple basic
  blocks and multiple functions are refused.
- **Metadata (`METADATA_BLOCK`):** `METADATA_STRING_OLD`, `METADATA_VALUE`, `METADATA_NODE`,
  `METADATA_NAME`/`METADATA_NAMED_NODE` for exactly one AIR entry named metadata
  (`!air.kernel`, `!air.vertex` or `!air.fragment`) naming the single function. The entry node must
  be `{ptr @function, outputs, inputs}`; for compute the inputs list must contain one argument
  descriptor node per function parameter, each starting with the matching integer index constant.
  Metadata records outside this set (for example `METADATA_STRINGS`) and unknown records are
  refused. Forward/out-of-range type, value, node and named-metadata references fail closed.

`nvmtl_air_decode_to_text()` emits only the canonical textual subset for a module decoded by this
API (type names, `target triple`/`target datalayout`, one `define`, `entry:` + `ret`, named AIR
metadata and the reachable/metadata node list with node ids assigned in bitcode order). It is not
a general LLVM AsmWriter; unsupported text syntax is never invented. The AIR text frontend remains
text-only and is not wired to this API.

### 7.2 Verification and nonactivation

- `nice -n 15 make -j2 test-item303-air-decode-semantic` builds/runs
  `tests/test_air_decode_semantic.c` with hand-authored binary fixtures and independent expected
  semantic values (typed signature, module/function constants, void/i32/negative/parameter return,
  internal linkage, metadata graph, exact expected text) plus invalid-reference, unknown-record,
  unsupported-version/type/function/metadata, limit, malformed, truncated, oversize and matrix-unroll
  rejection cases. `tests/test_item303_semantic_audit.py` checks source/wiring, gate unwired, cache
  `a1` frozen, legacy anchors and the compiled object symbol table.
- `test_item303_air_decode_boundary.py` and the Item 302 dependency audit continue to cover the
  structural 1C boundary and standalone core source/build recipes.
- **No activation:** no production file calls the semantic API or text emitter; the standalone
  gate remains unwired/default-OFF; `NVMTL_CACHE_CONTRACT_VERSION` stays `a1` and the AIR text cache
  key/kind are unchanged; `NVMTLLibraryLoad.m` and the legacy LLVM/air-opt fallback are unchanged.
  The semantic API does not read or write cache records; a future standalone decoder still needs
  its own gateway, distinct cache namespace and real AIR fixture coverage.

### 7.3 Precise remaining gaps

Version 0/1 modules, value-symbol-table names, multiple functions/blocks, aggregate/float/wide
constants, legacy typed pointers, metadata strings blobs/debug metadata, control flow, calls,
intrinsics, AIR argument kinds beyond a minimal scalar descriptor check, other instructions, the
simdgroup unroll/byte-GEP pass, the versioned `libnullarc_air_decode.dylib` ABI/loader, distinct
cache namespace, real AIR bitcode fixtures and any GPU/runtime/hardware evidence remain out of
scope and unclaimed.
