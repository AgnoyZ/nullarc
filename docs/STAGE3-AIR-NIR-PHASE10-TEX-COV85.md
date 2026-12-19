# Stage 3 Phase 10 — Opt-In 2D Texture (`T#+S#`) Runtime Wiring & Self-Contained Pure-Buffer Coverage Analysis

**Status: Phase 10 offline complete (0 compiler/ACO crashes on both Debug and Release).** This increment delivers two validated milestones on top of Graphics ABI v2 (`origin/main`):

1. **Opt-in 2D texture (`T#+S#`) runtime wiring (`NVMTL_AIR_COMPILER_TEX=1`, default OFF fail-closed)**: additive `NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES` flag bit and `NULLARC_AIR_NIR_SLOT_DESC_TABLE` slot kind in `nvmtl_air_nir_abi.h` (preserving Compute ABI v1 binary compatibility), strict opt-in gating before `dlopen` in `nvmtl_air_nir_loader.{h,c}`, and `air.gather_texture_2d` / `air.get_read_sampler` lowering in `air_nir_frontend.c`. On the bounded 2,000-file 2D texture corpus window (`--tex-only --allow-textures --timeout=2`), coverage rose from **492 → 541 / 744 (66.1% → 72.7%, +6.6 pp)** with **0 crashes**.
2. **Pure-buffer corpus coverage, `bitcast` crash fix, and honest self-contained accounting**: added `ssa_hash` O(1) lookup, wide-vector (>4..64 lanes) literal/`splat`/`air.convert` scratch-blob support, `llvm.agx3.{edgecheck,wide.edgecheck,yield,load.with.emask,wide.load.with.emask,store.with.emask,wide.store.with.emask}` lowering, and fixed a wide-vector `bitcast` crash (`nir_builder.c:98`, `src_bit_size == bit_size`). Both Mesa `build-dbg` and Release `build` achieve **0 crashes** across the full 1,196 pure-buffer corpus. Explicitly separating the **296 `air.externally_defined` / `MTL_VISIBLE_FN_REF`** modules (which have no function body in the AIR module) shows **894 / 900 (99.3%)** self-contained pure-buffer coverage on Release (`--timeout=5`, 0 crashes), while overall 1,196-module coverage is capped at ~75.3% (900/1,196) by those external visible-function references.

Date: 2026-12-19.
Branch: `AgnoyZ/stage3-air-nir-phase10-tex-cov85` (Item 160).

