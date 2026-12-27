# Item 339 — AIR TYPE_BLOCK table budgets, structures, legacy pointers and validation

- **Status:** CPU-only, offline, read-only corpus remeasurement plus strict
  pure-C decoder TYPE_BLOCK support and own synthetic regression fixtures. No
  production registration, Makefile/CI change, 2M interpolation change, merge,
  deployment, reboot or GPU submission.
- **Baseline:** original `origin/main`
  `769f306126d93dc6fd77d1202364804fdb2b4ce7`, then integrated with current
  `main` `f2c4aa4a9f7a13ee92faa42d8a5acb104e668082` (PR #293/#294/#299/#290
  merged); branch `AgnoyZ/item339-air-type-table`, independent PR to `main`.
- **Prerequisites:** PR #293 at `576a72e48f2e2d2487ac34d4eb9f83ec3c1013a1`
  (item336 block 13 / container decoding), PR #290 at
  `97ffc64f3c03ccdbbf5fc467625961ade77c1284` (item330 bounded corpus tool and
  19-file manifest) and PR #294 (`913ed0a171410305c8d57019e61d20d2d79fdce6`,
  item327 interpolation). They are now merged into `main`; this branch merges
  current `main` and retains only the canonical conflict resolution and its
  dedicated test updates.
- **Observed drift (reported, not merged):** while this task ran,
  `origin/main` advanced from the recorded `769f3061` base to
  `9e756b043781db7468b5de41de48da58b41ca3a8` (merged PR #286 item328, which
  touches standalone/plugin files only) and PR #294 head advanced from the
  requested `7d8054ab` to `913ed0a171410305c8d57019e61d20d2d79fdce6`
  (audit-tool-only commit preserving raw subprocess bytes). This branch stays
  on the recorded base, contains no #286 or #294 changes, and interpolation
  was validated against the requested `7d8054ab` commit.

## 1. Same-sample reproduction and first-error migration

The item330 tool and manifest were run with fresh isolated caches under
ignored build directories, Mesa external build read-only, default limits, and
single-threaded nice 15 execution:

```sh
nice -n 15 env MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  python3 -B tools/item330_air_corpus/air_corpus.py \
    --report-out build/item330/baseline-report.json \
    --summary-out build/item330/baseline-summary.json
# then the same command after the decoder change into final-after-*.json
```

Both runs reproduce the 19 manifest files, 3,523 unique bitcode entries, 2,458
unique bitcode modules, 187 sampled entries (QuartzCore 48, CoreImage 48,
SkyLight 31, RenderBox 48, MediaCoreUI 12) and the same 187 unique raw-AIR
SHA-256 values (sorted-list digest
`323640d96cc64fe1b2d9dc8239e3217ce1bbe91b1fc330066354112ac4f21c5b`).

| Stage | Before | After |
| --- | --- | --- |
| MTLB (denominator 3,523) | 3,523 attempted / 3,523 success / 0 failure | identical |
| AIR decode | 187 attempted / 0 success / 187 failure | 187 attempted / 0 success / 187 failure |
| AIR first errors | `decode_semantic_limit:block=17:record=1` 181; `decode_unsupported_semantic:block=17:record=18` 3; `decode_unsupported_semantic:block=17:record=8` 3 | `decode_unsupported_semantic:block=17:record=6` 81; `decode_unsupported_semantic:block=17:record=10` 72; `decode_unsupported_semantic:block=17:record=16` 34 |
| AIR unattempted (3,336) | unsupported function type 2,874; not sampled 456; name over 63-byte limit 6 | identical |
| NIR | `not_attempted`, attempted 0, success 0, `success_rate: null` | identical |
| Real ACO ISA | `not_attempted`, attempted 0, success 0, `success_rate: null` | identical |

`bytes_read_from_inputs` is 932,936,256 in both runs; timeouts and abnormal
exits are 0; forbidden calls and bad dlopen counters are 0. With PR #301
PARAMATTR block 9/10 support merged onto main, block 10 is no longer the first
error; all 187 entries stop at the deferred TYPE_BLOCK semantic consumer
(`block=17:record=6` OPAQUE 81, `record=10` HALF 72, `record=16` METADATA 34).
Crossing block 17 is **not** counted as AIR decode success, and NIR/ACO remain
explicitly `not_attempted` with null success rate. The old `decode_unsupported_block:block=10`
187 distribution is retained only as a rejected negative expectation in the
item330/item339 tests.

Measured real type-table scale across the 187 entries: `NUM_ENTRY` 10..286
(actual non-`STRUCT_NAME` type count matches `NUM_ENTRY` in all 187), 3,703
legacy pointer records with address spaces 0..4, 783 arrays (max 32,768
elements), 1,116 vectors (2..4 lanes), 2,051 struct records (max 52 fields),
876 `STRUCT_NAME` records (max 50 chars), 298 opaque types, 1,861 function
types (max 41 parameters), 782 integers (width 1..64), and no forward/self
type references in the sample. All observed type record codes are
`2,3,5,6,7,8,10,11,12,16,18,19,20,21`; `STRUCT_NAME` is always followed by
`STRUCT_NAMED` (578) or `OPAQUE` (298).

## 2. Decoder increment (`src/nmplugin/nvmtl_air_decode.{c,h}`)

- **Budgets from measurement:** `NVMTL_AIR_SEM_MAX_TYPES` 16 -> 512;
  `NVMTL_AIR_SEM_MAX_TYPE_PARAMS` 48 (max 41 measured);
  `NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS` 56 (max 52);
  `NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS` 65,536 (max 32,768);
  `NVMTL_AIR_SEM_MAX_STRUCT_NAME` 56 (max 50). Over-budget shapes fail with
  `ERR_SEMANTIC_LIMIT`; function-definition parameter cap remains 8.
