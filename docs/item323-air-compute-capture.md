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

## 4. macOS CPU-only production Objective-C integration

`tests/test_item323_objc_strict_compute.m` + `tests/test_item323_objc_integration.py`
build and execute the real `NVMTLDevice.m` umbrella production Objective-C
methods in strict `NVMTL_AIR_STRICT=1` mode (no device `init`, no Metal GPU, no
IOKit device, no Vulkan/RADV, no real GPU submission):

- **Library loading and function:** production `-[NVMTLDevice newLibraryWithData:error:]`
  loads a minimal metallib wrapper carrying the hand-authored 2I BUFFER_OPS
  uint in-place read/add/write AIR fixture; malformed input fails closed; then
  `-[NVMTLLibrary newFunctionWithName:]` produces the `NVMTLFunction` carrying
  the NVSC v2 blob; missing entries and non-empty `constantValues:` fail closed.
- **Compute PSO:** production `newComputePipelineStateWithFunction:error:` and
  `newComputePipelineStateWithDescriptor:options:reflection:error:` create
  strict-only `NVMTLComputePipelineState` objects; nil/non-NVSC/non-kernel,
  binary archive, linked functions and indirect command buffers fail closed.
- **Buffers, encoder, dispatch, endEncoding:** production strict host-backed
  `newBufferWithBytes`/`newBufferWithLength`, queue/command buffer/capture
  creation, `setComputePipelineState:`, `setBuffer:offset:atIndex:`,
  `dispatchThreadgroups:threadsPerThreadgroup:` and `dispatchThreads:` record a
  matching capture (bound base pointer in USER_DATA, required bytes
  `grid.x*tg.x*4`, access read/write, PM4 packet-walk dwords, ISA digest);
  `endEncoding` marks the encoder ended and further operation after endEncoding
  (operations after `endEncoding`) is refused without changing the capture. Two-buffer ABI
  (out write binding 0 / in read binding 1, 4 USER_DATA words) is covered too.
- **Commit and callbacks:** production `commit` validates the capture, marks the
  buffer `MTLCommandBufferStatusError`, sets an explicit error containing
  `strict AIR offline capture validated` (or the refusal reason) and
  `GPU submission disabled in strict mode`, invokes both `addScheduledHandler:`
  and `addCompletedHandler:` exactly once, returns and `waitUntilCompleted`
  promptly (bounded timing assertion), never hangs and never submits.
- **Negative binding/lifetime/order coverage:** missing/unbound buffer,
  out-of-bounds grid and offset against a 256-byte bound buffer, misaligned
  offset, foreign/non-strict buffer object, non-strict/fake pipeline, missing
  pipeline, malformed library, empty-capture commit and operations after
  `endEncoding` all refuse with structured errors and still complete callbacks;
  dropping local strong buffer/pipeline references before dispatch proves the
  command buffer/capture retention keeps them alive through commit; buffer
  contents remain unchanged (no GPU dispatch).
- **Boundary isolation and forbidden fallback proof:** the production umbrella
  and native loader are compiled with `-include tests/test_item323_objc_forbidden.h`
  so every `dlopen`/`dlsym`/`posix_spawn` edge is routed through test counters;
  `NVMTLDevice.o` and the instrumented loader object import only
  `_item323_dlopen/_dlsym/_posix_spawn` (no direct libc loader/subprocess
  symbols) and no LLVM/Vulkan/translator imports. At runtime only the native
  `libnullarc_air_nir.dylib` is opened (exact filename), `posix_spawn` is never
  called, `dlsym(RTLD_DEFAULT, "vkCreateInstance") == NULL`, no forbidden image
  is mapped, and production logs show the strict gateway/frontend path with no
  legacy translator/LLVM/air-opt/Vulkan fallback.
