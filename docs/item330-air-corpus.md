# Item 330 / AIR 2P — bounded system metallib AIR corpus inventory and strict stage measurement

- **Status:** CPU-only, offline, read-only corpus measurement tool, dedicated
  tests and sanitized summary. No shared compiler, Makefile or CI registration
  was modified. No GPU submission, installation, system change, deployment,
  merge or force push was performed.
- **Baseline:** `b8d39de` (latest `origin/main` at branch creation), independent
  branch `AgnoyZ/item330-air-corpus`, PR to `main`.
- **Scope item:** 2P. The tool adds only dedicated code under
  `tools/item330_air_corpus/`, own tests under `tests/` and this documentation.
  It reuses the mainline strict standalone entries:
  * production strict compile entry `nvmtl_air_strict_compile_expected()`
    (compiled into the probe from read-only mainline sources, calling the
    strict gateway then the strict NIR/ACO loader);
  * mainline `tools/item317_air_cache_gateway/build_gateway.sh` and
    `tools/stage3_air_nir_poc/build_dylib.sh` outputs under ignored
    `build/item330/`.
  It does not duplicate 2M interpolation, 2N build or 2O MSL fixtures; the
  end-to-end fixture test reuses the existing mainline Item 323 hand-authored
  bitcode writer (`tests/item323_air_fixture.h`) through a tiny generator.

## 1. Inputs, confinement and bounds

`tools/item330_air_corpus/manifest.json` is the explicit input manifest: 19
system `.metallib` resources across the five permitted frameworks
(QuartzCore 1, CoreImage 14, SkyLight 1, RenderBox 2, MediaCoreUI 1). The tool
hard-codes only these framework roots and the `Resources` /
`Versions/Current/Resources` resource roots; the manifest cannot add another
root. Every candidate path is resolved with `realpath()` and must remain under
`<framework>/Resources/` or `<framework>/Versions/<component>/Resources/`, so a
symlink escaping its framework is rejected. Paths are deduplicated by resolved
path, `(dev, inode)` and full content SHA-256; slices, bitcode modules and
bitcode entries are also deduplicated by content hash. There is no `find /`,
root, `/Volumes`, system-library or user-data scan; only the listed files are
opened read-only and only bounded ranges are read.

Default limits (all recorded in the report, overridable on the CLI): 64 files,
256 slices, 8192 metadata entries/slice, 48 entries/framework, 192 entries
total, 2 MiB/entry wrapper, 4 MiB/section, 2 GiB total read budget, 10 s/entry
timeout, 300 s total timeout, 1024 MB child memory limit (probe `setrlimit`),
1 MiB read chunks. Caches are isolated in a fresh temporary directory under
ignored `build/item330/`, which is removed after the run; the NIR loader disk
cache is disabled (`NVMTL_AIR_NIR_CACHE=0`).

## 2. Measured baseline (default limits, sanitized)

Full sanitized machine summary: `docs/item330-air-corpus-summary.json`.

### 2.1 Inventory (content-deduplicated)

| Category | Unique | Occurrences / notes |
| --- | ---: | --- |
| Containers | 19 | 19 listed/present, 0 duplicate, 0 missing, 0 parse failure |
| Slices | 101 | 15 MTLB bitcode containers, 86 compiled Mach-O slices, 0 unknown |
| Bitcode modules (raw AIR bitstreams) | 2458 | 5868 references (3410 duplicate references); 17,568,820 unique bytes |
| Bitcode entries (wrapper-bearing) | 3523 | 5868 occurrences, 2345 duplicate occurrences excluded; all wrappers valid |
| — from top-level MTLB slices | 3517 | 3552 occurrences, 35 duplicates excluded |
| — from embedded `__metallib` sections | 6 | 2316 occurrences from 110 unique bitcode-bearing embedded MTLBs, 2310 duplicates excluded |
| Bitcode entry types | 3523 | type 0: 73, type 1: 186, type 2: 390 (mapped: 649); type 4: 1806, type 5: 1068 (unmapped: 2874) |
| Helper symbols (`_agc.*` in compiled `__visible` symtabs) | 2 | 52 occurrences; 915 visible entry symbols also tracked separately |
| Non-enumerable items | — | 86 compiled Mach-O slices; 4900 unique metadata-only embedded MTLB containers (10,058 metadata descriptors); 0 unknown slices, 0 metadata-only top-level entries |

