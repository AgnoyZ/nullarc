# Item 332 — Native 3E independent resource management (Buffer / Texture / Heap)

- **Status:** CPU-only source + offline tests + documentation. No GPU submission, no IOKit/live
  probe, no Metal/Vulkan/RADV/Turnip/LLVM/metal2vulkan runtime, no build/sign/install, no
  deployment/reboot, no merge. No public file, Makefile, CI registration, default path or other
  task directory is modified.
- **Baseline:** `origin/main` = `b8d39de` (Merge PR #282 `item326-air-triangle`).
- **Branch / PR:** `AgnoyZ/item332-native-resources` -> `main` (see PR record at the end of this
  file once pushed).
- **New files (only these):**
  - `src/native/resources/nullarc_native_resources.h` — C ABI v1 public contract.
  - `src/native/resources/nullarc_native_resources.c` — pure-C11 resource manager core.
  - `src/native/resources/nullarc_native_resources_device.c` — real adapter over the existing
    `nvmtl_native_device` BO/GPUVA interface.
  - `tests/test_item332_native_resources.c` — real-module link tests (existing
    `nvmtl_native_device.c` + offline mock transport + `nvmtl_native_heap.c`).
  - `tests/test_item332_native_resources_inject.c` — injected-provider fault/capacity tests.
  - `tests/test_item332_native_resources.py` — reproducible build, link, nm/otool dependency audit.
  - `tests/run_item332_native_resources.sh` — standalone offline runner.
  - `docs/item332-native-resources.md` — this record.

## 1. Review of existing contracts and reuse (3A–3C and native foundation)

Checked before implementation; nothing from those layers is duplicated or modified:

| Existing contract / module | What 3E reuses | What 3E does **not** change |
|---|---|---|
| Stage 3A `nvmtl_g2_pipeline_shape` / `nvmtl_g2_backend_ops` (`docs/item304-native-g2-backend-ops-stage3a.md`) | Opaque-handle / fail-closed / checked-boundary style; 32-bit generation convention; no prebuilt untrusted handoff | No pipeline shape, descriptor normalization or backend-ops change |
| Stage 3B `nvmtl_g2_runtime_adapter` (`docs/item309-g2-stage3b-runtime-adapter.md`) | Adapter isolation pattern (pure core + thin in-tree adapter, typed callbacks) | No adapter or capture producer change |
| Stage 3C runtime wiring (`docs/item315-g2-runtime-draw-stage3c.md`) | Rejection/fallback discipline and commit-before-use ordering | No G2 runtime, gate, capture or emitter change |
| `nvmtl_native_device.h/.c` (BO/GPUVA layer) | `nvmtl_native_device_bo_alloc/bo_import_iosurface/bo_unref/bo_pin/bo_unpin` and `nvmtl_native_va_validate_range` through `nullarc_native_res_device_ops_native_device()` | No new hardware allocator, no device/transport/IOKit code |
| `nvmtl_native_heap.h/.c` (GPUVM sub-allocator) | Heap backing range, automatic/placement allocation, `make_aliasable`, tracked/untracked hazard rules, EOP-deferred free and `validate` invariants | No duplicate heap or alias implementation |
| `nvmtl_native_cmdsched.h` / `nvmtl_native_sync.h` / `nvmtl_native_core_runtime.h` | Existing concepts of per-queue EOP sequence, pin/unpin and deferred retirement; queue/seq addressing matches the shared 3D/3F/3G boundary | Not wired; no queue scheduler, sync or completion engine added here |
| `nvmtl_native_iosurface_vmidb.h/.c`, `nvmtl_native_phx_transport.h`, present/VCN zero-copy paths, Item 308 buffer-lifetime ownership (`docs/item308-buffer-lifetime.md`) | IOSurface ownership boundary semantics (caller owns surface pages; driver releases BO first, callback once after GPU use and BO release) | Zero-copy and video paths untouched; legacy VMID-B cache and Phx transport are not referenced or modified |
| 3G contract reviewed in the adjacent task worktree (`src/native/sync/nullarc_native_sync.h`, Item 334) | Identical handle encoding `(generation << 32) | index`, non-zero generation, non-zero queue id + per-queue increasing non-zero seq, terminal state/reason numeric parity, `validate_resource` / `resource_retire` callback shapes | 3E does not include or link the 3G files; integration is through the wrappers in §3 |

## 2. Boundary and C ABI (`src/native/resources/nullarc_native_resources.h`)

- **Unified C ABI v1**, pure C11 + existing `nvmtl_native_device.h` / `nvmtl_native_heap.h` types
  (`nvmtl_native_status`, `nvmtl_native_bo_info`, `nvmtl_native_bo_*` flags,
  `nvmtl_heap_type`, `nvmtl_heap_hazard_mode`, `nvmtl_heap_stats`).
- **Resource handle:** non-zero `uint64_t`; generation in bits 63..32 (never 0), slot index in
  bits 31..0. Helpers `nullarc_native_res_handle_make/index/generation/is_valid` are
  byte-for-byte compatible with 3G's `nullarc_native_resource_handle_make()`. A handle is valid
  only while its slot is active with the matching generation; physical reclaim bumps the
  generation (skipping 0), so reused slots never revive an old handle.
- **Kinds:** `BUFFER`, `TEXTURE`, `HEAP`. Typed APIs reject a valid handle of the wrong kind with
  `INVALID`. Malformed handles (0, generation 0, index beyond table) return `INVALID`; inactive or
  generation-mismatched handles return `STALE`.
- **Submission location:** non-zero `uint64_t queue_id` + non-zero per-queue non-decreasing
  `uint64_t seq` (equal seq is allowed for additional resources of the same submission). Heap and
  heap sub-allocation usage is bound to the heap's `owner_queue_id`; standalone buffers/textures
  may be used on any queue.
- **Status codes:** negative errno-compatible values; shared values equal `nvmtl_native_status`
  (`INVALID=-22`, `NOMEM=-12`, `BUSY=-16`, `OVERFLOW=-84`, `STALE=-70`, `UNSUPPORTED=-45`,
  `DEVICE_LOST=-19`, `TRANSPORT=-5`) plus resource-specific `OOB=-34`, `ALIAS=-17`, `ORDER=-33`,
  `CAPACITY=-28`, `SURFACE=-71`.

### API summary

| Area | Functions |
|---|---|
| Lifecycle | `nullarc_native_res_config_init`, `manager_create`, `manager_destroy`, `get_stats`, `abi_version`, `status_name`, `kind_name`, `state_name` |
| Handles | `handle_make`, `handle_index`, `handle_generation`, `handle_is_valid` |
| Buffers | `buffer_create`, `buffer_import_iosurface`, `buffer_validate_range` |
| Textures | `texture_create`, `texture_import_iosurface`, `pixel_format_query`, `texture_subresource`, `texture_validate_region` |
| Heaps | `heap_create`, `heap_query`, `heap_validate_range`, `heap_alloc_buffer`, `heap_place_buffer`, `heap_alloc_texture`, `heap_place_texture`, `heap_make_aliasable` |
| Ownership / leases | `retain`, `release`, `validate`, `query`, `lease_acquire`, `lease_release`, `lease_describe` |
| In-flight / completion | `submission_acquire`, `notify_completion`, `retire_submission_resource`, `sync_validate_resource` |
| Provider adapter | `nullarc_native_res_device_ops_native_device(nvmtl_native_device *)` |

## 3. Ownership, leases, deferred reclaim and adjacency integration

### 3.1 Resource lifecycle

- `create` / `import` returns `user_refs = 1`, state `LIVE`. `release` decrements `user_refs`;
  reaching 0 moves the slot to `CLOSING`.
- Physical reclaim requires `user_refs == 0 && lease_count == 0 && in_flight_count == 0` (and for
  a heap: `child_count == 0`, zero live/deferred sub-allocations and `nvmtl_heap_validate`).
  On reclaim: standalone/imported BO is `bo_unref`'d, heap child is freed with
  `nvmtl_heap_free`, heap backing BO is unref'd, the slot generation is bumped and the optional
  reclaim callback fires.
- `retain` and `lease_acquire` require `LIVE`. While `CLOSING`, existing leases keep the resource
  valid (`validate` returns OK only for `LIVE` or `CLOSING` with an active lease) and allow a
  plan-held resource to be submitted; new retain/lease operations return `STALE`.
- `submission_acquire(bindings, count)` is atomic: it validates descriptors/ranges/queue
  ownership/sequence/duplicates/capacity and pins every BO (`bo_pin`; heap child also updates
  `nvmtl_heap_use(alloc_id, seq)`) before recording `(queue_id, seq)` usage entries. Any failure
  unpins and removes all entries recorded by that call.
- `notify_completion(queue_id, completed_seq)` is a per-queue monotonic watermark: lower seq is
  `ORDER`, equal seq is idempotent OK, retired usages `seq <= completed_seq` are unpinned and
  removed, then heaps owned by that queue advance `nvmtl_heap_complete_fence()` and eligible
  resources heaps are reclaimed. Deferred heap ranges (`nvmtl_heap` parks ranges with
  `last_used_fence > completed_fence`; placement allocations reserve `max_seq_seen + 1` as their
  initial owner fence for tracked alias ordering) become reusable only after the watermark passes.
- `retire_submission_resource(handle, queue_id, seq, terminal_state, reason)` retires exactly one
  resource's in-flight entry at a terminal state (`SUCCESS=3`, `UNSUBMITTED=4`, `TERMINATED=5`,
  numeric parity with 3G). It supports out-of-order terminal events per resource; an unknown,
  duplicate or already-watermarked entry returns `STALE`. Heap deferred fences still advance via
  `notify_completion()` (queue watermark / 3G `queue_progress`).

