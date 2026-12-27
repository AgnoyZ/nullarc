# Item 336 — AIR IDENTIFICATION_BLOCK (id 13) and adjacent container blocks

- **Status:** CPU-only, offline, read-only corpus measurement plus strict pure-C
  decoder container support and own synthetic regression fixtures. No LLVM,
  Vulkan/Turnip/RADV, metal2vulkan or libLLVM dependency/load/fallback. No
  production registration, Makefile/CI change, 2M interpolation change,
  deployment, merge, reboot or GPU submission.
- **Baseline:** `origin/main` `550c62a`, branch `AgnoyZ/item336-air-block13`,
  independent PR to `main`.
- **Prerequisite:** PR #290 at commit `97ffc64f` (2P tool
  `tools/item330_air_corpus` + explicit 19-file manifest). It is not merged in
  `main`; for integration verification its committed files were extracted with
  `git archive 97ffc64f` into an ignored temporary directory in this worktree.
  This branch's PR contains only its own increment. If PR #290 is not present,
  the corpus reproduction step requires it; nothing here substitutes fixtures
  for corpus coverage.

## 1. Verified block identity, version and position (all 187 sampled entries)

The PR #290 default sample is unchanged: 19 manifest files (QuartzCore 1,
CoreImage 14, SkyLight 1, RenderBox 2, MediaCoreUI 1), default limits
(48/framework, 192 total, 2 MiB/entry, 4 MiB/section, 2 GiB read budget),
187 attempted entries (QuartzCore 48, CoreImage 48, SkyLight 31, RenderBox 48,
MediaCoreUI 12), 187 unique raw-AIR SHA-256 values, 3,523 unique entries and
2,458 unique bitcode modules in the inventory.

Read-only bitstream analysis of all 187 sampled AIR modules established:

| Property | Observed across 187 entries |
| --- | --- |
| Top-level block ID sequence | `13, 8, 25, 23` in all 187 |
| Block identity | LLVM `IDENTIFICATION_BLOCK_ID = 13` |
| Position / multiplicity | first top-level block, exactly one per entry |
| Block header | abbreviation width 5, block length 3 words (12-byte body) |
| Records | code 1 `IDENTIFICATION_CODE_STRING` (char6 array, length 0 = empty producer), then code 2 `IDENTIFICATION_CODE_EPOCH` with operand 0 (`BITCODE_CURRENT_EPOCH`) |
| Local abbreviations | two: `[literal 1][array char6]` and `[literal 2][vbr6]` |
| Wire body | byte-identical body in all 187 entries |
| Adjacent top-level containers | block 23 `STRTAB_BLOCK` (`[1:blob]`) and block 25 `SYMTAB_BLOCK` (`[1:blob]`, non-empty 112..9,376-byte blob) in all 187 |
| Adjacent module container | block 26 `SYNC_SCOPE_NAMES_BLOCK`, once per module in all 187, two `SYNC_SCOPE_NAME` records (12-char `singlethread`, 0-char system scope) |

The decoder is pure C and does not link or call LLVM; block IDs/record codes
follow the public LLVM bitcode format (LLVM `LLVMBitCodes.h` /
`BitcodeReader.cpp`: identification block read only at top level immediately
before the module, epoch must equal current epoch 0, arbitrary other record
code is invalid).

## 2. Strict pure-C decoder change

`src/nmplugin/nvmtl_air_decode.c` (header contract notes in
`nvmtl_air_decode.h`; contract/version, public gateway ABI, cache namespace and
all shared registration unchanged):

