# Item 318 — production opt-in strict LLVM-free AIR loader + gateway v2 + strict native compile adapter

- **Status:** CPU-only original C production wiring + gateway v2 extension + strict native compile adapter +
  fail-closed Objective-C function/pipeline edges + offline tests/docs. `NVMTL_AIR_STRICT=1` is a new exact-`"1"`,
  default-OFF opt-in. No default behavior change, no standalone device gate change (`NVMTL_RENDER_G2_STANDALONE`
  remains unwired/default OFF), no decoder edits by this PR (`nvmtl_air_decode.{h,c}` are unchanged relative to
  the merged main baseline and only inherit the merged Item 319 decoder additions), no legacy cache change
  (`NVMTL_CACHE_CONTRACT_VERSION` stays `a1`, `NVMTL_CACHE_KIND_AIR_TEXT` stays 3, `.cll`/index records
  untouched by strict mode), no GPU/Metal/IOKit/live-state access, no install/deploy/reboot, no hardware
  claim.
- **Base:** `origin/main` = `3b4a43c` (merge of PR #275 Item 319 on top of PR #274 Item 317); merged into this
  branch to verify the latest main including #275. Branch `AgnoyZ/item318-air-independent` (PR #276); previous
  branches preserved.

## 1. Production library loader path (trace + ordering)

> **Item 323 history:** the strict gateway was extended to ABI version 3 /
> decoder revision 4 (`0x00010004`) with an isolated `air-cache-gateway-v3`
> namespace for the guarded BUFFER_OPS compute subset, and NVSC was extended to
> version 2 with structured compute layout/summary fields consumed by the strict
> compute pipeline/capture path. The Item 318 production loader wiring, strict
> guards and default compatibility path described below are unchanged; details
> live in `docs/item323-air-compute-capture.md`.
>
> **Item 325 history:** the strict compile adapter also validates and
> serializes the guarded constant VS/PS graphics metadata into NVSC v2
> (graphics field region) and feeds the Item 325 strict render
> pipeline/capture and Objective-C render PSO/texture/encoder wiring. The
> Item 318 loader/gateway wiring described below is unchanged; details live
> in `docs/item325-air-render-capture.md`.


`src/nmplugin/NVMTLLibraryLoad.m` keeps the default path byte-for-byte when `NVMTL_AIR_STRICT` is
unset/invalid:

| Edge | Source anchor | Default (gate OFF) | Strict (`NVMTL_AIR_STRICT=1`) |
| --- | --- | --- | --- |
| Extraction / lazy AIR text | `nvmtl_air_to_text()` | legacy `.cll` cache -> LLVM in-memory -> `air-opt` | first statement calls the strict production loader -> gateway auto cold/warm; no legacy cache read/write, no LLVM load, no `air-opt` |
| Bitcode indexing | `nvmtl_index_metallib_uncached()` | requires translator ready | does not dlopen the translator before extraction |
| Index disk cache | `nvmtl_index_metallib_disk()` | reads/writes `idx2-...plist` | bypasses read and write (legacy index cache untouched) |
| Library file key memo | `nvmtl_libkey_for_file()` | `lk1` memo | bypassed in strict mode |
| Compile entry | `nvmtl_compile_library_entry()` | `nvmtl_xlate_ready()` then legacy translator SPIR-V | calls `nvmtl_air_strict_compile_expected()` first: guarded gateway text + existing native `nvmtl_air_nir_compile_ex()` / `nvmtl_air_nir_compile_graphics_ex()` NIR/ACO compiler; returns serialized **NVSC** native result blob; refusal returns nil with no legacy fallback |
| Legacy translator load | `nvmtl_xlate_ready()` | `dlopen(libnvmtl_translate.dylib)` | strict guard at function top returns 0 without `dlopen`/`dlsym` |
| Legacy `air-opt` spawn | `nvmtl_run_air_opt()` | `posix_spawn(air-opt, ...)` | strict guard returns NO without spawn |
| Legacy `libLLVM` reader | `nvmtl_bitcode_reader_ready()` | `dlopen(air-runtime/libLLVM.dylib)` | strict guard returns NO without `dlopen` |
| Visible-link/FC fallback | `nvmtl_needs_visible_link()`, `nvmtl_translate_with_fc_cached()`, `nvmtl_translate_with_fc()`, `nvmtl_translate_link_cached()`, `nvmtl_link_stage()`, `nvmtl_link_dylibs()` | translator vrefs / FC specialization / visible/dylib linking | strict guards return NO/nil with the strict refusal error before any `nvmtl_xlate_ready()`/xlate call; function constants, visible functions, dynamic-library/intersection linkage fail closed |
| Variant/sampler specialization | `nvmtl_translate_variant_uncached()`, `nvmtl_translate_variant()`, `nvmtl_translate_samplers()` | translator sampler/threadgroup/fc/A8 variants | strict guards return nil before any xlate/AIR specialization; no NVSC result is re-fed to SPIR-V specialization |
| Function creation | `newFunctionWithName:`, `newFunctionWithName:constantValues:` (library implementation in `src/nmplugin/NVMTLObjects.m`) | legacy translator / deferred mesh/object/dyld/visible/`__entry_` paths | strict branch compiles only through `nvmtlEntrySpirv:` -> strict compile adapter; refusal or absent compiler returns nil, never defers to a legacy path; any non-empty function-constant values are refused before specialization/translator |
| GL bridge lowering | `NVMTLGL.m` `nvmtl_gl_ready()` | Apple GPUCompiler `libLLVM` + GL plugin `dlopen` | strict guard refuses GL lowering before any indirect libLLVM load |
| Vendor compiler (`NVMTL_VENDOR_COMPILER`) | `NVMTLVendorCompiler.m` `nvmtl_vendor_enabled()` | optional Apple MTLCompiler framework / NVIDIAShared AIR-text compiler | strict guard returns disabled before any `getenv`/`dlopen`, so AIR output is never sent to the optional vendor compiler |
| Decode/text fallback | `nvmtl_air_to_text()` | `.cll`/LLVM/`air-opt` | structured refusal only; no fallback to any of those edges |
| NVSC pipeline bootstrap | `NVMTLDevice.m` compute/render pipeline function/descriptor/options/reflection entries and mesh pipeline entry | SPIR-V -> Vulkan | strict guard runs before GL descriptor rewrite, linker, mesh lowering, archive handling or `nvmtl_vk_init()`; a supported NVSC result and any nil/non-NVSC/absent-compiler function both fail closed, with no legacy SPIR-V/translator execution |

The strict loader production modules are pure C11:
- `src/nmplugin/nvmtl_air_loader_strict.{h,c}` is the single gateway v2 caller from the production
  loader (no `getenv`, `dlopen`, `dlsym`, subprocess, LLVM, Vulkan, IOKit or device dependency);
- `src/nmplugin/nvmtl_air_strict_compile.{h,c}` is the strict production compile adapter. It first
  obtains guarded cold/warm gateway text with expected stage/name, then calls the existing native
  compile interfaces inside `nvmtl_air_nir_strict_selection_push()`/`_pop()`. That explicit strict
  scope lets the native compiler run without requiring the legacy `NVMTL_COMPUTE_BACKEND`/
  `NVMTL_AIR_COMPILER`/`NVMTL_AIR_GRAPHICS_COMPILER` opt-ins while keeping all dylib/ABI/feature/
  excluded-process/binding checks active; when no strict scope is pushed those legacy gates behave
  exactly as before. Missing dylib, ABI mismatch, unsupported input, missing native selection outside
  strict scope, and native compile refusal all fail closed; there is no translator/libLLVM/air-opt
  fallback. `NVMTLLibraryLoad.m` reads `NVMTL_AIR_STRICT` and passes the cache directory.
`NVMTL_AIR_STRICT` is not in `nvmtl_native_optin_apply()` defaults and is stripped by
`tools/nullarc_offline_ci.py`.

## 2. Gateway v2 (Item 317 ABI extended for Item 316 FLOAT_VECTOR)

- **ABI/version:** `NVMTL_AIR_GATEWAY_ABI_VERSION == 2`, decoder revision `3`
  (`NVMTL_AIR_GATEWAY_DECODER_REVISION == 3u`, `NVMTL_AIR_GATEWAY_DECODER_ID_V2 == 0x00010003u`).
  Result gains `entry_name`; existing functions keep signatures; `entry_name`/result text lifetime is
  caller-owned and cleared by `nullarc_air_gateway_free()`. Diagnostics are zeroed/filled on every
  call. Argument, container, oversize, options, stage and expected-identity errors fail closed with
  zeroed result text. `nullarc_air_gateway_bytes_to_text_auto()` discovers stage/entry from the guarded
  decoded module or validates caller-supplied expected stage/name; `nullarc_air_gateway_cache_key_auto()`
  is the pure source-identity key helper.
- **Guarded subset (only proven constant VS/PS + existing compute):**
  - compute: existing Item 312/317 subset through the default `nvmtl_air_decode_semantic()` interface
    (i32/void/opaque-pointer 0..1, void return, scalar uint and uint 4/4 buffer descriptors);
  - vertex (`!air.vertex`): Item 316 constant-position subset through
    `nvmtl_air_decode_semantic_ex(NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR)`: one `<4 x float>` constant
    return (aggregate, `CST_CODE_DATA`, or zeroinitializer), no arguments, single output leaf
    `{!"air.arg_type_name", !"float4", !"air.position"}`, no other metadata;
  - fragment (`!air.fragment`): constant `<4 x float>` return, either no arguments or exactly one
    `ptr addrspace(1)` buffer argument with the demonstrated 16-operand `air.buffer` descriptor
    (`air.location_index` count 1, `air.address_space` 1, `air.arg_type_size` 16,
    `air.arg_type_align_size` 16, `air.arg_type_name` `"float4"`, safe `air.arg_name`), single RT0
    output leaf `{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}`;
  - strict metadata rules reject unreachable metadata, extra keys, nonzero render targets, multiple
    outputs, other vector widths/types, scalar/argument returns, float/vector compute additions, old
    synthetic void-return fragment/vertex shapes, unsafe names/strings and unsupported sizes or
    alignments with structured guard reasons. Decoder/canonical text errors and unknown/malformed
    inputs refuse without fallback.
- **Isolated cache:** namespace `air-cache-gateway-v2/<key>.airgw`, private record kind `0x4758`,
  payload magic `"AGW2"` version `2`, 168-byte identity header, NVC1 checksum + atomic rename writer.
  Keyed key binds ABI/decoder/options/stage/entry/source size/SHA-256; auto key binds ABI/decoder/
  options/source size/SHA-256 while the payload stores/validates stage, entry, text digest and cached
  text structure. Valid warm hits bypass the decoder/text emitter completely (counted). Corrupt,
  truncated, oversized, foreign, stale or format-invalid records are rejected/discarded/regenerated;
  legacy `a1` `.cll`, kind-3 records, index records and Item 317 v1 namespace entries are never read,
  written or removed. Trusted local cache boundary unchanged.
- **Decoder dependency:** gateway calls only the existing original-C decoder interfaces
  (`nvmtl_air_decode_semantic`, `nvmtl_air_decode_semantic_ex`, `nvmtl_air_decode_to_text`) and the
  shared NVC1/cache helpers. No decoder source was edited.

## 3. Build and scoped audits

- `src/nmplugin/build.sh` compiles and links `nvmtl_air_gateway.o`, `nvmtl_air_loader_strict.o` and
  `nvmtl_air_strict_compile.o` into the plugin bundle;
  `tools/item317_air_cache_gateway/build_gateway.sh` exports all 11 gateway ABI symbols including
  auto/key-auto for the standalone dylib.
- Scoped consumer audits were updated narrowly rather than weakened: Item 303 boundary/semantic
  audits allow exact strict-loader/compile paths (no decoder direct call); Item 316 audit allows
  exactly `nvmtl_air_loader_strict.{c,h}`/`nvmtl_air_strict_compile.{c,h}` as the scoped loader/compile
  consumer and the explicit FLOAT_VECTOR interfaces in gateway files, plus negative fixtures for
  direct decoder use, lookalike filenames and unexpected production consumers; Item 317 audit pins
  production wiring/build/order, strict legacy-load guards, NVSC/compile tokens and new gateway v2
  tokens; Item 319 audit allows exactly the merged default+FLOAT_VECTOR decoder interfaces in the
  gateway, the strict loader/compile consumer and `NVMTLLibraryLoad.m` gateway result/status macros
  while still forbidding Item 319 opt-in buffer/instruction interfaces and direct decoder calls;
  Item 302 dependency audit includes strict loader/compile files and GL guard is pinned by the Item 318
  runner. No broad audit exceptions. The library implementation and `NVMTLDevice.m` use the scoped
  `nvmtl_air_native_only()` guard helper defined in `NVMTLLibraryLoad.m` so the lower-case
  `nvmtl_air_strict_` consumer audit remains scoped to the loader/compile files.
- Full-plugin and frontend dependency audits are separate: the source audit (`tools/audit_native_g2_dependencies.py`)
  covers the full production tree/anchors/core; a built Metal plugin bundle is audited as `--artifact bundle=...`
  (optional `ITEM318_PLUGIN_BUNDLE` in the Item 318 runner), and the real native frontend dylib is audited
  independently as `--artifact dylib=...`. The locally built plugin (`src/nmplugin/NVMTLDriver.new`, 2.9 MiB Mach-O
  bundle) has system-framework-only `otool -L` dependencies and no forbidden LLVM/Vulkan/translator imports; its
  legacy default edges remain present (gate OFF) and are guarded off only in strict mode.

## 4. Verification (CPU-only; measured)

```sh
nice -n 15 make -j2 test-item318-air-strict-loader
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 python3 -B tests/test_item318_air_strict_loader.py
```

- Production strict compile adapter hermetic CPU tests (ASan/UBSan): cold/warm/corrupt/missing-cache/
  missing dependency (missing compiler or missing frontend dylib)/missing native selection/
  unsupported inputs call the real production compile entry
  (`nvmtl_air_strict_compile_expected` -> gateway v2 -> existing native NIR/ACO loader). Native
  compiler calls and real `dlopen`/`dlsym` boundaries are instrumented: only the native
  `libnullarc_air_nir.dylib` frontend is ever requested when Mesa is present; never
  `libnvmtl_translate`, `libLLVM`, `air-opt`, Vulkan or other forbidden libraries; missing compiler
  fails closed with no translator/LLVM fallback; warm gateway text has zero decoder/text calls while
  native compile still runs; corrupt gateway records regenerate; unsupported guarded inputs refuse
  before native compile; default native selection gates still return NOT_SELECTED without strict
  scope. Compute scalar + buffer, constant VS/PS (aggregate/zero/data/buffer) all succeed with real
  NIR/ACO ISAs.
- Dependency audit split:
  - minimal strict executable (`strict loader` + `gateway` + `decoder`, no frontend/translator):
    155,808 B, `otool -L` only `/usr/lib/libSystem.B.dylib`, `nm -u` gateway 32 system/decoder
    imports (only its 3 decoder functions), strict loader 6 imports (gateway/system only, no decoder),
    decoder 10 libc imports, zero forbidden imports.
  - strict compile adapter object: 12 imports, only native NIR/ACO + strict text boundaries, no
    `dlopen`/`dlsym`/LLVM/translator/decoder direct.
  - native compiler loader (plugin/frontend boundary): 55 imports including `dlopen`/`dlsym` for its
    native frontend, no LLVM/translator/air-opt/Vulkan import; full CPU harness deps only ASan
    runtime + libSystem; real frontend dylib deps only `/usr/lib/libc++.1.dylib`,
    `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib` (no LLVM/Vulkan/IOKit/Metal/translator).
  - plugin source dependency audit (`tools/audit_native_g2_dependencies.py`) remains clean: 29
    standalone-core files including gateway/strict loader/strict compile; known default translator/
    LLVM/air-opt anchors remain documented as default-path-only edges guarded in strict mode.
- `test_item318_air_strict_loader.py` without Mesa: **PASS** (831 checks); with external Mesa release:
  **PASS** (1409 checks); with external Mesa debug: **PASS** (1409 checks). The runner audits the
  Objective-C strict guards/ordering in `NVMTLLibraryLoad.m`, the library implementation and
  `NVMTLDevice.m`/`NVMTLGL.m`, the minimal strict production binary link/dependency, strict compile and
  native-loader objects, and (when `ITEM318_PLUGIN_BUNDLE` is set) the full built plugin bundle plus the
  frontend dylib via the shared artifact audit. Real Mesa release/debug CPU NIR/ACO evidence lines were
  byte-identical across builds:
  - `item318_cs` compute: ISA 4 B / 1 inst, FNV `2efe83a084a6a30a`, rsrc1 `0x202C0001`, rsrc2
    `0x00000002`, 1 scalar/0 buffers, direct ABI; `item318_cb` compute buffer: 1 buffer uint 4/4,
    user SGPRs 2, slot 0 offset 0 size 2.
  - `item318_vs` vertex: ISA 80 B / 20 inst, FNV `695ce8e6c638006b`, rsrc1 `0x082C0001`, rsrc3
    `0x003FFFFF`, rsrc4 `0x01800001`, `pos_fmt=0x4`, 1 output/0 user SGPRs.
  - `item318_ps` constant fragment: ISA 28 B / 7 inst, FNV `20614ef9033d74dc`, col_fmt `0x4`, cb_mask
    `0xF`; `item318_psz` zeroinitializer: 16 B / 4 inst, FNV `cd2bb3ed550106b9`; `item318_psd`
    `CST_CODE_DATA`: same 28 B FNV `20614ef9033d74dc`; `item318_psb` buffer binding: 28 B FNV
    `0705af182fa20a24`, user SGPRs 2, slot 0 buffer offset 0 size 2.
- Focused regressions: Item 302 **PASS**; Item 303 **PASS** (bitstream 106 checks, semantic 177
  checks, both scoped audits clean); Item 312 **PASS** 331 checks with Mesa release/debug; Item 316
  **PASS** 667 checks each with Mesa release/debug (identical evidence); Item 317 **PASS** 984 checks
  without Mesa and 1205 checks each with Mesa release/debug (see below); Item 318 **PASS** 831
  without Mesa and 1409 each with release/debug (identical evidence); Item 319 **PASS** 301 hermetic
  checks and 518 checks each with Mesa release/debug (identical evidence; decoder buffer subset
  merged from main #275, audited via the narrow Item 318 consumer allowlist).
- **Item 317 check-count explanation and restoration:** Item 317's standalone suite had 895 checks
  (no Mesa) / 1157 checks (Mesa) before Item 318. Item 318 narrowed the gateway to the proven Item
  316 `FLOAT_VECTOR` constant VS/PS shapes and stopped admitting the old synthetic void-return
  fragment/vertex gateway shapes, so those old synthetic-shape check assertions were removed; that
  briefly lowered the raw count. Coverage was restored and expanded with production auto-mode
  cold/warm/expected-mismatch/corruption/legacy-isolation/guard-negative cases (including
  `nullarc_air_gateway_bytes_to_text_auto` / `cache_key_auto`), raising the suite to **984** checks
  without Mesa and **1205** checks with Mesa release/debug (both ahead of the pre-Item-318 895/1157
  counts). Standalone dylib link/import/dependency audit stays clean.
- Plugin build and separate artifact audits: `sh src/nmplugin/build.sh "$HOME/gpu/Vulkan-Headers/include"`
  (local build output `src/nmplugin/NVMTLDriver.new`, ignored) completed successfully; `otool -L` lists
  only system frameworks/libraries and `audit_native_g2_dependencies.py --artifact
  bundle=src/nmplugin/NVMTLDriver.new` is **PASS**; the separately built frontend
  `libnullarc_air_nir.dylib` artifact audit is **PASS** (deps only libc++/libSystem/libz). Privacy
  audits full tracked repo and diff vs `origin/main` are run on the final tree; fresh unfiltered
  offline CI JSON (`--jobs 1`, no Mesa, all suites) is recorded after final changes in
  `build/item318-pr276-evidence/full-offline-ci.json`.

## 5. Exact limitations / not claimed

- **AIR provenance:** all fixtures are original hand-authored LLVM bitcode built by the test-local
  writer; **no Apple-generated AIR binary is committed or decoded**, and the Apple Metal compiler /
  `xcrun metal` is unavailable on this host (no installation attempted). Item 316/318/319 fixtures
  are not genuine Apple Metal compiler output. `newLibraryWithSource:`/Apple compiler bridges remain
  outside this AIR-loading change and are not claimed tested under strict mode.
- **Subset:** only the narrow guarded compute + constant VS/PS shapes above are admitted; real Apple
  AIR bodies (loads/stores/GEP/calls/control flow, varying loads, arithmetic, textures/samplers,
  function constants, dynamic libraries, simdgroup unroll, multi-block/multi-function, i24/other
  widths, nonzero MRTs) remain unsupported and fail closed. Old Item 317 synthetic void-return
  fragment/vertex gateway shapes are no longer admitted. Item 319's opt-in compute buffer read/add/
  write decoder subset is merged from main but is not added to the strict gateway subset here.
- **Dynamic-load boundary (separated):** the strict decode/text path (`nvmtl_air_loader_strict.c` ->
  gateway v2 -> decoder) contains no LLVM imports, no `dlopen`/`dlsym`, no `posix_spawn`/`air-opt`
  and no environment access, including indirect dependencies of the minimal strict binary. The
  strict compile adapter additionally reaches the existing native AIR->NIR->ACO compiler loader,
  which deliberately `dlopen`s `libnullarc_air_nir.dylib` (the native frontend; audited deps only
  libc++/libSystem/libz) and nothing else; no translator/LLVM/air-opt load executes in strict mode.
  The plugin binary still contains the default gate-OFF translator/`air-opt`/GL paths (system-only
  direct deps, audited separately), and the GL lowering guard refuses its indirect libLLVM load in
  strict mode. All strict function-creation and pipeline entry points now fail closed before GL
  rewrite, linker, mesh lowering or Vulkan/RADV bootstrap on refusal, corrupt cache, unsupported
  input or absent compiler; this also covers non-NVSC/nil functions in strict mode.
- **ObjC harness boundary:** the plugin umbrella (`NVMTLDevice.m` umbrella includes) is
  syntax-checked with `make -j1 check-nmplugin-compile` and built as `NVMTLDriver.new`; every strict
  guard and ordering edge is source-audited by `tests/test_item318_air_strict_loader.py`, including
  the Objective-C `newFunctionWithName:`/`constantValues:`, legacy specialization/linking and
  compute/render/mesh pipeline entries. It is not executed in the hermetic CPU harness because it
  requires macOS Objective-C/Metal/IOKit/XPC runtime state. The production C compile adapter
  (`nvmtl_air_strict_compile.c`) and native compiler loader it calls are executed under ASan/UBSan
  and instrumented at the real call/`dlopen` boundaries.
- **Exact remaining blocker — Metal pipeline-state bootstrap:** the strict compile entry succeeds
  through real native NIR/ACO and returns an NVSC native result, and the Objective-C production
  loader/function path creates the function from it without translator/LLVM. However the existing
  `NVMTLDevice` compute/render pipeline-state and encoder bootstrap consumes SPIR-V/Vulkan state and
  is not yet wired to drive the native NIR/ACO result end-to-end without Vulkan/RADV; strict paths in
  every function/descriptor/options/reflection compute/render entry (before GL rewrite, linking or
  `nvmtl_vk_init()`) and in the mesh entry explicitly fail closed on NVSC results and on any
  non-NVSC/nil function instead of passing them to the legacy SPIR-V/translator path. Wiring full
  native pipeline-state/encoder execution for the supported subset remains the blocker; no hardware
  execution is claimed.
- No GPU, Metal device, IOKit, RADV/Vulkan live path, hardware acceptance or default-off gate change
  is claimed.
