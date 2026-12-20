# Standalone Native Metal Core Runtime Orchestrator (Item 189 / P8-4)

This document describes the pure-C11 standalone Native Metal Core Runtime
Orchestrator (`src/nmplugin/nvmtl_native_core_runtime.h` and
`src/nmplugin/nvmtl_native_core_runtime.c`), which composes the six
RADV-independent foundation modules merged in PRs #141, #142, and #143 into a
single GFX11 (`gfx1103` / Radeon 780M) execution engine.

> **Offline Verification Boundary:** All tests documented here execute strictly
> offline on CPU using `nvmtl_native_mock_transport` and temporary cache
> directories (`mkdtemp`) under ASan + UBSan. Zero IOKit calls, zero live GPU
> submissions, and zero live system mutations occur.

---

## 1. RADV-Independent Architecture

```
                     +-------------------------------------------+
                     |       nvmtl_native_core_runtime           |
                     |   (Zero Vulkan / Zero RADV / Zero Mesa)   |
                     +-------------------------------------------+
                       |       |         |        |        |    |
         +-------------+       |         |        |        |    +--------------+
         |                     |         |        |        |                   |
         v                     v         v        v        v                   v
+------------------+  +-------------+ +-------+ +-----+ +-------+   +---------------------+
| nvmtl_native_    |  | nvmtl_      | | nvmtl_| |nvmtl| |nvmtl_ |   | nvmtl_native_       |
| device           |<-| native_     | |native_| |nat_ | |native_|   | isa_cache           |
| (BO/GPUVM/48-bit |  | cmdsched    | |scratch| |heap | |sync   |   | (SHA-256 key, NMIS  |
|  VA, ref+pin,    |  | (GFX + CS   | |(GFX & | |(MTL | |(Event |   |  CRC-32 disk cache, |
|  quarantine)     |  |  rings, EOP | | CS    | |Heap | | &     |   |  atomic prewarm)    |
+------------------+  |  fences,    | |TMPRING| |EOP  | |Fence  |   +---------------------+
         |            |  hang diag) | |grow)  | |free)| |cycle) |
         v            +-------------+ +-------+ +-----+ +-------+
+---------------------------------------------------------------+
| Pluggable nvmtl_native_transport_ops                          |
|  - Offline CI: nvmtl_native_mock_transport (deterministic)    |
|  - Host direct path: PhxBringup N48N shim (kKextBuild=36)     |
+---------------------------------------------------------------+
```

Existing Stage 2B staging runtime (`src/nmplugin/nvmtl_native_runtime.h/.c`) is
preserved untouched; the standalone orchestrator uses the distinct
`nvmtl_native_core_runtime_*` / `nvmtl_native_core_cmdbuf_*` symbol namespace.

---

## 2. Subsystem Wiring & Contracts

### 2.1 Runtime Lifecycle (`nvmtl_native_core_runtime_create` / `destroy`)
- Initializes `nvmtl_native_device` over the caller-provided
  `nvmtl_native_transport_ops` vtable, then brings up `nvmtl_native_cmdsched`
  (independent `NVMTL_NATIVE_QUEUE_GFX` and `NVMTL_NATIVE_QUEUE_COMPUTE` rings),
  per-queue `nvmtl_native_scratch` allocators (GFX11 Phoenix 780M geometry by
  default), and `nvmtl_native_sync` backed by a 4 KiB 64-bit-aligned timeline
  memory BO.
- When `cfg->isa_cache_dir` is non-empty, opens `nvmtl_native_isa_cache` with
  the Wave32 interlock (`isa_cache_require_wave32=1` default) and optionally
  runs startup prewarm (`isa_cache_auto_prewarm=1`), uploading validated recent
  GFX11 ISA entries directly into resident executable BOs.