Per framework unique bitcode entries: QuartzCore 180, CoreImage 3218, SkyLight
31, RenderBox 82, MediaCoreUI 12. Entries whose bitcode content is shared
across containers (for example one module backing many CoreImage entry names)
are counted once per unique `(raw AIR SHA-256, entry name, type)` content key
and attributed to the first framework/container in manifest order; duplicates
remain visible in the occurrence/duplicate counters.

### 2.2 Stage statistics (numerator / denominator, coverage, unattempted)

Stage definitions:

1. **MTLB** — function metadata decoded and a valid bounded AIR wrapper/raw
   bitstream extracted.
2. **AIR decode** — mainline strict gateway v3 produced canonical AIR text.
3. **NIR** — mainline `libnullarc_air_nir` Compute ABI v1 / Graphics ABI v2
   accepted the text and lowered/validated NIR.
4. **Real ACO ISA** — the same mainline dylib returned real ACO GFX11 Wave32
   ISA ending in `s_endpgm` (no synthetic ISA).

| Stage | Denominator | Attempted | Success | Failure | Success rate | Unattempted breakdown |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| MTLB | 3523 | 3523 | 3523 | 0 | 100.0% | 0 |
| AIR decode | 3523 | 187 | 0 | 187 | 0.0% (187 measured) | 2874 unsupported function type, 456 not sampled, 6 entry name over 63-byte gateway limit |
| NIR | 3523 | 0 | 0 | 0 | **N/A (0 attempted, not 0%)** | 2874 unsupported type, 456 not sampled, 187 AIR decode failure, 6 name over limit |
| Real ACO ISA | 3523 | 0 | 0 | 0 | **N/A (0 attempted, not 0%)** | 2874 unsupported type, 456 not sampled, 187 AIR decode failure, 6 name over limit |

Per-framework AIR decode sampled attempts (all failed at the same first reason):
QuartzCore 48/180 attempted, CoreImage 48/3218, SkyLight 31/31, RenderBox
48/82, MediaCoreUI 12/12 — total 187. NIR and real ACO ISA were available
(Mesa-built mainline dylib audited) but are correctly reported as
`not_attempted` with `success_rate: null` because zero entries passed strict
AIR decode; no fixture result is substituted for corpus coverage. When
`MESA_DIR`/`MESA_BUILD` are absent the tool exits `2` and marks NIR/ACO
`UNAVAILABLE`, never 0%.

### 2.3 High-frequency blockers and recommendations

| Stage / reason | Count | Share | Recommendation |
| --- | ---: | ---: | --- |
| AIR decode `decode_unsupported_block:block=13` | 187 | 100% of 187 attempted | Extend the strict AIR semantic decoder allowlist/record coverage for bitcode block id 13 before modules reach NIR; this single first blocker gates all observed NIR/ACO coverage. |
| Unattempted `unsupported_function_type` (MTLB type 4/5) | 2874 | 81.6% of 3523 entries | Verify Metal semantics/ABI of MTLB function TYPE values outside {0,1,2} before mapping them to strict gateway stages; they stay explicitly unattempted rather than mislabeled. |
| Unattempted `entry_name_over_limit` | 6 | 0.2% | The strict gateway caps entry names at 63 bytes; these six embedded `__metallib` entries stay unattempted unless the gateway limit/ABI is revisited. |
| Unattempted `not_sampled` | 456 | 12.9% | Bounded sample cap (48/framework, 192 total); raise via CLI within time/memory/read budgets if broader decode coverage is required. |
| Compiled slices / helper symbols | 86 slices, 2 helpers | — | Keep compiled Mach-O slices, embedded metadata-only MTLBs and `__visible` helper symbols in their own inventory categories; they are not enumerable AIR bitcode entries. |

## 3. Dependency evidence (zero forbidden runtime edges)

- The probe is compiled from read-only mainline strict sources and calls
  `nvmtl_air_strict_compile_expected()` with `NVMTL_AIR_STRICT=1`, isolated
  cache, and forbidden-call instrumentation for LLVM/air-opt/legacy
  translator/spawn edges. Its only `dlopen` target is the exact resolved
  mainline `libnullarc_air_nir.dylib`; any other path increments a bad-dlopen
  counter and fails closed.