- **Block 13 `IDENTIFICATION_BLOCK`** (semantic decoder only; structural
  `nvmtl_air_decode_scan()` keeps its documented fail-closed record boundary):
  allowed only at top level, at most one, and only before module/strtab; duplicate
  block or late position -> `MALFORMED` at block 13. Code 1 `STRING`: bounded
  non-blob char sequence (empty allowed), chars must be 1..0x7f, duplicate
  `STRING` -> `MALFORMED`; blob payload -> `MALFORMED`. Code 2 `EPOCH`: exactly
  one non-blob operand, duplicate -> `MALFORMED`, bad arity/payload ->
  `MALFORMED`, non-zero epoch -> `UNSUPPORTED_VERSION`. Unknown record code ->
  `UNSUPPORTED_RECORD` with block 13 and the exact record code. Generic
  abbreviation, block-length, array/blob length and operand limits still apply
  fail-closed (undefined abbrev, malformed abbrev, oversized block length,
  truncated input, oversized array length tested).
- **Adjacent same-class container blocks** (all 187 entries contain them):
  - `SYMTAB_BLOCK` (25), top-level, at most one, exactly one non-empty bounded
    `SYMTAB_BLOB` (code 1) record; duplicate block / empty block / empty blob /
    duplicate blob / wrong record code / nested use rejected. The opaque blob
    internals are not interpreted and never enter canonical text.
  - `SYNC_SCOPE_NAMES_BLOCK` (26), module-level only, at most one, non-empty,
    unique `SYNC_SCOPE_NAME` (code 1) ASCII string records; empty system-scope
    name record allowed, empty block / duplicate block / unknown record / blob /
    invalid char rejected.
- Nothing is skipped unconditionally: every new block/record is parsed through
  the bounded bitstream reader and every accepted record is checked for
  position, multiplicity, record/payload shape, character/epoch bounds.
- The accepted semantic IR, canonical text, function/type/constant/metadata
  limits and rejection status codes are unchanged. 2M interpolation semantics
  and public registration files were not touched.

## 3. Before/after measurement (same manifest, same limits, NIR/ACO available)

The same PR #290 corpus tool and manifest were run before and after the change,
with isolated fresh cache directories and the audited mainline strict
gateway/NIR-ACO artifacts. Full sanitized numbers are in
`docs/item336-air-block13-summary.json`.

| Stage | Before | After |
| --- | --- | --- |
| MTLB (denominator 3,523) | 3,523 success (100%) | 3,523 success (100%) |
| AIR decode: attempted / success / failure | 187 / 0 / 187 | 187 / 0 / 187 |
| AIR decode first errors | `decode_unsupported_block:block=13` 187 | `decode_semantic_limit:block=17:record=1` 181; `decode_unsupported_semantic:block=17:record=18` 3; `decode_unsupported_semantic:block=17:record=8` 3 |
| AIR decode unattempted (3,336) | unsupported function type 2,874; not sampled 456; name over 63-byte gateway limit 6 | identical |
| NIR | status `not_attempted`, attempted 0, success 0, `success_rate: null` | `not_attempted`, attempted 0, success 0, `success_rate: null` |
| Real ACO ISA | status `not_attempted`, attempted 0, success 0, `success_rate: null` | `not_attempted`, attempted 0, success 0, `success_rate: null` |

Crossing block 13 is **not** counted as AIR decode success: the block 13 first
error is gone (block 13 parsed on all 187 real entries), and all 187 entries
now move to the next semantic rejection inside `TYPE_BLOCK` (17). NIR and real
ACO ISA remain explicitly `not_attempted` with null success rate, not fake 0%.
`bytes_read_from_inputs` is 932,936,256 in both runs; timeouts and abnormal
exits are 0.

## 4. Next blockers ranked by affected entries

1. `decode_semantic_limit:block=17:record=1` — 181/187 (96.8%): `TYPE_BLOCK`
   `NUM_ENTRY` exceeds the existing `NVMTL_AIR_SEM_MAX_TYPES = 16` cap (observed
   `NUM_ENTRY` 10..286). This is the primary next semantic gap, not a container
   block.
2. `decode_unsupported_semantic:block=17:record=18` — 3/187: new LLVM
   `STRUCT_ANON` type form.
3. `decode_unsupported_semantic:block=17:record=8` — 3/187: legacy typed
   `POINTER` type form.