### 3.2 Typed callbacks to adjacent layers

- **3D queue -> 3E:** 3D owns queues and picks non-zero `queue_id`. Before/at submit it calls
  `nullarc_native_res_submission_acquire(manager, queue_id, seq, bindings, count)` with a
  `nullarc_native_res_binding { handle, offset, size }` per resource (`size == 0` = whole
  resource, requires `offset == 0`). On queue progress it calls
  `nullarc_native_res_notify_completion(manager, queue_id, resolved_through_seq)`. 3D supplies
  no allocator; BO/GPUVA comes from the existing `nvmtl_native_device` layer.
- **3F immutable plan -> 3E:** 3F holds `nullarc_native_res_lease` handles acquired via
  `nullarc_native_res_lease_acquire()` while building the immutable plan, reads resource GPUVA
  ranges via `lease_describe()` / `texture_subresource()` / `texture_validate_region()` /
  `buffer_validate_range()`, and releases leases on plan retirement. 3E stores no mutable plan
  state.
- **3G completion/notification -> 3E:** typed callback wiring (no 3G header dependency in 3E):

  ```c
  /* 3G nullarc_native_sync_ops.validate_resource */
  int validate_resource(void *ctx, nullarc_native_resource_handle h) {
      return nullarc_native_res_sync_validate_resource(ctx, h); /* 0 valid, -1 reject */
  }
  /* 3G nullarc_native_sync_ops.resource_retire */
  void resource_retire(void *ctx, nullarc_native_resource_handle h,
                       const nullarc_native_retirement *r) {
      (void)nullarc_native_res_retire_submission_resource(
          (nullarc_native_res_manager *)ctx, h, r->queue_id, r->seq,
          (uint32_t)r->state, (uint32_t)r->reason);
  }
  /* 3G nullarc_native_sync_ops.queue_progress */
  void queue_progress(void *ctx, const nullarc_native_queue_progress *p) {
      (void)nullarc_native_res_notify_completion(
          (nullarc_native_res_manager *)ctx, p->queue_id, p->resolved_through_seq);
  }
  ```

  If 3D/3F/3G share one `sync_ops.ctx`, provide a small per-layer context router; 3E's
  callbacks receive the 3E manager pointer as `ctx`. `IN_FLIGHT_UNKNOWN` timeouts do not
  invoke `resource_retire` in 3G, so 3E keeps the pin/in-flight reference alive until an
  authoritative terminal event.
