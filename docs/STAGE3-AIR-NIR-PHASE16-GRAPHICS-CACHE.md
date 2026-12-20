# Stage 3 Phase 16 — Graphics Parity & AIR→NIR→ACO Disk ISA Cache Warm-Start

Branch: `AgnoyZ/wave7c-p11-2-stage3-phase16-isa-cache` (Wave 7C / P11-2, Item 207)
Status: **strictly offline**; no `--live` GPU/Metal/VCN probe, no install into `/System`, `/Library` or EFI.
`kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`).

This phase closes three graphics/latency gaps and adds an atomic, bounded, fail-closed disk ISA cache in front of the
opt-in AIR→NIR→ACO compiler. Everything here is CPU-only: the dylib links Mesa NIR/ACO statically, opens no device,
and never touches a live driver bundle.

---

## 1. MRT1-only + `air.discard_fragment` fragment lowering

**Symptom.** Fragment shaders that export only `[[color(1)]]` (`render_target` index 1) and call
`@air.discard_fragment` were refused with `UNSUPPORTED:fragment`. The underlying failure was a real inliner bug:
when a helper function ended in `unreachable` (the natural terminator after a discard), the inliner left that
`unreachable` as a kernel `jump_return`/terminator inside a nested branch. The structurizer then predicated the
kernel's real output store in a block that no longer dominated the later hoisted MRT export, so ACO rejected the
shader with:

```
Definition of %1125 does not dominate use: exp %1125, %1632, v1: undef ... mrt0
```

**Fix (root cause, `tools/stage3_air_nir_poc/air_nir_frontend.c`).** In `inline_expand_call()`, a helper
`unreachable` is now rewritten to `br label %cont` and recorded as a return with an `undef` phi source when the
callee returns a value (or a void return otherwise), exactly like a helper `ret`. The fail-closed MRT1+discard gate
in `air_nir_compile_text()` is removed; the shape now lowers to valid GFX11 Wave32 PS ISA.

**Verification.** The new MIT fixture `tests/fixtures/stage3_air/phase16_gfx_ps_mrt1_discard.ll` reproduces the
helper-`unreachable` shape:

```
G2 tests/fixtures/stage3_air/phase16_gfx_ps_mrt1_discard.ll PASS insn=33 vgprs=16 sgprs=108 lds=0 ...
G2 ... ps_in_ena=00000002 ps_in_addr=00000002 ... col_fmt=00000040 cb_mask=000000F0 ... discard=1
```

The graphics corpus window (first 1000 `.ll`, 113 graphics modules) went from **91/113** to **92/113** after the
fix, with **0 crashes**. The remaining non-passes are tessellation (18, still fail-closed by `air.patch`), two
visible-function modules (now classified, see §3) and a large uber-fragment module that is timing-bound rather than
incorrect (see §2).

---

## 2. Quadratic-pass removal for large uber-fragment / texture bucket

Two structural hot spots were removed without raising any safety limit:

1. **`block_emit_order()` (`air_nir_frontend.c`)** built an `n × words` dependency bitmap and scanned it once per
   emitted block plus an O(n) decrement scan per pick. On the largest modules that is ~14,010 blocks / ~70,621 SSA
   values → a ~24 MiB bitmap and ~196M inner steps. It is now a CSR reverse adjacency (indegree + reverse-edge
   worklist) with a ready bitset (`__builtin_ctz`), preserving the exact same lowest-textual-index-first Kahn
   order.
2. **`air_nir_scan.c`** compiled every module twice (`air_nir_validate()` already runs the full lowering chain and
   sets `sh->lowered`). `scan_one_inner()` now reuses that validated shader for `air_nir_to_isa()`, halving
   parse+lower work per module. The G1/G2 classification buckets are unchanged.

**Measured effect (host under 5 concurrent workers, `nice -n 15`).** Parse time on large modules improved (e.g.
`0afd35e2` 1.28 MB: ~490 ms → ~339 ms parse). The 2 s texture window remains host-load sensitive; on a loaded host
the bucket stays around **711–712/744** with ~13 `TIMEOUT:2s`, matching the Phase 14 baseline (no regression). The
survivors are dominated by the huge inlined body itself (~103k lines, ~70k SSA) across the lowering pipeline plus
ACO, not by the removed quadratic pass. No timeout or size limit was raised; further body-shape work is a Phase 17
candidate, not a correctness dependency.

---

## 3. Visible-function tables / references: deterministic fail-closed classification

`air.get_function_pointer_visible_function_table`, `!air.visible_function_table`,
`air.visible_function_reference` and `@custom_fn.MTL_VISIBLE_FN_REF` require indirect-call support this pipeline
does not lower. They are now classified deterministically and refused **before parsing**, so they never reach
NIR/ACO and cannot regress crash-freedom:

* `air_nir_frontend.c` returns `AIR_NIR_ERR_UNSUPPORTED` with
  `"AIR visible-function table dispatch is not supported..."` /
  `"AIR visible-function reference (MTL_VISIBLE_FN_REF) is not supported..."`.