- **NUM_ENTRY and length/overflow validation:** `NUM_ENTRY` must be present,
  unique, first, within budget, and equal the actual non-`STRUCT_NAME` type
  count at TYPE_BLOCK exit/finalize. Every record validates exact arity,
  packed/vararg flags, uint32/uint64 bounds before casts, array length bounds,
  struct-name length/chars, and `rec->count` arithmetic; blob payloads are
  rejected. Unknown type codes (`>26`) fail with `UNSUPPORTED_RECORD`; known
  but unimplemented LLVM type codes fail with `UNSUPPORTED_SEMANTIC`.
- **Structures and legacy pointers:** `STRUCT_ANON` (18), `STRUCT_NAME` (19),
  `STRUCT_NAMED` (20), `ARRAY` (11) and legacy typed `POINTER` (8,
  `[pointee, addrspace]`) are parsed into the module type table with
  `is_packed`, `is_named`, `field_count`, `field_types[]`, `elem_type`,
  `array_len`, `pointee_type` and `addrspace`. Opaque pointer (25) and
  existing supported types keep their contract.
- **Forward pointers vs value recursion:** non-pointer type references must
  be strictly backward, rejecting self/forward value recursion through
  structs, arrays, vectors and functions. A legacy pointer pointee may
  forward-reference a later type within `NUM_ENTRY` (fixed-size indirection,
  including recursive structs through a pointer); self-pointers and forward
  targets beyond `NUM_ENTRY` fail with `INVALID_REFERENCE`.
- **Fail-closed semantic deferral:** real records outside the active flag
  subset (`FLOAT`/`VECTOR` without `FLOAT_VECTOR`, `HALF`, `LABEL`, `OPAQUE`,
  `METADATA`, vector-of-half) are structurally parsed and shape-checked, then
  rejected with their originating block-17 coordinates at the first later
  semantic consumer or finalize. This preserves the Item 303/316 negative
  contracts while allowing the real type table to be audited without silently
  widening canonical IR text. No canonical text, cache, gate or registration
  behavior changed.

## 3. Tests, sanitizer and regression comparison

`tests/test_item339_air_type_table.c` (524 checks, hand-authored bitstreams)
covers budget boundaries (512 types, 286 real-max table, 56 fields, 48 params,
65,536 array elements, 56-char struct names), nested struct/array/vector/
function/pointer tables, address spaces 0..4, legal forward pointer recursive
struct, self/forward value recursion rejection, NUM_ENTRY missing/duplicate/
low/high/over-budget, actual-count over budget, arity/integer-overflow shapes,
unknown records, deferred coordinates, truncation across every prefix of a
small fixture and a large-table tail, and free paths. It passes normal and
AddressSanitizer+UndefinedBehaviorSanitizer builds (macOS platform has no
LeakSanitizer; `leaks --atExit` reports 0 leaks for the normal test binary).
`tests/test_item339_air_type_table.py` builds/runs these checks, audits decoder
source/symbols (no dlopen/dlsym/spawn/system/getenv/LLVM/Vulkan symbols and
expected exported symbols), and runs the deliverable privacy/summary audit.

Regression results before/after on the isolated combination (same Mesa
external build):

- decoder bitstream: 106 checks OK; decoder semantic: 177 checks OK after
  updating only the over-budget negative fixture to the measured budget
  boundary; item336 block13 test: OK before and after.
- item316: 667 checks OK before/after; item317: 1,206 checks OK with real
  Mesa frontend before/after; item318: 1,409 checks OK with real Mesa frontend
  before/after.
- item319: main now includes PR #299 interface-contract validation; its
  interface self-tests pass (6 checks), hermetic harness passes 302 checks / 0
  failures, and Mesa release/debug frontend runs pass 519 checks / 0 failures
  each with identical evidence. The older pre-#299 24 audit violations / 301
  checks / 1 `unknown flag bit 3` failure remain the historical baseline.
- item327 combination (#294): render capture 992 checks OK hermetically and
  real Mesa release/debug parity evidence OK; ObjC integration OK; combined
  tree uses the item327 guarded 2-field struct wire shape only under its exact
  `VERTEX_VBO|FLOAT_VECTOR` guard, leaving interpolation evidence unchanged.

## 4. Dependencies, components, whole-bundle scope and privacy

Build inputs are the read-only mainline decoder/gateway/strict-loader sources
plus the item330 probe; audit evidence: decoder object has no forbidden
imports (only libc allocation/string symbols), gateway dylib depends only on
`libSystem.B.dylib` (11 exported ABI symbols), corpus probe only on
`libSystem.B.dylib` (45 symbols), NIR/ACO dylib only on `libSystem.B.dylib`,
`libc++.1.dylib`, `libz.1.dylib` (6 ABI symbols); forbidden dependency and
undefined-symbol matches for metal2vulkan, Vulkan/Turnip/RADV runtime and
libLLVM are 0; runtime forbidden-call/dlopen-bad counters are 0; no fallback
path is executed. These are component-level audits: the production
`NVMTLDriver.bundle` was not rebuilt or touched (decoder remains unwired in
this increment), shared-bundle legacy anchors remain reported separately, and
no bundle-wide zero-anchor claim is made. No system sample, host path, raw
bitcode/IR, entry name or diagnostic log is committed; raw reports stay under
ignored `build/`. Hardware execution, client pixels/readbacks and full CI
remain untested and are left to their designated acceptance items.