- **3E -> 3D/3F/3G notifications:** optional `nullarc_native_res_reclaim_fn` receives a typed
  `nullarc_native_res_reclaim_event` (`abi_version`, `struct_size`, `handle` already invalidated,
  `kind`, `IMMEDIATE`/`DEFERRED`/`DESTROY`, `queue_id`, `seq`, terminal state/reason). Callbacks
  are caller-serialized and invoked after the slot is finalized; they may perform read-only
  queries (the reclaimed handle is `STALE` inside the callback) but must not re-entrantly mutate
  the manager.
- **3E -> device/BO/GPUVA:** `nullarc_native_res_device_ops` holds six typed callbacks
  (`bo_alloc`, `bo_import_iosurface`, `bo_unref`, `bo_pin`, `bo_unpin`, `va_validate`) matching
  the existing `nvmtl_native_device_*` signatures. `nullarc_native_res_device_ops_native_device()`
  binds them to the real existing device module; no hardware allocator is reimplemented.

### 3.3 IOSurface import ownership and release boundary

- `buffer_import_iosurface` and `texture_import_iosurface` accept a non-zero `surface_id`,
  `plane == 0` (SurfaceShare v1 plane-0 contract), linear layout only for textures (`TILED`
  rejected), no `CPU_MAPPED` flag and no caller-supplied `IOSURFACE` flag. The device import adds
  `NVMTL_NATIVE_BO_IOSURFACE`. The returned BO must have no CPU mapping, a matching `surface_id`
  and a validated GPUVA.