4. After those type gaps, statically present container blocks still refused
   fail-closed in every sampled module: module blocks 9 (`PARAMATTR`), 10
   (`PARAMATTR_GROUP`), 14 (`VALUE_SYMTAB`), 21 (`OPERAND_BUNDLE_TAGS`),
   22 (`METADATA_KIND`) — 187/187 entries each — plus multi-function modules
   (55/187 entries have 2..78 function blocks vs the one-function limit).
   These are not skipped; they remain explicit rejections until their spec
   parsing/semantics are implemented.

## 5. Dependency, loading and fallback audit

Same audited build path as PR #290 (`build_gateway.sh` + `build_dylib.sh` +
read-only probe sources), artifacts kept in ignored local build directories:

- Probe (45 exported symbols): depends only on `libSystem.B.dylib`.
- Gateway (11 exported symbols, exact ABI list): depends only on
  `libSystem.B.dylib`.
- NIR/ACO dylib (6 exported symbols, exact ABI list): depends only on
  `libSystem.B.dylib`, `libc++.1.dylib`, `libz.1.dylib`.
- Forbidden dependency matches and forbidden undefined symbols for
  metal2vulkan, Vulkan/Turnip/RADV and libLLVM: 0; all audited artifacts are
  system-only.
- Runtime probe: strict gateway ABI 3, decoder contract 1, `forbidden_calls=0`,
  `dlopen_bad=0`, legacy fallback paths executed 0, isolated cache, no timeouts
  or abnormal exits.
- Decoder source audit: no `dlopen`/`dlsym`/`posix_spawn`/`LLVM*`/Vulkan/IOKit/
  dlfcn include or `libLLVM`/`air-opt` references; `nvmtl_air_decode.o` undefined
  symbols contain none of the forbidden patterns.

## 6. Regression and privacy checks

- Own fixture/regression test `tests/test_item336_air_block13.c` (independent
  hand-authored bit writer, original fixtures including the real-corpus-shaped
  block 13, positive SYMTAB/SYNC_SCOPE cases, duplicate/unknown/non-zero
  epoch/position/blob/char/bad-abbrev/oversized-length/truncated/nested negative
  cases, canonical text unchanged): **108 checks, 0 failures**.
- Existing decoder regressions re-run:
  `tests/test_air_decode_semantic.c` (177 checks OK),
  `tests/test_air_decode_bitstream.c` (106 checks OK),
  `tests/test_item303_air_decode_boundary.py` OK,
  `tests/test_item303_semantic_audit.py` OK,
  `tests/test_item317_air_cache_gateway.py` OK (985 checks; frontend compile
  skipped without a passed dylib),
  `tests/test_item318_air_strict_loader.py` OK (831 checks; frontend compile
  skipped without a passed dylib).
- `tests/test_item319_air_buffer_ops.py` fails on its source-interface audit
  already on the untouched `main` baseline (the gateway references newer
  item319/item326 decoder interfaces); this change did not touch the gateway or
  that test and did not introduce it.
- Own automation `tests/test_item336_air_block13.py` compiles/runs the own C
  test and the two existing decoder C tests, runs decoder symbol/dependency
  static audits and the privacy audit of committed deliverables.
- Committed files contain only own fixtures/code, this doc and sanitized
  statistics: no system bitcode/IR, entry names, raw system bytes, absolute
  host paths, framework file paths, serials or credentials. Raw reports and
  build outputs remain ignored.

## 7. Integration baseline and remaining work

- Integration baseline: `550c62a` + PR #290 `97ffc64f` tool, no other branches
  modified. Re-verify when #290 merges; if it is absent, only the PR #290-based
  corpus reproduction is unavailable, while decoder tests and own fixtures are
  self-contained.
- Remaining: `TYPE_BLOCK` capacity/type-form semantics (primary next gap),
  multi-function support, module container blocks 9/10/14/21/22, and the
  still-unattempted 2,874 non-{0,1,2}-type entries and 6 over-length names.
  No entry has yet reached NIR or real ACO ISA from the genuine corpus; no
  hardware or deployment claim is made.
