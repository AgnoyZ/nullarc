# Item 323 — strict Native Metal AIR compute pipeline, encoder capture & offline offline capture pre-submission validation

- **Status:** CPU-only original C wiring of the verified BUFFER_OPS uint buffer
  read/add/write AIR sample into the strict gateway v3 and isolated versioned
  cache, strict compile NVSC v2 container, pure-C strict compute pipeline state
  + offline capture encoder, and strict Objective-C pipeline/encoder/commit
  wiring. Default compatibility path and all other pipelines stay unchanged.
  No LLVM, `air-opt`, legacy translator or Vulkan/RADV fallback is used in the
  strict path; no GPU submission, deployment, merge or live-system access is
  claimed or performed.
- **Base:** latest `origin/main` (`b83fdb1`), including PR #275 (Item 319
  opt-in BUFFER_OPS decoder subset) and PR #276 (Item 318 strict LLVM-free AIR
  loader, gateway v2, strict compile NVSC). Branch
  `AgnoyZ/item323-air-native-compute`; independent PR.

## 1. Blocker trace: strict production library load -> compute PSO -> encoder -> dispatch preparation

The verified starting point (Item 318) stopped at the first production blocker:
the strict compile entry succeeded through the real native NIR/ACO compiler and
returned an NVSC native result, but `NVMTLDevice.m`
`newComputePipelineStateWithFunction:error:` and
`newComputePipelineStateWithDescriptor:options:reflection:error:` flat-refused
NVSC under `NVMTL_AIR_STRICT=1`; the compute encoder, command buffer/queue and
buffer allocation paths required Vulkan state, and there was no offline
pre-submission capture/validator.

Item 323 resolves this chain for the proven subset:

| Stage | Production entry | First blocker | Resolution (strict mode only) |
| --- | --- | --- | --- |
| Strict library load / AIR decode | `NVMTLLibraryLoad.m` -> `nvmtl_air_strict_*` -> gateway | gateway v2 compute decoded only flags=0 classic subset; Item 319 `NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS` was not exposed | gateway v3 (`NVMTL_AIR_GATEWAY_ABI_VERSION 3`, decoder revision 4, ID `0x00010004`) guards the BUFFER_OPS compute subset and caches its structured compute summary in `air-cache-gateway-v3` |
| Strict compile | `nvmtl_air_strict_compile_expected` | gateway summary not carried; no NVSC compute layout for pipeline/capture | cross-checks gateway summary against the real compiled direct-ABI NIR/ACO layout and serializes NVSC v2 (640-byte fixed header + structured metadata + ISA) |
| Compute pipeline state | `NVMTLDevice.m newComputePipelineStateWithFunction:error:` / descriptor entry | strict guard refused all NVSC functions | strict compute function/descriptor entries parse NVSC v2 into a strict-only `NVMTLComputePipelineState` (no `nvmtl_vk_init`, no Vulkan pipeline, no legacy linker); linked functions, binary archives, indirect command buffers and non-NVSC/non-kernel inputs still fail closed |
| Buffer / queue / command buffer | `newBufferWithLength:options:`, `newCommandQueue...`, `commandBuffer`, `computeCommandEncoder` | strict mode would call `nvmtl_vk_init`/`nvmtl_vk_cmd_begin` and allocate Vulkan buffers | strict host-backed buffer (`_strictMem`), capture-only queue/command buffer and per-command-buffer pure-C capture; no Vulkan/NVK state is created |
| Encoder bindings/dispatch | `NVMTLComputeCommandEncoder` setComputePipelineState/setBuffer/setBytes/dispatch*/endEncoding | would call `nvmtl_vk_bind_buffer` / `nvmtl_vk_cmd_dispatch_threads` and dereference `_ps->_p` | strict branches record the strict NVSC pipeline, bound host buffers/scalar bytes, dispatch grid/threadgroup and reject textures/samplers/indirect/LDS/ICB/blit; no Vulkan call |
| Dispatch preparation / pre-submission capture | pure-C `nvmtl_air_compute_capture_dispatch` | no pre-submission validation existed | rebuilds the compiled layout/bindings and calls the real pure-C `nvmtl_air_nir_prepare_dispatch` + `nvmtl_native_air_emit_ib` (PM4 packet-walk gate) offline into the capture record; validates ISA, ABI USER_DATA, bindings, resource lifetime and bounds without any transport/submission |
| Commit | `NVMTLCommandBuffer -commit` | strict commit would enter RADV/legacy submission | strict branch validates the capture, always records an explicit `MTLCommandBufferErrorInternal` stating capture validated/refused and that GPU submission is disabled in strict mode, finalizes callbacks and returns; it never calls Vulkan/native transport or fakes success |

