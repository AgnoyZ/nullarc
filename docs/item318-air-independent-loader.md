# Item 318 — production opt-in strict LLVM-free AIR loader + gateway v2

- **Status:** CPU-only original C production wiring + gateway v2 extension + offline tests/docs.
  `NVMTL_AIR_STRICT=1` is a new exact-`"1"`, default-OFF opt-in. No default behavior change, no
  standalone device gate change (`NVMTL_RENDER_G2_STANDALONE` remains unwired/default OFF), no decoder
  edits (`nvmtl_air_decode.{h,c}` unchanged), no legacy cache change (`NVMTL_CACHE_CONTRACT_VERSION`
  stays `a1`, `NVMTL_CACHE_KIND_AIR_TEXT` stays 3, `.cll`/index records untouched by strict mode), no
  GPU/Metal/IOKit/live-state access, no install/deploy/reboot, no hardware claim.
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
| Compile entry | `nvmtl_compile_library_entry()` | `nvmtl_xlate_ready()` then translator | gateway expected-stage/name call first; refusal returns before `nvmtl_xlate_ready()`/translation; `effectiveLL` from gateway text passed to translator |
| Guard refusals | strict loader/gateway | legacy fallback paths | structured refusal, no fallback to LLVM/air-opt/legacy cache/translation |

The strict loader production module (`src/nmplugin/nvmtl_air_loader_strict.{h,c}`) is the single
caller of gateway v2 from the production loader. It is pure C11 with no `getenv`, `dlopen`, `dlsym`,
subprocess, LLVM, Vulkan, IOKit or device dependency; `NVMTLLibraryLoad.m` reads `NVMTL_AIR_STRICT`
and passes the cache directory. `NVMTL_AIR_STRICT` is not in `nvmtl_native_optin_apply()` defaults and
is stripped by `tools/nullarc_offline_ci.py`.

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

- `src/nmplugin/build.sh` compiles and links `nvmtl_air_gateway.o` and
  `nvmtl_air_loader_strict.o` into the plugin bundle; `tools/item317_air_cache_gateway/build_gateway.sh`
  exports all 11 gateway ABI symbols including auto/key-auto for the standalone dylib.
- Scoped consumer audits were updated narrowly rather than weakened: Item 303 boundary/semantic
  audits allow exact strict-loader paths (no decoder direct call); Item 316 audit allows exactly
  `nvmtl_air_loader_strict.{c,h}` as the scoped loader consumer and the explicit FLOAT_VECTOR
  interfaces in gateway files, plus negative fixtures for direct decoder use, lookalike filenames
  and unexpected production consumers; Item 317 audit pins production wiring/build/order and new
  gateway v2 tokens with negative fixtures; Item 302 dependency audit includes strict loader files.
  No broad audit exceptions.

## 4. Verification (CPU-only; measured)

```sh
nice -n 15 make -j2 test-item318-air-strict-loader
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 python3 -B tests/test_item318_air_strict_loader.py
```

- Offline production entry (`test_item318_air_strict_loader.c`, ASan/UBSan): cold/warm compute, VS and
  PS constant fixtures; exact independent golden text; warm decoder bypass (0 decoder/text calls);
  corrupt record mutations; legacy `.cll`/kind-3/v1 sentinels untouched; missing dependency
  (absent LLVM/air-opt/translator/frontend with cache root missing or invalid)
  cache; unsupported/malformed/wrong-stage/name/mis-metadata inputs refuse with no record; forbidden
  LLVM/air-opt/dlopen/xlate counters stay 0 on every path. Minimal strict-only binary (`strict loader`
  + `gateway` + `decoder`, no frontend/translator/LLVM) is audited with `nm -u` (no forbidden symbols;
  gateway decoder imports only its three decoder functions; strict loader imports no decoder) and
  `otool -L` (only system `libSystem.B.dylib`; no indirect LLVM/Vulkan/translator/IOKit/Metal
  dependency) and run offline.