- **External frontend boundary:** when `MESA_DIR`/`MESA_BUILD` (or
  `ITEM323_NIR_DYLIB`) is provided the real Mesa-built
  `libnullarc_air_nir.dylib` is used (real 72-byte ISA/18-instruction add_one
  evidence); otherwise a clearly labelled deterministic test double
  (`tests/item323_air_nir_frontend_stub.c`) implements only the narrow Compute
  ABI v1 boundary (validated request shape, 4-byte `s_endpgm` ISA and the same
  direct-ABI one/two-buffer layout) so CI without external Mesa still runs the
  full production Objective-C path; the double is never part of the plugin or
  release. Both modes are exercised when a real dylib is available.
- **Not covered by this integration test:** render/mesh/blit pipelines, GPU
  execution/output verification, and real Apple AIR input remain outside the
  supported strict compute subset and are still fail-closed/not claimed.

## 5. Verification (CPU-only; evidence)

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

# macOS CPU-only production Objective-C integration (real Mesa when available,
# otherwise clearly labelled external-frontend test double):
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item323_objc_integration.py
nice -n 15 python3 -B tests/test_item323_objc_integration.py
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
  --json`: **OVERALL PASS**, 102/102 suites PASS, 0 FAIL/TIMEOUT/SKIPPED
  (duration 1307.706 s, generated `2026-12-26T21:08:50Z`), including
  `item323-air-compute-capture` PASS (12.32 s) and
  `item323-air-objc-integration` PASS (34.578 s).
- macOS CPU-only production Objective-C integration
  (`tests/test_item323_objc_integration.py`, `make -j1
  test-item323-objc-integration`): **PASS** 14076 checks per mode, executing
  the real `NVMTLDevice.m` Objective-C methods with only hardware/external
  boundary isolation:
  - `mode=real` (real Mesa-built `libnullarc_air_nir.dylib`):
    `EVIDENCE_OBJC valid mode=real isa_bytes=72 fnv1a=09fe5c1dc4855809
    pm4_dwords=74 user_sgprs=2 binding=0 access=3 flags=3 tg=64x1x1
    required=256`;
  - `mode=double` (clearly labelled deterministic external-frontend Compute
    ABI test double): `EVIDENCE_OBJC valid mode=double isa_bytes=4
    fnv1a=4b3cc77f9c2f79a8 pm4_dwords=74 user_sgprs=2 binding=0 access=3
    flags=3 tg=64x1x1 required=256`;
  - production object link audit: `nm -u` `NVMTLDevice.m` object 760 symbols,
    instrumented native loader 39 symbols, only `_item323_dlopen/_dlsym/
    _posix_spawn` instrumentation imports (no direct `_dlopen/_dlsym/
    _posix_spawn` and no LLVM/Vulkan/translator symbols); binary `otool -L`
    lists only system frameworks/libs; runtime checks assert only the exact
    native frontend filename is dlopen'ed, `posix_spawn` is never called,
    `vkCreateInstance` is absent, no forbidden image is mapped, and logs show
    strict gateway decode plus strict encoder refusals (no legacy fallback).
- `nice -n 15 make -j1 check-nmplugin-compile VULKAN_HEADERS=...`: **OK**
  (syntax only, `NVMTLDriver.new` not written, no codesign/deployment).

## 6. Remaining gaps / limitations (not claimed)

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
- **Strict runtime boundary:** the supported strict compute production
  Objective-C methods are executed CPU-only by the macOS integration test above
  (library load, function, PSO, buffer, encoder binding/dispatch, endEncoding,
  callbacks and commit); render/mesh/blit pipelines and any real Metal runtime
  device path are not executed. The pure-C gateway/strict compile/capture and
  native dispatch preparation are also executed under ASan/UBSan. Only the
  proven single-block uint buffer read/add/write compute subset plus existing
  strict compute scalar/buffer shapes are handled; textures, samplers, indirect
  dispatch, LDS, scratch, arg-table ABI, ICB/blit, other threadgroups and other
  stages fail closed.
- **Cache trust boundary:** the isolated `air-cache-gateway-v3` cache uses the
  existing NVC1 integrity/identity checks and atomic writes; it is a trusted
  local cache, not an authenticated anti-tamper store.
