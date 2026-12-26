# Item 318 — production opt-in strict LLVM-free AIR loader + gateway v2 + strict native compile adapter

- **Status:** CPU-only original C production wiring + gateway v2 extension + strict native compile adapter +
  offline tests/docs. `NVMTL_AIR_STRICT=1` is a new exact-`"1"`, default-OFF opt-in. No default behavior
  change, no standalone device gate change (`NVMTL_RENDER_G2_STANDALONE` remains unwired/default OFF), no
  decoder edits (`nvmtl_air_decode.{h,c}` unchanged), no legacy cache change
  (`NVMTL_CACHE_CONTRACT_VERSION` stays `a1`, `NVMTL_CACHE_KIND_AIR_TEXT` stays 3, `.cll`/index records
  untouched by strict mode), no GPU/Metal/IOKit/live-state access, no install/deploy/reboot, no hardware
  claim.
- **Base:** `origin/main` = `144a555` (merge of PR #274 Item 317). Branch
  `AgnoyZ/item318-air-independent`; previous branches preserved.

## 1. Production library loader path (trace + ordering)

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
| Visible-link/FC fallback | `nvmtl_needs_visible_link()`, `nvmtl_translate_with_fc_cached()` | translator vrefs / FC specialization | strict guards return NO/nil without translator; function constants fail closed |
| GL bridge lowering | `NVMTLGL.m` `nvmtl_gl_ready()` | Apple GPUCompiler `libLLVM` + GL plugin `dlopen` | strict guard refuses GL lowering before any indirect libLLVM load |
| Decode/text fallback | `nvmtl_air_to_text()` | `.cll`/LLVM/`air-opt` | structured refusal only; no fallback to any of those edges |
| NVSC pipeline bootstrap | `NVMTLDevice.m` compute/render pipeline creation | SPIR-V -> Vulkan | explicit fail-closed refusal of NVSC native-only result (see limitations) |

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
  tokens; Item 302 dependency audit includes strict loader/compile files and GL guard is pinned by
  the Item 318 runner. No broad audit exceptions.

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
    142,896 B, `otool -L` only `/usr/lib/libSystem.B.dylib`, `nm -u` gateway 32 system/decoder
    imports (only its 3 decoder functions), strict loader 6 imports (gateway/system only, no decoder),
    decoder 8 libc imports, zero forbidden imports.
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
  **PASS** (1409 checks); with external Mesa debug: **PASS** (1409 checks). Real Mesa release/debug
  CPU NIR/ACO evidence lines were byte-identical across builds:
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
  **PASS** 667 checks each with release/debug (identical evidence); Item 317 **PASS** 984 checks
  without Mesa and 1205 checks each with release/debug Mesa (restored/exceeded prior 895/1157 counts
  with auto-mode cold/warm/expected-mismatch/corruption/legacy-isolation/guard-negative coverage
  replacing removed synthetic void-fragment tests; standalone dylib 70,232 B, 11 exports, 32 imports,
  system-only deps, link consumer OK). Privacy and fresh full offline CI evidence refreshed after
  changes (see PR log).
- Fresh unfiltered offline CI JSON (`--jobs 1`, no Mesa, all suites) recorded after final changes in
  `build/item318-pr275-evidence/full-offline-ci.json`.

## 5. Exact limitations / not claimed

- **AIR provenance:** all fixtures are original hand-authored LLVM bitcode built by the test-local
  writer; **no Apple-generated AIR binary is committed or decoded**, and `xcrun metal` is unavailable
  on this host (no installation attempted). Item 316/318 fixtures are not genuine Apple Metal
  compiler output.
- **Subset:** only the narrow guarded compute + constant VS/PS shapes above are admitted; real Apple
  AIR bodies (loads/stores/GEP/calls/control flow, varying loads, arithmetic, textures/samplers,
  function constants, dynamic libraries, simdgroup unroll, multi-block/multi-function, i24/other
  widths, nonzero MRTs) remain unsupported and fail closed. Old Item 317 synthetic void-return
  fragment/vertex gateway shapes are no longer admitted.
- **Dynamic-load boundary (separated):** the strict decode/text path (`nvmtl_air_loader_strict.c` ->
  gateway v2 -> decoder) contains no LLVM imports, no `dlopen`/`dlsym`, no `posix_spawn`/`air-opt`
  and no environment access, including indirect dependencies of the minimal strict binary. The
  strict compile adapter additionally reaches the existing native AIR->NIR->ACO compiler loader,
  which deliberately `dlopen`s `libnullarc_air_nir.dylib` (the native frontend; audited deps only
  libc++/libSystem/libz) and nothing else; no translator/LLVM/air-opt load executes in strict mode.
  The plugin binary still contains the default gate-OFF translator/`air-opt`/GL paths, and the GL
  lowering guard refuses its indirect libLLVM load in strict mode.
- **ObjC harness boundary:** the plugin umbrella (`NVMTLDevice.m` umbrella includes) is syntax-checked with `make -j1 check-nmplugin-compile` and source-audited for every strict guard; it is not executed in the hermetic CPU harness because it requires macOS Objective-C/Metal/IOKit/XPC runtime state. The production C compile adapter (`nvmtl_air_strict_compile.c`) and native compiler loader it calls are executed under ASan/UBSan and instrumented at the real call/`dlopen` boundaries.
- **Exact remaining blocker — Metal pipeline-state bootstrap:** the strict compile entry succeeds
  through real native NIR/ACO and returns an NVSC native result, and the Objective-C production
  loader/function path creates the function from it without translator/LLVM. However the existing
  `NVMTLDevice` compute/render pipeline-state and encoder bootstrap consumes SPIR-V/Vulkan state and
  is not yet wired to drive the native NIR/ACO result end-to-end without Vulkan/RADV; strict paths in
  `newComputePipelineStateWithFunction:`/`newRenderPipelineStateWithDescriptor:error:` explicitly
  fail closed on NVSC results (`nvmtl_air_is_nvsc_blob`) instead of passing them to the legacy SPIR-V
  path. Wiring full native pipeline-state/encoder execution for the supported subset remains the
  blocker; no hardware execution is claimed.
- No GPU, Metal device, IOKit, RADV/Vulkan live path, hardware acceptance or default-off gate change
  is claimed.