- `test_item318_air_strict_loader.py` without Mesa: **PASS** (775 checks); with the external Mesa
  release build: **PASS** (1017 checks); with the external Mesa debug build: **PASS** (1017 checks).
  Minimal strict-only binary: 138,768 bytes, `otool -L` only `/usr/lib/libSystem.B.dylib`, `nm -u`
  shows 32 gateway imports (only its three decoder functions plus system crypto/alloc/libc), 6 strict
  loader imports (gateway/system only, no decoder), 8 decoder imports (libc only), zero forbidden
  LLVM/dlopen/subprocess/translator/Vulkan/IOKit symbols.
- Real external Mesa release/debug CPU NIR/ACO parity evidence lines were byte-identical across builds
  (cold and warm gateway text compiled against independently written golden text; ISA bytes and
  ABI/register fields equal):
  - `item318_cs` compute: ISA 4 B / 1 inst, FNV `2efe83a084a6a30a`, rsrc1 `0x202C0001`, rsrc2
    `0x00000002`, 1 scalar/0 buffers, direct ABI.
  - `item318_vs` vertex: ISA 80 B / 20 inst, FNV `695ce8e6c638006b`, rsrc1 `0x082C0001`, rsrc3
    `0x003FFFFF`, rsrc4 `0x01800001`, `pos_fmt=0x4`, 1 output/0 user SGPRs.
  - `item318_ps` constant fragment: ISA 28 B / 7 inst, FNV `20614ef9033d74dc`, col_fmt `0x4`, cb_mask
    `0xF`; `item318_psz` zeroinitializer: 16 B / 4 inst, FNV `cd2bb3ed550106b9`; `item318_psd`
    `CST_CODE_DATA`: same 28 B FNV `20614ef9033d74dc`; `item318_psb` buffer binding: 28 B FNV
    `0705af182fa20a24`, user SGPRs 2, slot 0 buffer offset 0 size 2.
- Focused regressions: Item 302 **PASS** (gate contract + dependency audit README/source clean,
  including strict loader core); Item 303 **PASS** (bitstream 106 checks, semantic 177 checks, both
  scoped audits clean); Item 312 **PASS** 331 checks with Mesa release and debug; Item 316 **PASS** 667
  checks each with release/debug (identical evidence); Item 317 **PASS** 854 checks without Mesa and
  1075 checks each with release/debug Mesa (gateway v2 compute parity; standalone dylib 70,232 B, 11
  exports, 32 imports, system-only deps, link consumer OK). Privacy `--diff origin/main` 22 files/0
  violations and full tracked repo 2140 files/0 violations; dependency source audit JSON `ok=true`
  with 27 standalone-core files clean.
- Fresh unfiltered offline CI JSON (`--jobs 1`, no Mesa, 100 suites): **PASS** — schema
  `nullarc-offline-ci/1`, 100 passed, 0 failed, 0 timed out, 0 skipped, duration 1603.381 s;
  `item318-air-strict-loader` PASS in 12.530 s, `item317-air-cache-gateway` PASS in 11.702 s,
  `item316-air-real-decode` PASS in 9.584 s, Item 302/303 PASS. Evidence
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
- **Dynamic-load boundary:** the strict AIR decode/text path (`nvmtl_air_loader_strict.c` ->
  gateway v2 -> decoder) contains no LLVM imports, no `dlopen`/`dlsym`, no `posix_spawn`/`air-opt` and
  no environment access, including indirect dependencies of the minimal strict binary. The existing
  SPIR-V translation stage (`nvmtl_compile_library_entry` -> `nvmtl_xlate_ready()` ->
  `libnvmtl_translate.dylib`, an LLVM-free Rust translator) still dynamically loads the translator
  after the gateway text is produced; that pre-existing dynamic-load edge and the plugin's default
  (gate-OFF) LLVM/`air-opt` paths remain in the plugin binary. This item proves the strict decode
  path and its production ordering, not removal of the default translator/plugin edges.
- No GPU, Metal device, IOKit, RADV/Vulkan live path, hardware acceptance or default-off gate change
  is claimed.