The ISA GPU VA used by the offline PM4 capture (`NVMTL_AIR_COMPUTE_CAPTURE_ISA_VA
0x10000000`, 256-byte aligned) and the caller-supplied capture base token are
explicitly non-submittable layout-proof values; no transport or device sees
them and strict commit refuses submission.

## 2. Gateway v3 BUFFER_OPS subset and isolated version cache

- **ABI/identity:** `NVMTL_AIR_GATEWAY_ABI_VERSION 3`, decoder revision 4,
  `NVMTL_AIR_GATEWAY_DECODER_ID_V3 0x00010004` (historical v1/v2 IDs remain
  defined), payload magic `"AGW3"`, payload version 3, fixed 512-byte payload
  header (existing field offsets preserved; 320-byte compute summary at offset
  168), private record kind `0x4759`, namespace `air-cache-gateway-v3`.
  Legacy `air-cache-gateway-v1`, `air-cache-gateway-v2`, `.cll`/kind-3/index
  records and `NVMTL_CACHE_CONTRACT_VERSION "a1"` are untouched/unreadable.
- **Compute decode:** classic flags=0 decoder first; for an unsupported
  function-body instruction record (BINOP/CAST/LOAD/GEP/STORE) or classic
  metadata-array capacity refusal, the gateway retries the original C decoder's
  Item 319 `NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS` path. Both remain fail-closed;
  the first decoder error is reported when neither accepts the module and
  unrelated refusals stay single-decode.
- **Guarded BUFFER_OPS subset:** `!air.kernel`, one block, void return, exact
  16-operand `air.buffer` descriptors (uint, 4/4, address_space 1, access
  `air.read`/`air.write`/`air.read_write`, contiguous location from 0), at most
  one exact 6-operand `air.thread_position_in_grid` descriptor, types narrowed
  to void/i32/i64/pointer-addrspace-1, i32 constants, instructions limited to
  GEP/CAST/LOAD/ADD/STORE with at least one load and one store, every declared
  buffer accessed, and any GEP index proven to be a 32→64 cast of
  thread_position_in_grid (so bounds are deterministic); metadata must be
  reachable and access-checked. Everything else returns a structured guard
  error (`NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION`, `_TYPE`, `_METADATA`, ...).
- **Compute summary:** `nvmtl_air_gateway_result_t.compute` carries mode,
  param count, buffers/scalars, thread_position, binding/access/type/flags and
  scalar bindings; it is stored and validated in the v3 payload so valid warm
  cache hits bypass the decoder and text emitter completely (counted) while
  still exposing the exact compute contract. Corrupt/mismatched records are
  rejected, discarded and regenerated; reserved header bytes must be zero.
- **Cached text validation:** buffer-ops canonical text is structurally checked
  without calling the decoder (exact define signature from the summary, known
  GEP/CAST/LOAD/ADD/STORE grammar, at least one load/store, metadata shape).

## 3. Strict compile NVSC v2 and pure-C compute capture

- **NVSC v2 (`nvmtl_air_nvsc.h`, `nvmtl_air_strict_compile.c`):** fixed
  640-byte little-endian header (historical v1 prefix retained at offsets
  0..63) with stage/kind/entry/text/ISA lengths, RSRC words, wave/exec/VGPR/SGPR,
  LDS/scratch counts, USER_DATA/slot layout, workgroup size, compute summary
  arrays and 8 arg-slot records, followed by entry name, canonical text and
  native NIR/ACO ISA. Strict compile verifies gateway summary vs compiled
  layout (direct ABI, counts, bindings, size/align 4/4, USER_DATA coverage,
  no textures/argbuf/LDS/scratch) before serialization; mismatches fail closed.
  Graphics entries still serialize but graphics pipeline state stays
  fail-closed.