* `air_nir_scan.c` maps those phrases to `UNSUPPORTED:VISFN:table` / `UNSUPPORTED:VISFN:ref`, allows longer
  `air.<lowercase>` construct tokens (`n > 80`), and prints `metadata_visfn tables=… references=…`.
* `nvmtl_air_nir_loader.c` adds the same tokens to `air_ll_mentions_unsupported_runtime_feature()`, so real
  runtime requests fail closed pre-dlopen.

Fixture: `tests/fixtures/stage3_air/phase16_visible_fn_ref.ll` (MIT). Verified fail-closed with a clean message;
no crash.

---

## 4. Atomic disk ISA cache warm-start

### Location and build

* New glue module: `src/nmplugin/nvmtl_air_nir_isa_cache.{h,c}`.
* Reuses `src/nmplugin/nvmtl_native_isa_cache.{h,c}` (self-contained SHA-256, CRC-32, atomic `tmp`+`rename` writer,
  LRU quota, corruption quarantine, prewarm index). Public SHA-256/CRC helpers were added to the native cache.
* Wired inside `src/nmplugin/nvmtl_air_nir_loader.c` around **both** compute (`nvmtl_air_nir_compile*()`, ABI v1)
  and graphics (`nvmtl_air_nir_compile_graphics*()`, ABI v2 VS/PS), so G1/G2 runtime call sites need no changes.
* `src/nmplugin/build.sh` compiles `nvmtl_air_nir_isa_cache.c` as its own TU beside `nvmtl_native_isa_cache.c`.

### Key identity (collision-resistant, full compilation identity)

The native key preimage `"NMIS-KEY-V1"` is unchanged. The glue derives:

| field | meaning |
| --- | --- |
| `air_nir_abi_version` | compute ABI v1 (1) or graphics ABI v2 (2) |
| `stage` | CS (1), VS (2), PS (3) |
| `gfx_ip` | `0x00110001` (RDNA 3 GFX1103) |
| `wave_size` | 32 (Wave32 interlock) |
| `flags` | caller request flags [7:0] · Phase 15/16 ext flags [11:8] · allow-textures [12] |
| `input_ir_sha256` | **SHA-256 of the AIR bitcode text bytes** |
| `SHA-256(entry_name)` | entry function from `!air.kernel` / `!air.vertex` / `!air.fragment` |
| `spec_constants_sha256` | SHA-256 of canonical specialization: **compute workgroup `tg[3]`** + effective homogeneous FC table (sorted by index, value bytes only) or the effective FC spec string/`NULLARC_AIR_FC_SPEC` |
| `compiler_build_fingerprint` | SHA-256 of the loaded dylib fingerprint (path + size + mtime + compiler tag + ABI/payload versions) |

The reflection blob in the native resource table carries every metadata field (`RSRC1..4`, LDS/scratch, SGPR/VGPR
counts, argument slots, binding maps, texture slots, SPI/PS/VS register words, `layout_valid`, `tg`) with magic
`"NAIR"`, version 1, kind 1=compute / 2=graphics. On read everything is re-validated (magic/version/kind, exact
length, count bounds, `s_endpgm`, Wave32) and then the **same compute/graphics ABI sanity gate** the compile path
uses is re-run. Any mismatch is a fail-closed rejection, never a returned binary.

### Safety properties

* **Atomic**: never a partial read; native cache writes `tmp` then `rename()`.
* **Bounded**: default 64 MiB / 4096 entries (native LRU eviction); `NVMTL_AIR_NIR_CACHE_MAX_BYTES` /
  `_MAX_ENTRIES` override for tests.
* **Corruption/staleness**: truncated, CRC-corrupt, ABI/fingerprint-stale entries are rejected and unlinked by the
  native cache, then the loader recompiles and overwrites the same key atomically. `cache_corrupt_rejects` counts
  them. Zero crashes on concurrent processes (each process writes temp files and atomically renames; readers only
  see complete entries).
* **Kill-switch**: `NVMTL_AIR_NIR_CACHE=0` disables lookups and stores entirely (no directory, no files, no
  counters). Default when unset is enabled.
* **Cache never fails a compile**: open/read/write errors degrade silently to the normal dylib compile path.
* **Directory**: `NVMTL_AIR_NIR_CACHE_DIR` override (tests); otherwise `$HOME/Library/Caches/nullarc/air-nir-isa-v1`.
* **Warm start still verifies the dylib**: the loader dlopens/ABI-checks the dylib before a cache lookup, so
  `dlopen_ok`/`hits` semantics are unchanged and a missing/wrong-ABI dylib still fails closed; only the LLVM/NIR/ACO
  compile is skipped on a hit.

### Telemetry

`nvmtl_air_nir_telemetry` gains `cache_hits`, `cache_misses`, `cache_stores`, `cache_corrupt_rejects` (shared by
compute and graphics). A cache hit increments `hits`/`graphics_hits` as well as `cache_hits`; it is a successful
AIR→NIR→ACO result served from disk.

