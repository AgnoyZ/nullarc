# Native Metal Standalone Device Layer & Command Scheduler (Item 186 / P8-1)

Status: **offline pure-C11 foundation, unit-tested under ASan + UBSan.**
The module is standalone and intentionally **not wired into the live runtime
paths yet** (`NVMTLObjects.m`, `nvmtl_vk.c`, native compute/render callers) to
keep parallel native-Metal work conflict-free. No live GPU work, kext, bundle,
AuxKC, EFI, NVRAM, `nvrm610.conf`, `NMTrustList.kext` or system file is touched
by this code or its tests. `kKextBuild` remains `36`.

## 1. Objective

Native Metal needs a direct PhxBringup submission path that does not depend on
Vulkan, RADV, or `VkQueue`. This module factors that path into two separable
pure-C11 layers:

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_device.h` | Transport ops vtable, capabilities, BO/GPUVM/budget/telemetry types, mirrored N48N wire contracts, deterministic mock transport API |
| `src/nmplugin/nvmtl_native_device.c` | Generation-tagged BO table, 48-bit GPUVM validation, overflow-safe wired/VRAM/ReBAR budgets, IOSurface pinning, fail-closed device-lost quarantine, PhxBringup descriptor translation, mock transport |
| `src/nmplugin/nvmtl_native_cmdsched.h` | GFX + Compute multi-queue scheduler types, EOP fence emitter, submit/poll/wait/diagnostic API |
| `src/nmplugin/nvmtl_native_cmdsched.c` | Per-queue rings/fences, PM4 Type-3 IB validation, BO pinning, trailing 64-bit RELEASE_MEM emission, dependency waits, FIFO retirement callbacks, hang diagnostics + quarantine |
| `tests/test_native_device_cmdsched.c` | Synthetic ASan + UBSan offline test suite (29,778 checks) |
| `Makefile` | `test-native-device-cmdsched` target + wiring at the end of `TESTS` |
| `src/nmplugin/build.sh` | Compiles/links `nvmtl_native_device.o` and `nvmtl_native_cmdsched.o` at the end of the source/link lists |

Both implementation files include only the C standard library (`stdint.h`,
`stddef.h`, `stdlib.h`, `string.h`, `stdio.h`, `limits.h`) and each other.
There is no Vulkan, RADV, Mesa runtime, IOKit, or Objective-C dependency.

## 2. Device Layer & GPUVM Transport Abstraction

### 2.1 Pluggable Transport Ops Vtable

`nvmtl_native_transport_ops` abstracts the live backend (`void *ctx` plus eight
callbacks, all must be non-NULL at `nvmtl_native_device_create()`):

| Callback | Contract |
| --- | --- |
| `bo_alloc(ctx, size, align, flags, &handle, &gpu_va, &cpu_ptr)` | Allocate a BO and return an opaque transport handle, 48-bit canonical GPUVA, optional CPU mapping |
| `bo_free(ctx, handle)` | Free a transport BO; must reject non-live handles |
| `bo_import_iosurface(ctx, surface_id, size, align, flags, &handle, &gpu_va)` | Import one IOSurface plane zero-copy (selector-23 style); no CPU mapping |
| `submit_ib(ctx, queue_kind, ib_va, ib_dwords, fence_va, fence_seq, &submit_id)` | Submit one IB on GFX/COMPUTE; trailing EOP fence writes `fence_seq` to `fence_va` |
| `query_fence(ctx, queue_kind, fence_va, &completed_seq)` | Non-blocking rollup of latest completed sequence |
| `wait_fence(ctx, queue_kind, fence_va, target_seq, timeout_ns)` | Return `0` when retired, `NVMTL_NATIVE_ERR_TIMEOUT` when still pending |
| `query_device_caps(ctx, &caps)` | Report GFX1103 CU count, wave32/64, VRAM/UMA wired budgets, IB/ring/doorbell/fence limits, VA windows |
| `reset_or_quarantine(ctx, queue_kind, reason_code)` | Fatal fault/hang notification; invoked once per quarantine transition |

Status values are negative Darwin errno-compatible codes:
`NVMTL_NATIVE_ERR_NOMEM == -12` (`-ENOMEM`), `ERR_INVALID == -22`,
`ERR_BUSY == -16`, `ERR_VA_OVERLAP == -48`, `ERR_TIMEOUT == -60`,
`ERR_STALE == -70`, `ERR_OVERFLOW == -84`, `ERR_DEVICE_LOST == -19`,
`ERR_TRANSPORT == -5`, `ERR_UNSUPPORTED == -45`.

`nvmtl_native_device_create()` fails closed on any missing callback, non-zero
reserved config flags, `query_device_caps` failure, non-GFX1103 identity
(`11.0.3`), zero CU count/`max_waves_per_cu`, `supports_wave32 != 1`,
malformed alignment/page/IB/ring/doorbell/fence/BO limits, partial or
non-canonical VA windows, `vram_visible_bytes > vram_bytes`, zero budgets, or
config limits exceeding hardware caps. Config budgets/per-BO caps that exceed
hardware caps are clamped overflow-safely; explicit `max_ib_dwords` or
`max_bos` above hardware limits are rejected. `query_caps` reports normalized
effective limits.

### 2.2 Optional Direct PhxBringup ('N48N') Descriptor

`nvmtl_phxbringup_transport_desc` mirrors the kernel ABI identity, selectors,
and wire struct layouts from `src/phxbringup/PhxNativeABI.h` without calling
IOKit:

* Selectors `NVMTL_PHXN_SEL_HELLO` (0) through `WAITSEQ` (8), plus
  `BOIMPORTHOST` (21), `SURF_GPU_MARK` (22), `SURF_SHARE` (23), `TOPOLOGY` (30).
* ABI constants: `uc_type = 'N48N'` (`0x4E34384E`), `abi_version = 1`,
  `abi_minor = 12`, `kext_build = 36`, `vmid = 8`, `max_ibs = 64`,
  `max_bos = 4096`, `fence_slots = 16`.
* Static-asserted wire struct sizes: `nvmtl_phxn_gem_create_in` 32 B,
  `nvmtl_phxn_gem_va` 64 B, `nvmtl_phxn_ctx` 16 B, `nvmtl_phxn_cs_ib` 32 B,
  `nvmtl_phxn_cs_in` 32 B, `nvmtl_phxn_info` 192 B.

Helpers:

* `nvmtl_phxbringup_desc_from_info(out_desc, info, cu_count, wave32, wave64)`
  validates the `QUERYINFO` snapshot (`abi_version`, `kext_build == 36`,
  `vmid`, `max_ibs`, `ring_size_dw >= 16`, `max_bos <= 4096`,
  `fence_slots <= 16`, budgets/VA windows) and fills the descriptor fields,
  leaving `ops` zeroed for the host shim to bind.
* `nvmtl_phxbringup_desc_to_caps(desc, out_caps)` validates the N48N identity
  (`kext_build != 36` returns `NVMTL_NATIVE_ERR_UNSUPPORTED`) and limits, and
  translates the descriptor into normalized GFX1103 capabilities.
* `nvmtl_native_device_config_from_phxbringup(desc, out_cfg)` validates caps
  and requires all eight transport ops to be bound.

### 2.3 BO Table, Handles, Pinning & Budgets

* **Generation-tagged handles:** `(generation << 32) | (slot_index + 1)`.
  The slot table starts with generation 1 and increments (skipping 0) on
  release. Stale/double-freed handles are rejected with `ERR_STALE` without
  touching the transport; refcount underflow and deferred double-unref are
  counted in `bo_free_stale_reject`.
* **Refcount + EOP pin lifecycle:** `bo_alloc`/import return refcount 1,
  pin count 0. `bo_unref` decrements; at 0 the BO is freed through
  `transport.bo_free` only when `pin_count == 0`. If a BO is unref'd while
  pinned (scheduler in-flight), it stays active with its GPUVA reserved until
  the last `bo_unpin()` releases it, at which point it is freed.
* **48-bit canonical GPUVM validation:** low half `[1, 2^47)` and high half
  `[0xFFFF8000_00000000, 2^64)`. Ranges are checked for zero/non-canonical
  start, power-of-two alignment (minimum 4 KiB, `>= 64 KiB` for tiled /
  `NVMTL_NATIVE_BO_SW_MODE24`), uint64 wrap, and crossing the low/high
  canonical hole. Transport-returned invalid or overlapping VAs are rolled
  back through `transport.bo_free` and rejected fail-closed.
* **VA overlap detection:** `[va, va+size)` is compared against every active
  slot; overlap returns `NVMTL_NATIVE_ERR_VA_OVERLAP` (`-48`) after rollback.
* **Budgets:** BO size is rounded up to its effective alignment and charged to
  either the wired budget (default, also IOSurface imports) or the VRAM/ReBAR
  budget (`NVMTL_NATIVE_BO_VRAM`). Budget checks use overflow-safe arithmetic
  (`bytes > limit || current > limit - bytes`) and fail closed with
  `NVMTL_NATIVE_ERR_NOMEM` (`-12`). Effective VRAM limit is
  `min(vram_bytes, vram_visible_bytes)` unless overridden (clamped) by config;
  wired limit is bounded by `min(gtt_bytes, wired_budget_bytes)` when both are
  reported.
* **IOSurface import:** `bo_import_iosurface` requires a nonzero `surface_id`,
  rejects `CPU_MAPPED`, forces `NVMTL_NATIVE_BO_IOSURFACE`, stores
  `surface_id`, returns `cpu_ptr == NULL`, and uses the same generation,
  overlap, budget and pin-until-EOP lifetime rules.
* **Telemetry & fault isolation:** counters include `bo_alloc_ok/fail`,
  `bo_free_ok/stale_reject/fail`, `iosurface_imports/fail`,
  `handle_stale_rejects`, `pin_underflow_rejects`,
  `wired_bytes_current/peak`, `vram_bytes_current/peak`,
  `va_overlap_rejects`, `va_invalid_rejects`, `alignment_rejects`,
  `budget_rejects`, `table_full_rejects`, `flag_rejects`, `submit_ok/fail`,
  `fence_query_ok/fail`, `fence_waits_ok/timeout/error`,
  `device_lost_count`, `quarantine_events`, `post_quarantine_rejects`. Once
  quarantined, alloc/import/pin/submit/query/wait return
  `NVMTL_NATIVE_ERR_DEVICE_LOST` without touching the transport; unpin/unref
  and destroy still clean up without leaks.

## 3. Native GFX + Compute Command Scheduler

### 3.1 Queue Architecture

`nvmtl_native_cmdsched` owns two independent queues:
`NVMTL_NATIVE_QUEUE_GFX` and `NVMTL_NATIVE_QUEUE_COMPUTE`. Each queue gets:

* A monotonic 64-bit timeline sequence starting at 1 (independent per queue).
* A dedicated 64-bit EOP fence BO (`NVMTL_NATIVE_BO_RING`, one page) whose
  GPUVA is the queue's `fence_va` (8-byte aligned).
* A CPU-mapped ring IB slab BO (`NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_RING`)
  containing `ring_slot_count` slots; each slot starts at `slot_stride_bytes`,
  a multiple of 256 bytes (64 dwords, GFX11 CP/MEC IB start alignment), and
  slot VA `ring_va + slot_index * slot_stride_bytes` is 256-byte aligned. The
  slab byte size is rounded up to device page granularity.

Config defaults (all validated fail-closed): `ring_slot_count` 8 (1..64),
`max_ib_dwords` min(device cap, 4096) (`>= 16`, includes the trailing 8-dword
fence), `max_pinned_bos` 32 (1..64), `retire_depth == ring_slot_count`
(1..128 and `>= ring_slot_count`), `hang_timeout_threshold` 2 (1..1024),
`default_timeout_ns` 1 s, reserved `flags == 0`. Scheduler creation rolls back
every previously allocated BO/array on any failure and rejects an already
quarantined device with `DEVICE_LOST`.

**Ring wrap / in-flight backpressure:** submission scans from `next_slot`
modulo `ring_slot_count` for a slot with `in_use == 0` and
`assigned_seq <= completed_seq`. Slots are marked `in_use` from transport
submit success until retirement; an in-flight slot is never overwritten. If
no slot is free the submission is rejected with `NVMTL_NATIVE_ERR_BUSY`
(`reject_ring_full++`, no sequence consumed, no pins taken, memory untouched).
Cursor wrap-around is counted in per-queue and global `ring_wraps`.

### 3.2 IB Validation and Trailing 64-bit EOP Fence

`nvmtl_native_cmdsched_submit()` validates fail-closed in this order:

1. Scheduler/device quarantine -> `reject_quarantined`, `DEVICE_LOST`.
2. Non-null IB with `ib_dwords > 0` (`reject_empty_ib`, `ERR_INVALID`).
3. `ib_dwords + 8 <= max_ib_dwords` (`reject_oversized_ib`, `ERR_OVERFLOW`).
4. GFX11 PM4 Type-3 framing walk (`reject_malformed_ib`, `ERR_INVALID`):
   rejects headers with type != 3, reserved opcode 0, truncated payload
   (`count` encodes payload dwords minus one), and the max-count NOP
   terminator `0xFFFF1000` (`op=0x10, count=0x3FFF`) which would swallow the
   trailing fence packet.
5. Referenced BO list presence/size (max 64) and live handle validation via
   `bo_get` (`reject_invalid_bo`; stale/foreign handles fail without consuming
   a sequence or pinning).
6. Optional cross-queue dependency `(dep_queue, dep_seq)`: must name the other
   queue, a nonzero sequence `<= dep_queue.last_submitted_seq`; resolved via
   `wait_seq()` (or immediately if already completed). Any failure returns the
   wait status and rejects the submission without consuming a sequence.
7. Slot allocation / backpressure.
8. Pin each referenced BO (`bo_pin`); any pin failure rolls back previously
   pinned handles.
9. Copy the user IB into the slot, append the 8-dword trailing EOP fence, and
   call `nvmtl_native_device_submit_ib()`. Transport failure rolls back pins
   and leaves the sequence/slot/retire queue unchanged.
10. Commit `last_submitted_seq`, slot ownership, retirement entry, and
    `pins_acquired += n_bo_handles`.

The trailing EOP fence emitter (`nvmtl_native_emit_eop_fence()`) matches the
validated GFX11 encodings in `nvmtl_pm4_gfx11_render.h`,
`nvmtl_native_render_g2.c`, and `nvmtl_pm4_compute.c`:

| Dword | GFX queue (`NVMTL_NATIVE_QUEUE_GFX`) | Compute queue (`NVMTL_NATIVE_QUEUE_COMPUTE`) |
| ---: | --- | --- |
| 0 | `0xC0064900` (`PKT3_RELEASE_MEM`, op `0x49`, 7 payload dwords) | `0xC0064900` |
| 1 | `0x00400528` (`BOTTOM_OF_PIPE_TS(40) | END_OF_PIPE(5)<<8 | SEQ_FORWARD(1)<<22`, non-PWS) | `0x06603514` (GCR flush/inv, SEQ forward) |
| 2 | `0x40000000` (`DATA_SEL(2)` = 64-bit write) | `0x40000000` |
| 3 | `fence_va & 0xFFFFFFFF` | `fence_va & 0xFFFFFFFF` |
| 4 | `fence_va >> 32` | `fence_va >> 32` |
| 5 | `fence_seq & 0xFFFFFFFF` | `fence_seq & 0xFFFFFFFF` |
| 6 | `fence_seq >> 32` | `fence_seq >> 32` |
| 7 | `0` | `0` |

The fence VA must be nonzero, 8-byte aligned, canonical 48-bit, and the range
`[fence_va, fence_va + 8)` must not wrap or cross the low canonical boundary.

### 3.3 Deferred Retirement, Polling & Callbacks

Each queue maintains a bounded FIFO retirement ring of up to `retire_depth`
entries holding `(submit_seq, ib_slot, ib_va, ib_dwords, pinned_bo_list,
callback, user_ctx)`. `nvmtl_native_cmdsched_poll_completions()` queries GFX
then COMPUTE fences, clamps observed sequences to `last_submitted_seq`,
advances `completed_seq` monotonically (resetting the consecutive-timeout
streak on progress), and retires entries with `seq <= completed_seq` in strict
FIFO order per queue: frees the IB slot, unpins each referenced BO (which may
physically release deferred-free BOs), increments `completed_submissions`, and
invokes callbacks with `NVMTL_NATIVE_OK` in sequence order. Queues retire
independently, so batched and cross-queue out-of-order completion is supported.

### 3.4 Watchdog, Hang Snapshot & Fail-Closed Quarantine

`nvmtl_native_cmdsched_wait_seq(queue, target_seq, timeout_ns)` requires
`1 <= target_seq <= last_submitted_seq` (otherwise `ERR_INVALID`,
`wait_errors++`). Already-completed targets return `OK` immediately; otherwise
it calls `transport.wait_fence`:

* Success re-queries the fence, advances retirement/callbacks, resets
  `consecutive_timeouts`, and increments `wait_ok`.
* Timeout performs one race-check query; if still pending it increments the
  queue's `consecutive_timeouts` and `wait_timeouts`. Below
  `hang_timeout_threshold` it returns `NVMTL_NATIVE_ERR_TIMEOUT`. At or above
  threshold it captures the first `nvmtl_native_hang_diag` snapshot, latches
  scheduler and device fail-closed quarantine (device `device_lost_count++`,
  `last_fault_queue`, `last_fault_reason = 4` WAIT_TIMEOUT), invokes
  `transport.reset_or_quarantine(dev, queue, NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT)`
  once, and returns `NVMTL_NATIVE_ERR_DEVICE_LOST`.
* Fatal transport `DEVICE_LOST` or an externally quarantined device latches
  the same state with `NVMTL_NATIVE_HANG_REASON_DEVICE_LOST`.

`nvmtl_native_hang_diag` fields: `queue_kind`, `wait_target_seq`,
`last_submitted_seq`, `last_completed_seq`, `stuck_submit_seq`, `stuck_ib_va`,
`stuck_ib_dwords` (includes trailing fence), `stuck_ib_slot`,
`pinned_bo_count` (stuck submission pins), `pending_pinned_total` (all pending
retirement pins on the queue), `consecutive_timeouts`, `timeout_threshold`,
`timeout_ns`, `failure_status`, `failure_reason` (`WAIT_TIMEOUT`,
`TRANSPORT_ERROR`, `DEVICE_LOST`, `EXPLICIT`), and sanitized
`failure_reason_text` (fixed strings only, no host paths/data). The first
snapshot is preserved across later failures. `nvmtl_native_cmdsched_quarantine()`
provides the explicit path with `NVMTL_NATIVE_HANG_REASON_EXPLICIT`.

After quarantine, submit (both queues), poll, wait, explicit quarantine again,
and device alloc/import/pin/submit/query/wait all fail closed with
`NVMTL_NATIVE_ERR_DEVICE_LOST` (`reject_quarantined` /
`post_quarantine_rejects` increment, transport untouched). Cleanup remains
safe: `nvmtl_native_cmdsched_destroy()` unpins every pending retirement entry
exactly once, cancels pending callbacks, and releases both queues' ring and
fence BOs, leaving `active_bos == 0`, `total_pins == 0`, zero live transport
BOs and zero ASan leaks even while quarantined.

### 3.5 Scheduler Telemetry

`nvmtl_native_cmdsched_stats` tracks `submits_ok`, `submits_rejected`,
`reject_empty_ib`, `reject_malformed_ib`, `reject_oversized_ib`,
`reject_invalid_bo`, `reject_ring_full`, `reject_dependency`,
`reject_quarantined`, `submits_fail_transport`, `completed_submissions`,
`callbacks_invoked`, `pins_acquired`, `pins_released`, `wait_ok`,
`wait_timeouts`, `wait_errors`, `dependencies_waited`, `hang_quarantines`,
`post_quarantine_rejects`, `ring_wraps`, `retire_unpin_errors`,
`retire_slot_errors`.

## 4. Deterministic In-Memory Mock Transport

`nvmtl_native_mock_transport` (`nvmtl_native_mock_init/cleanup/ops`) is a
stateful in-memory backend used only by offline tests:

* Default GFX1103 capabilities: 12 CUs, 32 waves/CU, wave32+wave64, 4 GiB
  VRAM / 4032 MiB ReBAR visible, 8 GiB GTT, 2 GiB wired budget, 131072 max IB
  dwords, 64 max IBs, 1M-dword ring limit, 16 doorbells, 16 fence slots,
  512 BO handles, 4 KiB page, 256 B ring alignment, 64 KiB tiled alignment,
  full low/high canonical VA windows.
* Monotonic low-canonical VA allocation from 4 GiB in 64 KiB strides, with
  one-shot `override_next_va`/`next_alloc_va` for invalid-VA and overlap tests.
* Bounded submit log (`nvmtl_native_mock_submit_nth`) recording submit ID,
  queue, IB VA/dwords, fence VA/sequence; per-queue current/completed fence
  sequences with manual (`nvmtl_native_mock_complete_up_to`) or auto
  completion and a `wait_completes_pending` forward-progress knob.
* Fault injection knobs for caps, alloc, free, import, submit, query, wait and
  reset plus call counters for verification.

## 5. Offline Test Suite & Verification

`tests/test_native_device_cmdsched.c` runs strictly on CPU under
`-std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined
-fno-sanitize-recover=all` with synthetic fixtures only:

```sh
nice -n 15 make -j2 test-native-device-cmdsched
nice -n 15 make check-nmplugin-compile
tmp=$(mktemp -d)
nice -n 15 env OUT="$tmp/obj" DRIVER_OUT="$tmp/NVMTLDriver.new" \
    ./src/nmplugin/build.sh "$HOME/gpu/Vulkan-Headers/include"