- **Pure-C pipeline/capture (`nvmtl_air_compute_capture.{h,c}`):**
  - `nvmtl_air_compute_pipeline_create/destroy/info` parse and validate NVSC v2
    compute (magic/version/stage/kind/sizes/trailing bytes/reserved zero, ISA
    multiple of 4, non-empty and ending in `0xBFB00000` `s_endpgm`, Wave32,
    instructions bound, direct USER_DATA layout with exact slot coverage and no
    overlap, summary/arg-slot consistency, no scratch/LDS/texture/argbuf,
    arg-table rejected fail-closed). ISA is copied; pipeline lifetime is
    refcounted; info exposes ABI/ISA/binding/access/flags/tg and FNV-1a 64 ISA
    digest.
  - `nvmtl_air_compute_capture_*` holds a per-command-buffer resource registry
    (id/base token/length/app-live/capture+dispatch refs), bindings, scalar
    bytes, current pipeline, dispatch records and retained pipeline/resource
    references. Binding checks registration, live app/capture lifetime, offset
    alignment and range; dispatch checks pipeline validity, compiled threadgroup
    match (64x1x1), nonzero/1-D grid for the scalar thread-position subset,
    required bytes = 4 (direct offset 0) or `grid.x * tg.x * 4` (thread-extent
    buffer) with overflow checks, exact scalar bytes, then calls the real
    `nvmtl_air_nir_prepare_dispatch` and `nvmtl_native_air_emit_ib` (offline PM4
    emitter + CP packet-walk gate) and records user_data/ABI/bindings/PM4
    dwords. `capture_validate` re-checks pre-submission state; invalid/expired
    resources, released-before-bind, pipeline release while capture-held,
    out-of-bounds, misalignment, missing/unbound, wrong threadgroup and
    empty capture all return structured errors. No submission/device/loader/
    environment call exists.
- **Objective-C strict wiring:** `NVMTLObjects.h` strict fields;
  `NVMTLDevice.m` strict host buffer, capture queue, strict NVSC compute
  function/descriptor pipeline creation before any Vulkan init; encoder strict
  branches before `nvmtl_vk_bind_buffer` / `nvmtl_vk_cmd_dispatch_threads`;
  commit strict validation+refusal at method top; deallocs release strict
  pipeline/capture/host backing. Default (non-strict) branches and legacy
  translator/LLVM/`air-opt` anchors are byte-for-byte untouched.

## 4. Verification (CPU-only; evidence)

Run (all offline, `nice -n 15`, CI `--jobs 1`):

```sh
# Hermetic (no Mesa): gateway v3 BUFFER_OPS fixtures, cache isolation,
# synthetic NVSC pipeline/capture negative/binding/lifetime/bounds/PM4 tests
nice -n 15 python3 -B tests/test_item323_air_compute_capture.py

# With the external release+debug Mesa tree:
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item323_air_compute_capture.py

# Optional single build:
MESA_DIR=<external Mesa checkout> MESA_BUILD=<external Mesa build> \
  nice -n 15 python3 -B tests/test_item323_air_compute_capture.py

# Objective-C syntax check (no bundle written):
nice -n 15 make -j1 check-nmplugin-compile VULKAN_HEADERS=<Vulkan-Headers include>
```

The runner always builds the ASan/UBSan C harness with forbidden-call probes,
instrumented native `dlopen` boundary, gateway decoder call counters, nm/otool
dependency boundary audits and the shared dependency source/artifact audit;
with a real Mesa tree it builds `libnullarc_air_nir.dylib` for both `build`
(release) and `build-dbg` (debug), compiles the hand-authored BUFFER_OPS
fixture through the production strict compile entry, validates the NVSC v2
blob, creates the strict pipeline and captures the dispatch through the real
native dispatch preparation/PM4 packet-walk gate. Release and debug evidence
lines must be identical.

Measured on this host (Release and debug Mesa `build` / `build-dbg`, CPU-only):
- hermetic: **PASS** 356 checks (gateway v3 cold/warm/cache corruption/v2
  isolation/BUFFER_OPS summary, synthetic NVSC parser negatives, capture
  missing/unbound/misaligned/out-of-bounds/lifetime/pipeline-release/PM4 tests);