- Teardown performs a best-effort completion poll if healthy, destroys the
  scheduler first (releasing all in-flight BO pins), flushes and closes the ISA
  cache prewarm index, unrefs all pipeline ISA BOs, heap backing BOs, active
  and deferred scratch BOs, and sync memory BO, and finally destroys the device
  with zero leaked BOs or host memory.

### 2.2 Pipeline Resolution & Standalone ISA Disk Cache
- `nvmtl_native_core_runtime_resolve_pipeline()` computes the deterministic
  256-bit SHA-256 cache key via `nvmtl_isa_cache_compute_key()`:
  1. **Resident hit** (including startup-prewarmed pipelines): increments
     refcount and returns the existing handle with zero disk I/O and zero
     compiler invocations.
  2. **Disk cache hit**: loads and CRC-32-validates the `.nmisa` entry via
     `nvmtl_isa_cache_load()`, uploads ISA bytes into a 4 KiB-aligned device
     BO, and caches the resident entry.
  3. **Cache miss**: invokes the pluggable `nvmtl_native_core_compile_fn`
     callback, validates key-preimage consistency and Wave32 policy, persists
     atomically into `nvmtl_native_isa_cache` (`temp + fsync + rename`), and
     uploads the executable ISA BO.

### 2.3 `MTLHeap` Sub-Allocation & EOP Fence Retirement
- `nvmtl_native_core_runtime_create_heap()` allocates a backing GPUVM BO from
  `nvmtl_native_device` and wraps it in `nvmtl_heap` (`Automatic` or
  `Placement`), bound to an owner queue (`GFX` or `COMPUTE`).
- `nvmtl_native_core_cmdbuf_encode_use_heap_alloc()` pins the heap's backing BO
  for the command buffer's EOP lifetime and advances the sub-allocation's
  `last_used_fence` to the committed submission sequence on commit.
- Freeing a sub-allocation via `nvmtl_native_core_runtime_free_to_heap()` while
  its `last_used_fence > completed_seq` parks the range in the deferred
  retirement queue; premature placement reuse fails closed with
  `NVMTL_CORE_RT_ERR_DEFERRED` until `poll()` or `wait()` observes the owner
  queue pass that EOP fence.

### 2.4 Command Buffer Recording, Scratch Auto-Growth & Cross-Queue Sync
- `nvmtl_native_core_cmdbuf_begin/end/commit/wait` manages an internal PM4 IB
  builder bounded by the scheduler's per-slot IB capacity minus the trailing
  8-dword 64-bit EOP `RELEASE_MEM` fence.
- `encode_bind_pipeline()`:
  - Pins the pipeline's ISA BO.
  - Inspects `scratch_bytes_per_wave`. When larger than the queue's high-water
    scratch ring, allocates a new 256B-aligned (4 KiB page-aligned) scratch BO
    via `nvmtl_native_device`, grows `nvmtl_native_scratch`, queues the replaced
    scratch BO for EOP-deferred unref if its prior `bound_fence > completed_seq`,
    pins the active scratch BO, and emits GFX11 `SPI_TMPRING_SIZE` +
    `SPI_GFX_SCRATCH_BASE_LO/HI` (GFX) or `COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI`
    + `COMPUTE_TMPRING_SIZE` (Compute) PM4 packets.
  - Pipelines with `scratch_bytes_per_wave == 0` emit zeroed scratch registers
    to clear stale state without disturbing the active high-water scratch BO.
- `encode_wait_event()` / `encode_signal_event()` / `encode_update_fence()` /
  `encode_wait_fence()` delegate to `nvmtl_native_sync`, emitting GFX11
  `WAIT_REG_MEM` / `WAIT_REG_MEM64`, `RELEASE_MEM`, and PWS/compute fence
  barriers while enforcing strict monotonicity, intra-queue fence scope, and
  fail-closed cycle/self-deadlock rejection (`NVMTL_CORE_RT_ERR_DEADLOCK`)
  before any IB modification or submission.