- Boundary callbacks `nullarc_native_res_iosurface_ops { retain, release }` (both required for
  import): `retain(surface_id, plane)` runs **once after** the imported BO is installed; if it
  refuses, the BO is unref'd immediately and `release` is **never** called. On normal final
  reclaim (after user release, leases, in-flight submissions and pins are all retired) the BO is
  `bo_unref`'d first and `release(surface_id, plane)` runs **once after** the BO release succeeds.
  If the BO unref fails, the manager fails closed: it does not release the caller surface and
  counts `iosurface_release_skipped`. On manager destroy any still-imported resource follows the
  same order.
- The resource manager owns only the driver BO reference and the surface retain reference for the
  resource lifetime; the caller owns the IOSurface object/pages and must keep them valid until
  `release` fires. The existing zero-copy present/video paths and the
  `nvmtl_native_iosurface_vmidb` cache are not modified; a production integration can back the
  import callback with the existing device/transport path without changing those modules.

## 4. Verification

All commands are offline CPU-only. Run one compile at a time (`nice -n 15`, single-threaded);
do not run full-repository CI from this task.

```sh
nice -n 15 sh tests/run_item332_native_resources.sh
# or directly:
nice -n 15 python3 -B tests/test_item332_native_resources.py
```

The Python runner performs and reports:

1. **Source/include/wiring audit** — only the three production files under `src/native/resources/`
   with allowlisted includes and no forbidden tokens; no references in `src/nmplugin`, `Makefile`,
   `tools/nullarc_offline_ci.py` or `src/nmplugin/build.sh`; only allowed worktree paths changed.
2. **Clean-object dependency audit** — compiles production `.c` with `-O2 -Wall -Wextra -Werror`
   and checks `nm -u` against a strict allowlist:
   - core: libc `calloc/free/memset/memcpy` + existing `nvmtl_heap_*` symbols only;
   - adapter: existing `nvmtl_native_device_bo_*` + `nvmtl_native_va_validate_range` only;
   - exported ABI symbols all present, no `vk`/`LLVM`/`RADV`/`Turnip`/`metal2vulkan`/`dlopen`
     symbols.
3. **Real-module link + run (ASan + UBSan, `-fno-sanitize-recover=all`)** — links the production
   core + adapter + existing `src/nmplugin/nvmtl_native_device.c` (with
   `nvmtl_native_mock_transport`, deterministic offline) + `src/nmplugin/nvmtl_native_heap.c`;
   checks linked real symbols (`nvmtl_native_device_bo_alloc`, `nvmtl_native_device_bo_import_iosurface`,
   `nvmtl_native_va_validate_range`, `nvmtl_heap_init`, `nvmtl_heap_alloc_placement`, resource API).
   Covers handle generation/stale/wrong-kind, slot reuse, buffer/OOB/overflow/provider failure,
   texture layout/mips/layers/depth/regions/overflow, heap automatic/placement/aliasable/tracked/
   untracked aliasing/deferred ranges/owner queues/OOM/BUSY reuse, leases, submission batch atomicity,
   partial/out-of-order completion, 3G bridge callbacks, `UINT64_MAX` sequence, IOSurface import
   ownership/release ordering/failures, and deterministic manager destroy with zero BO/pin leaks.
4. **Injected-provider link + run (ASan + UBSan)** — production core + existing
   `nvmtl_native_heap.c` + a stateful fault-injecting BO/GPUVA double (no `nvmtl_native_device.c`):
   config/callback validation, invalid descriptors make zero provider calls, table capacities
   (resources/leases/usages/queues + heap-create BO rollback), provider failures
   (`bo_alloc`/`va_validate`/bad VA/unref/pin/unpin), atomic pin rollback, surface retain/unref
   boundary, placement fence overflow at `UINT64_MAX`, wrong-queue heap child rejection, reclaim
   callback reentrancy.
5. **`otool -L` dependency audit** — both binaries link only system/runtime libraries; zero
   Vulkan, RADV, Turnip, Mesa, metal2vulkan, LLVM, translator, Metal framework, IOKit or
   IOSurface framework dependencies.

