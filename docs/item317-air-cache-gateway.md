# Item 317/318 — AIR cold/warm byte-to-text gateway (versioned C ABI v2)

- **Status:** CPU-only original C gateway + isolated cache and, from Item 318, production opt-in wiring
  in `NVMTLLibraryLoad.m` behind `NVMTL_AIR_STRICT=1` (exact `"1"`, default OFF), including fail-closed
  Objective-C function-creation/specialization/linking and pipeline-entry guards before GL rewrite,
  linker or Vulkan bootstrap. No decoder edits by Item 318 (merged Item 319 decoder additions are
  preserved), no legacy `a1`/AIR-text cache change, no default gate change, no standalone device gate
  change, no GPU/Metal/IOKit/Vulkan/RADV/live-state or hardware claim.
- **History:** Item 317 (PR #274) introduced the standalone ABI v1 gateway (compute + synthetic
  void-return fragment) and its isolated `air-cache-gateway-v1` cache. Item 318 (PR #276) wires the
  production extraction/compile path through a pure-C strict loader and extends the gateway ABI to v2
  using the Item 316 `FLOAT_VECTOR` decoder opt-in for proven constant VS/PS plus existing compute,
  with a decoder revision bump and a new isolated `air-cache-gateway-v2` namespace. Removing the old
  synthetic void-return fragment/vertex gateway shapes lowered the raw Item 317 suite count briefly;
  coverage was restored/expanded with auto-mode cold/warm/expected-mismatch/corruption/legacy-
  isolation/guard-negative tests (now 984 checks without Mesa / 1205 with Mesa, above the original
  895/1157). Details of the production wiring, loader trace and verification live in
  `docs/item318-air-independent-loader.md`.

## 1. ABI and behavior

> **Item 323 history:** the gateway was extended to ABI version 3 / decoder
> revision 4 (`0x00010004`) for the guarded BUFFER_OPS compute subset and its
> isolated `air-cache-gateway-v3` cache (record kind `0x4759`, payload magic
> `AGW3`). The v1/v2 namespaces and historical identities remain untouched and
> unreachable; details live in `docs/item323-air-compute-capture.md`.


`nvmtl_air_gateway.h` declares the versioned `nullarc_air_gateway_*` C ABI
(`NVMTL_AIR_GATEWAY_ABI_VERSION == 2`, decoder revision `3`,
`NVMTL_AIR_GATEWAY_DECODER_ID_V2 == 0x00010003u`):

- `nullarc_air_gateway_abi_version()` — reports the ABI version.
- `nullarc_air_gateway_bytes_to_text(air, air_size, stage, entry_name, cache_dir, options, result, diag)` —
  cold/warm conversion to canonical AIR LLVM IR text for a caller-known stage/entry. `cache_dir`
  `NULL`/empty disables caching (cold only). `options` accepts only `NVMTL_AIR_GATEWAY_OPTIONS_V1 == 0`.
- `nullarc_air_gateway_bytes_to_text_auto(air, air_size, expected_stage, expected_entry, cache_dir,
  options, result, diag)` — source-identity auto mode used by production extraction: discovers the
  guarded stage/entry or validates caller-supplied expected values, with warm-hit decoder bypass.
- `nullarc_air_gateway_free()` — releases caller-owned text and zeroes the result.
- `nullarc_air_gateway_cache_key()` / `nullarc_air_gateway_cache_key_auto()` — pure lowercase-64-hex
  key helpers (no I/O).
- Stable status/guard-reason/cache-lookup/cache-store/cache-reason strings.

The gateway calls only existing decoder interfaces (`nvmtl_air_decode_semantic`,
`nvmtl_air_decode_semantic_ex` with `NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR`, and
`nvmtl_air_decode_to_text`) plus the established NVC1 record/atomic helpers in `nvmtl_cache_rec.h`.
No decoder source changed. It contains no dynamic loader, subprocess, environment-variable, device,
LLVM, Vulkan, RADV, Metal or IOKit dependency and no external tool/runtime fallback.

### 1.1 Guarded subset

- **Compute:** the existing Item 312 2C guarded subset through the unchanged default semantic API:
  compute (`stage == 1`, `!air.kernel`), bare entry name, void return only, i32/void/opaque-pointer
  addrspace 0..1 types, scalar `uint` and `uint` 4/4 buffer descriptors with contiguous buffer
  locations, empty outputs, all metadata reachable.
- **Vertex (`stage == 2`, `!air.vertex`):** only the Item 316 proven constant position shape:
  `<4 x float>` constant return (aggregate, `CST_CODE_DATA`, or zeroinitializer) from one block, no
  arguments, exactly one output leaf `{!"air.arg_type_name", !"float4", !"air.position"}`.
- **Fragment (`stage == 3`, `!air.fragment`):** proven constant color shape: `<4 x float>` constant
  return, either no arguments or exactly one `ptr addrspace(1)` buffer with the demonstrated
  `air.buffer` descriptor (location_index count 1, address_space 1, exact size/alignment 16/16,
  `air.arg_type_name` `"float4"`, safe `air.arg_name`), and exactly one RT0 output leaf
  `{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}`.
- **Refused fail-closed:** old Item 317 synthetic void-return fragment/vertex shapes, other stages,
  vector widths/types other than `<4 x float>`, scalar/argument returns, float/vector compute types,
  nonzero/multiple render targets, depth/other output keys, unsupported buffer size/alignment/type,
  unreachable/extra metadata, unsafe names/strings, malformed/truncated/oversize containers and
  decoder errors. Emitted/cached text is structurally validated (`gw_validate_cached_text`) before
  return/store and after every warm read.

## 2. Isolated cache namespace and identity

- **Namespace:** `<cache_dir>/air-cache-gateway-v2/<key>.airgw`. Legacy AIR text leaves
  (`<sha>.u2.a1.cll`, contract `a1`, NVC1 kind 3), index cache records and the Item 317
  `air-cache-gateway-v1` namespace are never read, written or removed by the gateway or the strict
  loader. `NVMTL_CACHE_CONTRACT_VERSION` stays `a1` and `NVMTL_CACHE_KIND_AIR_TEXT` stays 3.
- **Key identity (SHA-256):** keyed mode binds ABI version 2, decoder identity
  (`0x00010003` = contract 1 + revision 3), options, stage, entry name, source length and source
  SHA-256. Auto mode binds ABI/decoder/options/source length and source SHA-256; the payload stores
  and validates the concrete stage/entry and text SHA/format. The decoder revision bump makes Item 317
  revision-2/v1 entries unreachable and stale; they remain untouched.
- **Record:** existing NVC1 header/checksum with gateway-private `NVMTL_AIR_GATEWAY_RECORD_KIND`
  (`0x4758`, not kind 1..9), payload magic `"AGW2"`, payload version 2, fixed 168-byte header carrying
  ABI/decoder/stage/options/source length/source SHA-256/text length/text SHA-256/NUL-padded entry,
  followed by canonical text; bounded at 4095 text bytes / 4311 record bytes.
- **Validation/repair:** every read checks regular-file/symlink state, NVC1 format/kind/length/
  checksum, payload magic/version/ABI/reserved/length, identity fields, text SHA-256 and canonical
  text structure. Corrupt, truncated, oversized, foreign, wrong-kind, stale or format-invalid records
  are rejected with a reason, discarded best-effort and regenerated from source bytes; they never
  change the returned text. Store failures degrade to correct cold text; rejected input never creates
  the namespace.
- **Trusted local cache boundary:** integrity checks are not authentication; a writer able to write
  the cache root and forge a matching checksum/key/payload/text can change a warm result. The cache
  targets accidental corruption, torn/truncated/oversized files and stale/foreign swaps, not local
  cache poisoning.
- **Cold/warm:** valid warm hits return without invoking decoder/text emitter (proven with counting
  decoder wrappers, including auto production entry); cold writes atomically via the established
  same-directory temp-file + rename writer and concurrent writers are safe.

## 3. Standalone build/link and verification

- `sh tools/item317_air_cache_gateway/build_gateway.sh [out.dylib]` (also
  `make build-item317-air-cache-gateway`) builds `libnullarc_air_gateway.dylib` with 11 exported
  `nullarc_air_gateway_*` ABI symbols, only system library dependencies (`otool -L`), no forbidden
  dynamic-loader/subprocess/LLVM/Vulkan/RADV/IOKit imports (`nm -u`) and no internal decoder/cache
  exports. A separate C link consumer exercises the ABI.
- `tests/run_item317_air_cache_gateway.sh` / `make test-item317-air-cache-gateway` runs the ASan/UBSan
  C harness: cold/warm hits, bypass/injected-decoder-failure no-fallback, corruption/identity/record
  bounds mutations, revision/v1 isolation, foreign swaps, legacy `.cll`/kind-3 isolation, concurrent
  writers, unwritable/missing/file cache roots, guard refusals with no record, pure-C metadata
  consumers and optional real Mesa release/debug CPU frontend parity for compute gateway output
  (graphics constant VS/PS parity is exercised by the Item 318 runner).
- `make test-item318-air-strict-loader` runs the production strict-loader suite with forbidden-call
  counters, minimal strict binary link/dependency audit (`nm -u`/`otool -L`), cold/warm/corrupt/
  missing-cache/unsupported inputs and optional Mesa constant VS/PS parity.
- Focused regression, privacy/dependency audits and full offline CI evidence are recorded in the PR
  log; offline tests never authorize a hardware/runtime claim.

## 4. Remaining gaps

- Real Apple-generated AIR bitcode is not available: `xcrun metal` is absent on this host, no
  installation was attempted and all fixtures are original hand-authored bitcode. Genuine Apple AIR
  bodies/metadata (loads/stores/GEP/calls/control flow, varying loads, arithmetic, textures/samplers,
  function constants, dynamic libraries, matrix unroll, multi-block/functions, wider integers,
  nonzero MRTs) remain unsupported/fail closed.
- The strict AIR decode path has no LLVM imports or dynamic loads (verified on the minimal production
  binary including its indirect dependencies). Item 318 routes the production strict compile entry to
  the existing native AIR -> NIR -> ACO compiler loader (`libnullarc_air_nir.dylib`, audited separately)
  and never calls the legacy `libnvmtl_translate.dylib`; strict function-creation and pipeline state
  entries fail closed before legacy specialization/linking, GL rewrite or Vulkan/RADV bootstrap. The
  default gate-OFF plugin still keeps its legacy translator/LLVM/`air-opt` edges, guarded off in strict
  mode. This is not a claim that the plugin binary or default path is LLVM-free.
- The cache remains a trusted local boundary, not an authenticated anti-tamper store.