rm -rf "$tmp"
python3 .github/scripts/privacy_audit.py
```

Coverage (12 test groups, 29,778 assertions):

1. Device init/teardown, capability validation (GFX IP, CU count, wave32/64,
   waves, page/IB/BO limits, VA windows, budgets), missing-vtable-callback
   rejection for all eight ops, `query_device_caps` failure, config overrides,
   and destroy freeing live/pinned BOs.
2. PhxBringup descriptor wire sizes, `QUERYINFO` -> descriptor -> caps
   translation, config binding, missing-op rejection, ABI identity/build
   (`kext_build=37` refused) and limits drift rejection.
3. 48-bit canonical VA helper bounds, alignment, low/high half crossing and
   uint64 wrap.
4. BO alloc/get/ref/unref/double-free/stale-generation reuse, refcount and pin
   underflow, pin-until-unpin deferred physical free, alignment/64 KiB tiled
   rules, overflow, wired budget exact `-ENOMEM`, VRAM/ReBAR budget rejection,
   VA overlap/adjacent ranges, invalid/overlap rollback with transport free,
   IOSurface tagging/import/rollback/pin lifetime, transport failure telemetry,
   table-full handling.
5. GFX & COMPUTE queue allocation (fence + ring BOs, alignment, distinct VA),
   direct EOP packet encoding checks for GFX and MEC, byte-exact trailing fence
   in mock ring memory, independent sequence spaces, GFM/Compute slot strides,
   poll completion and callbacks.
6. Ring wrap-around backpressure: full ring returns `BUSY` without overwriting
   in-flight slot memory, retirement recycles slot 0, 256-byte stride, FIFO
   callbacks, pin release counts.
7. IB validation: NULL/empty, oversized (`user + 8 > max`), exact boundary,
   non-Type-3, truncated packets (first/last), reserved opcode 0, max-count NOP
   terminator, trailing garbage, `RELEASE_MEM` payload mismatch, valid
   multi-packet IB, BO list NULL/too-many/stale, transport submit failure
   rollback.
8. Deferred retirement, strict per-queue FIFO callbacks, batched GFX
   completion, out-of-order compute completion, deferred BO/import physical
   release at EOP unpin, stale rejection after free.
9. Cross-queue dependency rejection (same queue/bad queue/zero/unsubmitted),
   dependency timeout without sequence consumption or pins, forward-progress
   dependency wait retiring GFX first and submitting COMPUTE afterwards,
   already-completed dependency path.
10. Consecutive timeout threshold: first timeout returns `TIMEOUT` with no
    quarantine; threshold breach returns `DEVICE_LOST`, captures complete
    `nvmtl_native_hang_diag` (queue, sequences, stuck slot VA/dwords, pin
    counts, threshold, timeout, status/reason), latches device quarantine,
    invokes transport reset once, fails closed all later operations, and
    destroys cleanly with zero leaks/pins/live BOs.
11. Threshold=1, explicit scheduler quarantine, idempotent device quarantine,
    scheduler creation on quarantined device, external device quarantine
    latch/cleanup.
12. High-iteration stress: 1,200 GFX + 1,200 COMPUTE submissions (2,400 total)
    with a 2-slot ring (1,200 ring wraps, 2,396 backpressure `BUSY` hits),
    immediate `bo_unref` after each submit (deferred free), FIFO callbacks and
    final zero-leak/zero-pin cleanup.

Observed verification results (offline, no live GPU):

* `nice -n 15 make -j2 test-native-device-cmdsched`:
  `test_native_device_cmdsched: OK (29778 checks passed)` under ASan + UBSan
  with leak detection, zero sanitizer findings.
* `nice -n 15 make check-nmplugin-compile`: exit 0,
  `check-nmplugin-compile: OK (NVMTLDevice.m + nvmtl_vk.c, syntax only, no
  bundle written)` (pre-existing 404 warnings in untouched Objective-C/C
  files; new C files compile with zero warnings under `-Wall -Wextra -Werror`).
* Full `src/nmplugin/build.sh` into a temporary `OUT`/`DRIVER_OUT`: exit 0,
  compiled `nvmtl_native_device.o` and `nvmtl_native_cmdsched.o` and linked
  `NVMTLDriver.new` (temporary directory removed afterward; no live install).
* `python3 .github/scripts/privacy_audit.py`: `privacy_audit: OK (full tracked
  repo, 1726 file(s) scanned, 0 violations)`.

## 6. Scope Boundaries & Future Wiring

* **Offline only:** no Metal/Vulkan/IOKit calls, no live device open, no GPU
  submissions; unit tests never authorize a hardware acceptance claim.
* **No runtime callers in this PR:** `src/nmplugin/NVMTLObjects.m`,
  `src/nmplugin/nvmtl_vk.c`, `src/air_nir/*`, other workers' native files and
  all legacy PhxBringup sources are untouched. `kKextBuild` stays `36`.
* **Future integration points:** a live PhxBringup shim binds its direct N48N
  selectors to `nvmtl_native_transport_ops`, populates the descriptor via
  `nvmtl_phxbringup_desc_from_info()`, creates the native device and command
  scheduler, and submits native GFX/compute IBs through
  `nvmtl_native_cmdsched_submit()` while polling or waiting through the same
  scheduler API without routing through RADV or `VkQueue`.