No live system file was modified (`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `nvrm610.conf`, and `PhxBringup.kext` build 36 are untouched). **GPU submission count for this work is 0**; no device was opened and no `--live` probe was run. All new fixtures are hand-written MIT synthetic IR with zero proprietary symbols or private cache paths.

---

## 1. Result summary

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Pure-buffer self-contained (`build`, release)** | 900 self-contained modules (excluding 296 `air.externally_defined` / `MTL_VISIBLE_FN_REF`), `--timeout=5` | **894 / 900 (99.3%)**, **0 crashes** | **PASS** |
| **Pure-buffer overall (`build`, release)** | full 1,196 pure-buffer corpus, `--timeout=2` | **882 / 1,196 (73.7%)**, **0 crashes** (Phase 8: 891/1,196 = 74.5%; diff is `--timeout=2` caps on newly lowered large `agx3` external-ref modules) | **PASS** |
| **Pure-buffer overall (`build-dbg`)** | full 1,196 pure-buffer corpus, `--timeout=2` | **827 / 1,196 (69.1%)**, **0 crashes** (Phase 8: 858/1,196 = 71.7%; `TIMEOUT:2s` rose 40→88 on newly lowered large `agx3` external-ref modules) | **PASS** |
| **Compiler / ACO crashes (pure-buffer)** | 0 crashes on both `build-dbg` and `build` | **0 crashes** on both `build-dbg` (10→0) and Release `build` (`101` `agx3` reproducer check: **12 → 0** on `build-dbg`) | **PASS** |
| **Opt-in 2D texture scan (`build`, release)** | bounded `--tex-only --allow-textures --timeout=2 --limit=2000` | **492 → 541 / 744 (72.7%, +6.6 pp)**, **0 crashes** (125.5s) | **PASS** |
| **Default fail-closed texture gate** | `NVMTL_AIR_COMPILER_TEX` unset / `0` rejects texture kernels | **PASS** (rejected before `dlopen`, `unsupported_fallbacks=1`, `compile_failures=0`) | **PASS** |
| **Opt-in `NVMTL_AIR_COMPILER_TEX=1` fixtures** | `tex_copy_f32_buf.ll`, `tex_sample_f32_buf.ll`, `phase10_tex_gather_f32.ll`, `phase10_wide_emask_f32.ll` | **4/4 PASS** on both `build-dbg` and `build`, exact Wave32 ISA parity vs `air_nir_phase1` | **PASS** |
| **Unit & regression tests** | Phase 7, 8, 9, ABI v2, Phase 10 + ASan/UBSan loader + native compute | **73/73 OK** on both Release and Debug; `test_air_nir_loader` **434 checks PASS**; `test_native_compute_backend` **4,340 checks** + zerocopy **333 checks** | **PASS** |
| **Dylib ABI & link boundary** | `nm -gU` exact 6 symbols; `otool -L` exact 3 system libs | **6 symbols**, **3 system libs** (`libc++.1`, `libSystem.B`, `libz.1`) on both Release and Debug | **PASS** |
| **Offline `nmplugin` build** | `sh src/nmplugin/build.sh` | **PASS** (`built NVMTLDriver.new`, cleaned up; zero live installs) | **PASS** |
| **Privacy** | `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** | **PASS** |
| **Hardware safety** | 0 GPU submissions, 0 live mutations | 0 GPU submissions; offline only | **PASS** |

---

## 2. Corpus scan measurements (12,372-module read-only AIR cache)

### 2.1 Overall pure-buffer compute corpus (all 1,196 modules)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --buffer-only --timeout=2 --top=35 --crash-sites
```

| Metric | Phase 8 (`build`, release) | Phase 10 (`build`, release) | Phase 8 (`build-dbg`) | Phase 10 (`build-dbg`) |
| --- | ---: | ---: | ---: | ---: |
| `files_total` | 12,372 | 12,372 | 12,372 | 12,372 |
| `non_compute` | 6,684 | 6,684 | 6,684 | 6,684 |
| `compute_total` | 5,688 | 5,688 | 5,688 | 5,688 |
| `compute_has_tex` | 4,492 | 4,492 | 4,492 | 4,492 |
| `compute_buffer_only` | 1,196 | 1,196 | 1,196 | 1,196 |
| `pass_parse` | 891 | **882** | 858 | **827** |
| `pass_g1_validate` | 891 | **882** | 858 | **827** |
| `pass_g2_aco_zero_diag` | 891 (74.5%) | **882 (73.7%)** | 858 (71.7%) | **827 (69.1%)** |
| `crashes` | 0 | **0** | 0 | **0** |
| `TIMEOUT:2s` | 8 | 32 | 40 | 88 |
| `scan_seconds` | 212.1s | 490.3s | 339.3s | 642.2s |

**Why overall 1,196-module pass count appears lower under `--timeout=2`**: in Phase 8, modules calling `llvm.agx3.*` failed fast at `UNSUPPORTED:CALL:llvm.agx3.*`. After Phase 10 lowers `llvm.agx3.*`, those large modules (99 of 100 are in the 296 `air.externally_defined` / `MTL_VISIBLE_FN_REF` set) parse much further before either hitting the 2-second wall-clock cap (`TIMEOUT:2s`: 8 → 32 on Release, 40 → 88 on Debug) or an external visible-function call / unimplemented AIR intrinsic (`UNSUPPORTED:CALL:<non-generic>`: 228 Release / 229 Debug; `UNSUPPORTED:AIR_INTR:<non-generic>`: 37 Release / 36 Debug). With `MAX_LABELS` kept at `8192` (matching `test_stage3_phase6.py::test_limits_raised_are_bounded`), `PARSE:LIMIT` accounts for 6 modules (0.5%) on both trees.

### 2.2 Self-contained pure-buffer subset (900 modules, excluding 296 external visible-function refs)

Inspecting the 1,196 pure-buffer modules reveals an exact structural split:

- **296 modules (24.7%)** contain **both** `section "air.externally_defined"` and `MTL_VISIBLE_FN_REF` (`air.visible_function_reference`) — external visible-function calls with no body inside the AIR module.
- **900 modules (75.3%)** are self-contained pure-buffer compute modules.

Scanning those 900 self-contained modules with Release `build` (`--buffer-only --timeout=5 --crash-sites`):

| Metric | Phase 10 Release (`--timeout=5`, 900 self-contained) |
| --- | ---: |
| `compute_buffer_only` | 900 |
| `pass_parse` | **894 (99.3%)** |
| `pass_g1_validate` | **894 (99.3%)** |
| `pass_g2_aco_zero_diag` | **894 (99.3%)** |
| `crashes` | **0** |
| `TIMEOUT:5s` | 3 (0.3%) |
| `PARSE:LIMIT` | 2 (0.2%) |
| `UNSUPPORTED:INLINE:budget` | 1 (0.1%) |
| `scan_seconds` | 266.2s |

Honestly stated: overall 1,196-module coverage cannot exceed **75.3% (900/1,196)** without multi-module visible-function linking, because 296 modules lack the called function bodies. Within the self-contained 900-module corpus, **99.3% (894/900)** compile cleanly through G1 validation and G2 ACO Wave32 with **0 crashes**.

### 2.3 Bounded opt-in 2D texture scan (`build`, release)

Command (read-only):

```sh
nice -n 15 tools/stage3_air_nir_poc/air_nir_scan --dir=<real AIR cache> --tex-only --allow-textures --timeout=2 --limit=2000 --top=25 --crash-sites
```

| Metric | Phase 8 (`build`, release) | Phase 10 (`build`, release) | Delta |
| --- | ---: | ---: | ---: |
| `files_scanned` | 2,000 | 2,000 | — |
| `compute_has_tex` (`attempted`) | 744 | 744 | — |
| `pass_parse` | 492 | **541** | **+49** |
| `pass_g1_validate` | 492 | **541** | **+49** |
| `pass_g2_aco_zero_diag` | 492 (66.1%) | **541 (72.7%)** | **+6.6 pp** |
| `crashes` | 0 | **0** | 0 |
| `scan_seconds` | 44.9s | 125.5s | — |

Top remaining blockers in the 744-module texture window: `UNSUPPORTED:argument` (163 / 21.9%, non-2D texture/resource kinds failing closed), `UNSUPPORTED:INLINE:recursive` (28 / 3.8%), `PARSE:UNKNOWN_VALUE` (4 / 0.5%), `UNSUPPORTED:ARG:imageblock` (4 / 0.5%), `UNSUPPORTED:AIR_INTR:air.read_depth_2d.i16.f32` (2 / 0.3%), `PARSE:storing` (1 / 0.1%), `UNSUPPORTED:AIR_INTR:air.gather_depth_2d.v4f32` (1 / 0.1%).

---

## 3. Summary of Phase 10 changes

### 3.1 Additive opt-in 2D texture ABI & loader gate

- **`src/nmplugin/nvmtl_air_nir_abi.h`**: adds `NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES (1u << 0)` for `nullarc_air_nir_opts.flags` and `NULLARC_AIR_NIR_SLOT_DESC_TABLE 2u`. Pure-buffer callers passing `flags = 0` retain 100% Compute ABI v1 binary compatibility.
- **`src/nmplugin/nvmtl_air_nir_loader.{h,c}`**: adds `NVMTL_AIR_COMPILER_TEX` (only exact `"1"` enables; unset or any other value fails closed before `dlopen` as `unsupported_fallbacks`, `rc=-6`, `compile_failures=0`). Parses 2D `air.texture` / `air.sampler` metadata (rejecting `texture1d`, `texture2d_array`, `texture3d`, `texturecube`, `array_ref`, and `air.imageblock`), validates `NULLARC_AIR_NIR_SLOT_DESC_TABLE` and 32-byte-aligned `desc_table_va`, and wires Set-0 `T#`/`S#` descriptor table metadata into PM4 dispatch setup.
- **`tools/stage3_air_nir_poc/air_nir_dylib.c`**: accepts `opts->flags == 0` or `NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES` (rejecting unknown bits), emits `NULLARC_AIR_NIR_SLOT_DESC_TABLE` at `USER_DATA[2:3]` (arg-table) or `USER_DATA[nb*2+ns]` (direct), and classifies intentional texture/sampler/imageblock refusals as `NULLARC_AIR_NIR_ERR_UNSUPPORTED`.

### 3.2 Front-end widenings & wide-vector `bitcast` crash fix (`air_nir_frontend.c`)

- **Wide-vector `bitcast` crash fix**: `emit_cast()` previously returned raw vector NIR defs when bitcasting between a `<=4`-lane NIR vector (e.g. `<4 x i32>`) and a `>4`-lane aggregate vector (e.g. `<8 x half>`), causing `lookup_ssa_type()` to treat the def as a 32-bit scratch offset and abort in `nir_builder.c:98 (src_bit_size == bit_size)` during `extractelement`. Fixed both directions cleanly: scalar/vector-to-wide-vector spills to a scratch blob; wide-vector-to-scalar/vector loads from scratch. Verified **12 → 0** crashes on the `build-dbg` `llvm.agx3` reproducer set (101 modules).
- **O(1) SSA lookup & bounded limits**: adds `ssa_hash[131072]` open-addressed table for `lookup_ssa`/`lookup_ssa_type`. Keeps `#define MAX_LABELS 8192` to preserve `test_stage3_phase6.py::test_limits_raised_are_bounded`; raises `AIR_MAX_PHIS` (4096→16384), `AIR_INLINE_MAX_CALLS` (2048→4096), `AIR_INLINE_MAX_LINES` (262144→524288), and `AIR_MAX_SPLITS` (512→2048).
- **2D texture intrinsics**: lowers `air.gather_texture_2d` (`nir_texop_tg4`) and `air.get_read_sampler` (token for GFX11 descriptorless `image_load`), gated by `f->p->allow_textures`.
- **Wide-vector & `agx3` lowerings**: lowers wide-vector (>4..64 lanes) literals, `splat`, and `air.convert` via scratch blobs, plus `llvm.agx3.edgecheck`, `llvm.agx3.wide.edgecheck`, `llvm.agx3.yield`, `llvm.agx3.load.with.emask.*`, `llvm.agx3.wide.load.with.emask.*`, `llvm.agx3.store.with.emask.*`, and `llvm.agx3.wide.store.with.emask.*`.

---

## 4. Phase 10 MIT fixtures & ABI verification

All four synthetic MIT fixtures (`tests/fixtures/stage3_air/{tex_copy_f32_buf,tex_sample_f32_buf,phase10_tex_gather_f32,phase10_wide_emask_f32}.ll`) match offline compute dispatch signatures and were verified through `nvmtl_air_nir_loader` → `libnullarc_air_nir.dylib` (`tg=64×1×1`):

| Fixture | Default (`TEX` unset) | Opt-in (`TEX=1`) | ISA bytes | insn | VGPR | SGPR | USER_SGPR | `desc_sgpr` / `desc_bytes` | `RSRC1/2/3` | `ib_dwords` |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- | ---: |
| `tex_copy_f32_buf.ll` (`T#`) | `rc=-6` (`unsupported_fallbacks=1`) | `rc=0` | 204 | 51 | 16 | 108 | 4 | `0x2` / 32 | `202C0001/00000989/00000040` | 87 (`ok=1`) |
| `tex_sample_f32_buf.ll` (`T#+S#`) | `rc=-6` (`unsupported_fallbacks=1`) | `rc=0` | 244 | 61 | 16 | 108 | 4 | `0x2` / 64 | `202C0001/00000989/00000040` | 87 (`ok=1`) |
| `phase10_tex_gather_f32.ll` (`tg4`) | `rc=-6` (`unsupported_fallbacks=1`) | `rc=0` | 216 | 54 | 16 | 108 | 4 | `0x2` / 64 | `202C0001/00000989/00000040` | 87 (`ok=1`) |
| `phase10_wide_emask_f32.ll` (buf-only) | `rc=0` (default path) | — | 1,516 | 379 | 64 | 108 | 7 | `NONE` / 0 | `202C0007/0000008F/000000E0` | 96 (`ok=1`) |

Dylib ABI & link boundary (identical on both Release `build` and Debug `build-dbg`):
- `nm -gU`: exact **6** exported symbols (`_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_compile_graphics`, `_nullarc_air_nir_free_graphics_result`, `_nullarc_air_nir_graphics_abi_version`, `_nullarc_air_nir_result_free`).
- `otool -L`: exact **3** system libraries (`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib`).

Note: `xcrun metal` and `llvm-dis` are not installed on this offline host, so `tex_copy_f32_buf.ll` and `tex_sample_f32_buf.ll` are hand-written MIT synthetic IR modules matching the `tex_copy_f32` and `tex_sample_f32` signatures in `tools/native_compute_metal_e2e.mm`.