Expected summary:

```text
Item 332 (3E) native resources offline suite
  source/include/wiring audit: OK
  clean-object dependency audit: OK (...)
  [real-module link] resources core + device adapter + existing nvmtl_native_device.c (offline mock transport) + nvmtl_native_heap.c
  [real-module] Item332 native resources (real modules + device mock transport): <N> checks, 0 failures
  [injected-provider link] resources core + existing nvmtl_native_heap.c + fault-injecting BO/GPUVA double (no device module)
  [injected-provider] Item332 native resources (injected provider faults): <M> checks, 0 failures
  otool -L ...
  real linked-symbol proof: 7 real symbols present
Item 332 offline suite: PASS (offline CPU only; not a hardware/driver acceptance claim)
```

### Injected tests vs production capability

- **Production code linked and exercised:** `src/native/resources/*` (the actual 3E module), the
  existing `nvmtl_native_device` BO/GPUVA module and the existing `nvmtl_native_heap` sub-allocator.
- **Test doubles (not production capability):** the existing offline `nvmtl_native_mock_transport`
  behind `nvmtl_native_device` (in-memory BO table, no IOKit/GPU) and the injected fake BO/GPUVA
  double in the second binary. No real GPU, VCN, IOSurface, VMID-B/transport, Metal plugin or
  hardware path was executed. Passing these tests is **not** whole-driver acceptance and does not
  validate hardware allocation, real selector-23 import, GPU memory safety or live driver behavior.

## 5. Limitations and non-claims

- 3D queue, 3F immutable plan and 3G sync/completion are parallel task layers; this worktree
  contains only 3E. Integration wrappers are documented in §3.2, but circular/default wiring into
  `Makefile`, `tools/nullarc_offline_ci.py`, `src/nmplugin/build.sh` or default device paths is
  intentionally not done.
- Texture layout is a deterministic linear/mip/layer/depth byte layout with 256-byte row
  alignment; `TILED` currently enforces 64 KiB alignment/flag policy and does not implement a
  hardware swizzle or a GFX11 texture descriptor encoder. That belongs to 3F/plan/emitter layers.
- Heap sub-allocation and aliasing reuse `nvmtl_heap` limits (256 B granule, 256 B–64 KiB align,
  128 live allocations/deferred entries per heap). `nvmtl_native_res_retire_submission_resource`
  does not itself advance a heap's contiguous `completed_fence`; the queue watermark
  (`notify_completion`, fed by 3G `queue_progress`) does, matching 3G's out-of-order terminal
  events and contiguous `resolved_through_seq`.
- Placement allocations reserve the owner queue's next sequence (`max_seq_seen + 1`) as their
  initial fence for tracked-alias ordering; releasing a never-submitted placement allocation can
  therefore stay deferred until that owner queue watermark advances. This mirrors the existing
  `nvmtl_native_core_runtime` owner-fence pattern and is covered by the alias/deferred tests.
- Caller-serialized, no internal mutex/atomics (consistent with `nvmtl_native_device` /
  `nvmtl_native_heap`); multi-threaded use requires external serialization. Reclaim callbacks are
  invoked synchronously and must not re-entrantly mutate the manager.
- `nullarc_native_res_retire_submission_resource` requires the matching
  `submission_acquire(queue_id, seq, ...)` to have been recorded; otherwise it fails closed STALE.
- No live hardware, deployment, signing, kext/AuxKC, boot-arg, gate default, `kKextBuild=36` or
  Wave32 interlock change; no merge or force push.

## 6. Pull request record

- **PR:** #289 `item332: native 3E independent resource management`
  <https://github.com/AgnoyZ/nullarc/pull/289> (base `main`, head
  `AgnoyZ/item332-native-resources`, baseline `b8d39de`).
- **Verified locally (2026-12-27, offline CPU only):** source/include/wiring audit OK; clean-object
  nm audit OK (core 16 undefined libc+heap symbols, adapter 6 undefined device/GPUVA symbols,
  40 exports / 36 required ABI); real-module link suite 383 checks / 0 failures; injected-provider
  suite 147 checks / 0 failures; both binaries `otool -L` show only system/sanitizer runtime
  libraries with zero forbidden dependencies. GitHub reports `MERGEABLE` / `CLEAN` with no status
  checks configured.
- **Hardware / deployment:** none performed or claimed.