- real Mesa release/debug: **PASS** 525 checks each, byte-identical evidence
  lines across release and debug:
  - `item323_add_one`: `isa_bytes=72 instructions=18 vgprs=16 sgprs=108
    rsrc1=0x202c0001 rsrc2=0x00000084 rsrc3=0x00000030 user_sgprs=2 buffers=1
    binding=0 access=3 flags=3 tg=64x1x1 fnv1a=09fe5c1dc4855809 pm4_dwords=74
    pm4_first=0xc0065800 pm4_last=0xffff1000`; independent evaluator yields
    `{11, 0, 1, 0x80000001}` from `{10, 0xffffffff, 0, 0x80000000}`;
  - `item323_two_buffers`: `isa_bytes=100 instructions=25 user_sgprs=4
    buffers=2 bindings=0,1 access=2,1 flags=3,3 pm4_dwords=80
    fnv1a=ef30848264a2bfd1` (out write binding 0, in read binding 1, required
    bytes `grid.x*tg.x*4` each);
  - `item323_at0`: `isa_bytes=44 instructions=11 user_sgprs=2 buffers=1
    required=4 flags=1 pm4_dwords=74 fnv1a=e3e91d4b7cc84d15` (direct pointer
    offset-0 bounds 4 bytes, no thread_position).
- Dependency/privacy audits: `tools/audit_native_g2_dependencies.py --format
  json` `ok=true` (32 standalone-core files including the new module),
  `--self-test OK`, `nm -u` gateway 32 / strict compile 15 / compute capture
  14 symbols with no forbidden imports, harness `otool -L` only ASan runtime +
  `libSystem`, frontend dylib only `libc++`/`libSystem`/`libz`;
  `.github/scripts/privacy_audit.py --diff origin/main` 0 violations (24 files).
- Focused regressions updated narrowly for gateway v3/NVSC v2: Item 302
  dependency audit, Item 303 boundary/semantic, Item 316 real decode (184
  checks), Item 317 gateway (985 hermetic / 1206 Mesa checks), Item 318 strict
  loader (831 hermetic / 1409 Mesa checks).
- Full offline CI `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1
  --json`: **OVERALL PASS**, 101/101 suites PASS, 0 FAIL/TIMEOUT/SKIPPED
  (duration 965.551 s, generated `2026-12-26T20:22:02Z`), including
  `item323-air-compute-capture` PASS (12.247 s).
- `nice -n 15 make -j1 check-nmplugin-compile VULKAN_HEADERS=...`: **OK**
  (syntax only, `NVMTLDriver.new` not written, no codesign/deployment).

## 5. Remaining gaps / limitations (not claimed)

- **Hand-authored bitcode vs Apple AIR:** `xcrun metal` / the Apple Metal
  compiler is absent on this host; no installation was attempted and no genuine
  Apple `.air` binary is generated or decoded. All fixtures remain original
  hand-authored modern version-2 bitcode. Real Apple AIR bodies/metadata
  (loads/stores/GEP/calls/control flow, floats/vectors in this subset, wider
  types, multiple blocks/functions, textures/samplers, function constants,
  dynamic libraries, matrix unroll, wider grids) remain unsupported and fail
  closed in the strict gateway.
- **No GPU execution / hardware acceptance:** the captured PM4 IB is produced
  and packet-walk validated strictly offline with a non-submittable placeholder
  ISA VA and capture base tokens; strict commit always reports an error saying
  GPU submission is disabled. No device submission, Metal runtime execution,
  shader output verification, deployment or live hardware acceptance is
  claimed. The independent evaluator is a test-side semantic reference, not a
  GPU run.
- **Strict runtime boundary:** Objective-C production wiring is source-audited
  and syntax-checked in this CPU harness; it is not executed here because the
  plugin requires macOS Objective-C/Metal/IOKit runtime state. The pure-C
  gateway/strict compile/capture and native dispatch preparation are executed
  under ASan/UBSan. Only the proven single-block uint buffer read/add/write
  compute subset plus existing strict compute scalar/buffer shapes are handled;
  textures, samplers, indirect dispatch, LDS, scratch, arg-table ABI, ICB/blit,
  other threadgroups and other stages fail closed.
- **Cache trust boundary:** the isolated `air-cache-gateway-v3` cache uses the
  existing NVC1 integrity/identity checks and atomic writes; it is a trusted
  local cache, not an authenticated anti-tamper store.