- `encode_emit_pm4_dwords()` validates GFX11 PM4 Type-3 packet framing
  atomically so existing compute (`nvmtl_pm4_compute`) and multi-pass render
  (`nvmtl_native_render_multipass`) packet streams integrate cleanly.

### 2.5 Polling, Hang Quarantine & Unified Telemetry
- `nvmtl_native_core_runtime_poll()` and `nvmtl_native_core_runtime_wait()`
  advance `nvmtl_native_cmdsched` completions (invoking completion callbacks in
  strict FIFO order per queue), unref retired old scratch BOs, retire deferred
  `MTLHeap` ranges, and retire completed `MTLEvent` signals.
- Consecutive `wait` timeouts hitting `hang_timeout_threshold` capture
  `nvmtl_native_hang_diag`, invoke `transport.reset_or_quarantine()`, and latch
  quarantine across device, scheduler, and runtime so all subsequent
  allocations, pipeline resolutions, command buffer begins/commits, and polls
  fail closed with `NVMTL_CORE_RT_ERR_DEVICE_LOST` while teardown remains safe.
- `nvmtl_native_core_runtime_get_stats()` returns a unified
  `nvmtl_native_core_runtime_stats` snapshot covering all six subsystems plus
  orchestrator pipeline/cache/scratch/heap/lifecycle counters.

---

## 3. Offline Verification Results

All checks executed strictly offline (`nice -n 15`, `-j2`, zero live GPU/IOKit
calls):

| Check | Command | Result |
| --- | --- | --- |
| ASan + UBSan end-to-end suite | `nice -n 15 make -j2 test-native-core-runtime` | **171 passed, 0 failed** (0 leaks, 0 UB) |
| Plugin umbrella syntax check | `nice -n 15 make check-nmplugin-compile` | **PASS** (0 errors) |
| Full `nmplugin` bundle build (temp output dir) | `OUT=<tmp> DRIVER_OUT=<tmp>/NVMTLDriver.new sh src/nmplugin/build.sh` | **PASS** (0 new warnings, temp dir removed) |
| Public repository privacy audit | `python3 .github/scripts/privacy_audit.py` | **0 violations** |

### Test Coverage (`tests/test_native_core_runtime.c`)
1. **Cold-start -> compile -> ISA disk cache -> destroy -> warm restart ->
   prewarm & direct disk hits**: verifies 0 compiler invocations on warm
   restarts (both auto-prewarm resident path and direct on-disk load path) and
   0 leaked BOs.
2. **Dynamic GFX11 scratch growth (`0 B -> 4 KiB/wave -> 16 KiB/wave`)**:
   verifies old 4 KiB scratch BO remains live and pinned while its submission
   is in flight, is freed exactly after its EOP fence completes, and subsequent
   smaller pipelines reuse the 16 KiB high-water ring.
3. **`MTLHeap` sub-allocation, `makeAliasable` tracked overlay, deferred
   retirement & Compute -> GFX `MTLEvent` handoff**: verifies `ERR_DEFERRED`
   blocks premature reuse until EOP completion, `ERR_FENCE_SCOPE` blocks
   cross-queue `MTLFence` misuse, and strict FIFO callback/signal retirement.
4. **Cross-queue & self-deadlock detection + malformed PM4 rejection**:
   verifies fail-closed `ERR_DEADLOCK` and `ERR_MALFORMED_PM4` with untouched
   IBs and 0 submissions.
5. **240-frame alternating Compute + GFX stress loop (480 submissions)**:
   verifies ring wrap, heap churn coalescing (480/480 deferred retirements),
   480/480 event signal retirements, and 0 ASan/BO leaks.
6. **Simulated GPU hang -> structured diagnostics -> quarantine propagation**:
   verifies timeout-to-threshold transition, `nvmtl_native_hang_diag` capture,
   fail-closed `ERR_DEVICE_LOST` across all post-quarantine APIs, and
   zero-leak teardown.