- Artifact audits (full report, sanitized in summary) use `otool -L`,
  `nm -u` and `nm -gU`: all three audited artifacts link only system
  libraries (probe: `libSystem.B.dylib`; gateway: `libSystem.B.dylib`; NIR/ACO
  dylib: `libSystem.B.dylib`, `libc++.1.dylib`, `libz.1.dylib`). Forbidden
  dependency matches and forbidden undefined symbols for metal2vulkan,
  Vulkan/Turnip/RADV and libLLVM are all **0**. Gateway exports exactly 11 ABI
  symbols; the NIR/ACO dylib exports exactly 6 ABI symbols.
- Runtime evidence: gateway ABI 3 / decoder contract 1, `forbidden_calls=0`,
  `dlopen_bad=0`, legacy environment variables removed, legacy fallback paths
  executed = 0.
- The end-to-end own-test (below) verifies the full mainline path on a
  synthetic MTLB wrapping the existing Item 323 hand-authored compute fixture:
  AIR decode success, NIR success and real ACO ISA success (non-empty ISA
  ending in `s_endpgm`, Wave32), with zero forbidden calls.

## 4. Tests and privacy audit

`nice -n 15 python3 -B tests/test_item330_air_corpus.py` covers: manifest
schema and path confinement (symlink escape, traversal, disallowed framework /
root, duplicate resolved path, inode and content, missing input and read-budget
`UNAVAILABLE`); MTLB/FAT/Mach-O parsing, shared modules, duplicate entries,
metadata-only entries, embedded bitcode metallibs, truncation and bad-magic
reasons, helper/visible symbol extraction; bounded sampling, oversize entries,
timeout, abnormal exit, bad output, forbidden-call violation, dependency
`UNAVAILABLE` handles, repeat determinism and stage arithmetic consistency
(`attempted + unattempted = denominator`, reason sums, chain
`nir.attempted = air_decode.success`, `aco.attempted = nir.success`, per-framework
sums equal global, null rate for zero attempts); dependency/static audits; the
Mesa end-to-end fixture (skips as UNAVAILABLE when Mesa is absent); a tiny
real-corpus bounded run when the system inputs exist; and a privacy audit of
all committed deliverables (text only, no host paths, no raw bitcode magic, no
real system symbols/file names in the summary).

Committed deliverables contain only sanitized summaries, code, own tests and
rerun instructions. No system binary, bitcode, IR text, entry name or host
path is uploaded. Raw reports and build artifacts remain under ignored
`build/item330/`.

## 5. Rerun instructions (CPU-only, single-threaded)

```sh
# Build/run with the mainline strict gateway + NIR/ACO entry (Mesa tree is
# external and read-only; NIR/ACO stages become UNAVAILABLE without it):
nice -n 15 env MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  python3 -B tools/item330_air_corpus/air_corpus.py \
    --report-out build/item330/report.json \
    --summary-out build/item330/summary.json

# Small bounded sample (e.g. for quick verification):
nice -n 15 env MESA_DIR=<...> MESA_BUILD=<...> \
  python3 -B tools/item330_air_corpus/air_corpus.py \
    --max-entries-per-framework 2 --max-entries-total 6

# Dedicated regression / privacy / dependency audit + end-to-end fixture:
nice -n 15 env MESA_DIR=<...> MESA_BUILD=<...> \
  python3 -B tests/test_item330_air_corpus.py
```

The tool calls `os.nice(15)` itself and builds sequentially (no `-j`, no
whole-repo CI or Makefile target); when another compile job is already active,
prefer light steps first. If `MESA_DIR`/`MESA_BUILD` are unset, only the
MTLB/AIR decode measurement runs and NIR/ACO are marked `UNAVAILABLE` with exit
code 2.

## 6. Limitations

- Only the explicit manifest's framework Resources files are sampled; no
  directory-wide or system-wide discovery is performed.
- Sample size is bounded; unattempted counts are reported per stage and are
  never treated as 0% success.
- The strict gateway accepts only its guarded hand-authored AIR subset; the
  measured genuine corpus stops at the strict decoder's first unsupported
  block (block 13) in all sampled attempts.
- MTLB function TYPE values outside {0,1,2} are not mapped to gateway stages;
  this is a measured coverage limitation, not a decode failure claim.
- Compiled Mach-O slices, embedded metadata-only MTLBs and helper symbols are
  inventory categories only; they cannot yield AIR bitcode entries.
- Offline CPU-only measurement only; no GPU execution, pixel result, hardware
  acceptance, deployment or merge is claimed.