---

## 5. dylib ABI unchanged

`libnullarc_air_nir.dylib` still exports exactly **6 exported symbols** and depends on exactly **3** system
libraries:

```
_nullarc_air_nir_abi_version
_nullarc_air_nir_compile
_nullarc_air_nir_result_free
_nullarc_air_nir_graphics_abi_version
_nullarc_air_nir_compile_graphics
_nullarc_air_nir_free_graphics_result
```

```
/usr/lib/libc++.1.dylib
/usr/lib/libSystem.B.dylib
/usr/lib/libz.1.dylib
```

`MAX_LABELS 8192` and Release/Debug parity are preserved. `air.patch` tessellation, ray tracing and mesh shaders
remain strictly fail-closed (`nvmtl_air_nir_loader.c`, `air.patch` / `!air.mesh` / `!air.object` guards).

---

## 6. Tests and evidence (all strictly offline)

* `tests/test_air_nir_isa_cache.c` — ASan/UBSan: key identity (AIR bytes, entry, stage/ABI, Wave32, option flags,
  FC values/order, workgroup size, dylib fingerprint), compute/VS/PS cold-miss→store→warm-hit **byte-for-byte** ISA
  + metadata parity, corrupt/truncated/stale-ABI rejection + recompile + warm hit, `NVMTL_AIR_NIR_CACHE=0`, 8-thread
  concurrent hit/store safety, and quota bounds. 136 checks, 0 failures.
* `tests/test_air_nir_loader.c` — extended telemetry (cache counters); existing 780-check ASan/UBSan suite passes
  unchanged, including `no dlopen on default path` and every fail-closed refusal.
* `tests/test_stage3_phase16_graphics_cache.py` — always-on source/contract/dry-run/privacy/kKextBuild checks +
  the two C suites; with `MESA_DIR`/`MESA_BUILD` set it also builds the dylib, asserts the exact 6 exports / 3
  deps, compiles the MRT1+discard fixture, classifies the visible-fn fixture, and exercises loader cold/warm parity
  (compute + graphics), FC-distinct keys, corruption recovery, kill-switch, concurrent processes and Release/Debug
  parity.
* `make check-stage3-air-nir-phase16` (no Mesa) and `make test-stage3-phase16`; `stage3-air-nir-phase16-dry-run`
  skips cleanly when Mesa is unset. Both a `stage3-air-nir-phase16` and `stage3-air-nir-isa-cache` suite are wired
  into `tools/nullarc_offline_ci.py`.

Measured coverage summary: graphics window **91/113 → 92/113 (0 crashes)**; texture `--tex-only` window **711–712 /
744** with the same ~13 extreme uber-fragment `TIMEOUT:2s` as Phase 14 under heavy host load (no regression; the
timeout class is body-size bound and remains a Phase 17 candidate). No limit was raised to buy the result.

---

## 7. Future live cold-vs-warm benchmark (documented only; NOT run here)

When a future Wave 7 live acceptance window is approved by the owner, the same fixture can be timed cold vs warm
with the opt-in compute path. This is the exact command shape to use (requires the authorized live stack; never run
from CI):

```sh
# Cold: empty cache dir, first compile pays LLVM/NIR/ACO.
NVMTL_AIR_NIR_CACHE_DIR=/tmp/phase16_bench_cache \
  NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir \
  NVMTL_AIR_NIR_DYLIB=/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib \
  ./tools/stage3_air_nir_poc/air_nir_phase1 --fixture=tests/fixtures/stage3_air/accum_f32.ll \
  --tg=64,1,1 --repeat=50 --quiet 2>&1 | grep -E 'cache_hits|cache_misses|cache_stores'

# Warm: same cache dir, the second run should report cache_hits>0 and cache_stores=0.
NVMTL_AIR_NIR_CACHE_DIR=/tmp/phase16_bench_cache \
  NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir \
  NVMTL_AIR_NIR_DYLIB=/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib \
  ./tools/stage3_air_nir_poc/air_nir_phase1 --fixture=tests/fixtures/stage3_air/accum_f32.ll \
  --tg=64,1,1 --repeat=50 --quiet 2>&1 | grep -E 'G4|cache_hits|cache_misses'
```

The dylib fingerprint (path + size + mtime) changes whenever the dylib is rebuilt, so a stale cache automatically
misses and re-warms. `NVMTL_AIR_NIR_CACHE=0` forces the cold path for A/B comparison.

---

## 8. Privacy and safety

All new sources, fixtures and docs are repository-safe: no personal home paths, no host cache-directory literal,
no raw Apple AIR/ROM/firmware dumps, no personal UUIDs/serials. The new fixtures are synthetic MIT-licensed IR with
the standard `air64-apple-macosx15.0.0` triple. Offline tests never open a device or touch `/System`, `/Library`,
EFI, NVRAM, SIP or AMFI.
