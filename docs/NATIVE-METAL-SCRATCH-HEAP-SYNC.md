# Native Metal Core Runtime Foundations: GFX11 Dynamic Scratch, `MTLHeap` Sub-Allocator & Cross-Queue Sync (Item 184 / P7-2)

Pure-C11, strictly offline runtime foundations for Native Metal workloads
(`llama.cpp`, `MLX`, CoreImage, games) without RADV. These three modules are
self-contained translation units under `src/nmplugin/` with fixed-capacity
tables, zero dynamic allocation, zero UB and no device/ring/I/O side effects.
No live GPU submission or system state is touched; `kKextBuild` remains `36`.

## Pillar 1 — GFX11 Dynamic Scratch (`nvmtl_native_scratch.h/.c`)

Verified against Mesa `gfx11.json`, `cp_pm4_table_data_gfx11.json`,
`ac_cmdbuf_cp.c` and Linux `gc_11_0_0_sh_mask.h`.

### Registers and PM4 encoding

| Register | Offset | PM4 index | Layout |
| --- | --- | --- | --- |
| `SPI_TMPRING_SIZE` | `0x286E8` | context `0x1BA` | `WAVES[11:0] \| WAVESIZE[26:12]` |
| `SPI_GFX_SCRATCH_BASE_LO` | `0x286EC` | context `0x1BB` | `(uint32_t)(va >> 8)` |
| `SPI_GFX_SCRATCH_BASE_HI` | `0x286F0` | context `0x1BC` | `(va >> 40) & 0xFF` |
| `COMPUTE_DISPATCH_SCRATCH_BASE_LO` | `0xB840` | SH `0x210` | `(uint32_t)(va >> 8)` |
| `COMPUTE_DISPATCH_SCRATCH_BASE_HI` | `0xB844` | SH `0x211` | `(va >> 40) & 0xFF` |
| `COMPUTE_TMPRING_SIZE` | `0xB860` | SH `0x218` | `WAVES[11:0] \| WAVESIZE[26:12]` |

- **GFX11 field sizes:** `WAVES` is 12 bits (per shader engine on GFX11);
  `WAVESIZE` is **15 bits** (`[26:12]`, max `0x7FFF`, mask `0x07FFF000`) in
  256-byte units.
- **Odd stride:** per-wave bytes are rounded up to 256 B and ORed with `256`
  (`ac_compute_scratch_wavesize`), so `WAVESIZE = stride >> 8` and
  `stride = aligned_bytes_per_wave | 256`. Required backing bytes are
  `total_waves * stride`.
- **Phoenix 780M defaults:** `max_se=1`, `max_cu=12`, `simd_per_cu=2`,
  `max_waves_per_simd=16` → 384 resident waves; default scratch budget is
  256 MiB. Wave counts beyond capacity, 15-bit WAVESIZE overflow, unaligned or
  zero low-48 VAs, budget overflow and BO alias conflicts are refused
  fail-closed.
- **PM4 sequences (no FLAT_SCRATCH user-data SGPR needed on GFX11):**
  - Graphics (5 dwords): `SET_CONTEXT_REG(0x69, payload=4)` header `0xC0036900`,
    index `0x1BA`, then `TMPRING_SIZE`, `BASE_LO`, `BASE_HI`.
  - Compute (7 dwords): `SET_SH_REG(0x76, payload=3)|S` header `0xC0027602`,
    index `0x210`, `BASE_LO`, `BASE_HI`; then `SET_SH_REG(0x76, payload=2)|S`
    header `0xC0017602`, index `0x218`, `TMPRING_SIZE`.

### Allocator policy

- High-water reuse: a smaller request reuses the active BO without shrinking
  `WAVESIZE` or `WAVES` while in-flight fences may still reference it.
- Grow: candidate VAs are validated atomically (256 B alignment, nonzero
  low-48 bits, size ≥ required, ≤ budget, no overlap with active or retired
  BOs, retirement queue capacity ≤ 16). The replaced BO is freed immediately
  when `bound_fence <= completed_fence`, otherwise queued for deferred
  retirement keyed by `bound_fence` and released only when `complete_fence`
  reaches it.
- Disabled requests (`bytes_per_wave == 0`) emit zeroed scratch registers to
  clear stale state without disturbing an active BO.
- PM4 emission is atomic: capacity/validation errors leave the output buffer
  untouched and `*out_count = 0`.

## Pillar 2 — `MTLHeap` GPUVM Sub-Allocator (`nvmtl_native_heap.h/.c`)

Deterministic fixed-capacity GPUVM allocator modeling `MTLHeapTypeAutomatic`
and `MTLHeapTypePlacement`.

- **Granularity/alignment:** 256 B footprint rounding; power-of-two alignments
  from 256 B through 64 KiB (the GFX11 depth/stencil `SW_MODE=24` 64 KiB base
  alignment). First-fit over a sorted coalescing free-list preserves alignment.
- **Placement & aliasing:** explicit `offset` + `size` + alignment validation.
  Overlap with live non-aliasable memory is refused (`ERR_OVERLAP`), except
  direct untracked placement aliasing on a placement heap where the new and
  every overlapped allocation are `Untracked`. Overlap with live allocations
  marked `make_aliasable()` is allowed:
  - `Tracked`: requires the new fence to be strictly greater than every
    overlapped allocation's nonzero `last_used_fence`, else `ERR_HAZARD`.
  - `Untracked`: bypasses fence ordering (application responsibility).
  Overlapping allocations are marked `aliased = 1` with a shared nonzero
  `alias_group`; overlays never double-count physical bytes.
- **EOP-fence deferred retirement:** `free()` with `last_used_fence >
  completed_fence` parks the range in the deferred queue. Deferred ranges are
  rejected by both automatic allocation and placement (`ERR_DEFERRED`) and are
  not returned to the free-list until `complete_fence()` reaches `retire_fence`.
  Retiring a range returns only the portion not still covered by another live
  allocation or deferred entry, then coalesces adjacent free extents.
- **Accounting invariant:** `used_bytes + deferred_bytes + free_bytes ==
  total_bytes`, where `used_bytes` is the union footprint of live allocations
  and `deferred_bytes` is the union of live + deferred minus live.
  `nvmtl_heap_validate()` verifies free-list ordering, bounds, disjointness,
  overlap/alias-group consistency, deferred fences and cached accounting.

## Pillar 3 — Cross-Queue Native Sync (`nvmtl_native_sync.h/.c`)

Pure-C11 timeline state machine and GFX11 PM4 emitters supporting `GFX`,
`COMPUTE`, `SDMA` and `VCN` queue domains. PM4 emission is supported for
`GFX` and `COMPUTE`; `SDMA`/`VCN` PM4 requests fail with `ERR_DOMAIN` while
their timeline state remains trackable.

### GFX11 PM4 packets

- **Signal — `PKT3_RELEASE_MEM`** (opcode `0x49`, 7 payload dwords, header
  `0xC0064900`): DW0 event/gcr word, DW1 `0x40000000` (MEM destination,
  64-bit data select), DW2/3 timeline VA lo/hi (nonzero, 8-byte aligned),
  DW4/5 64-bit value lo/hi, DW6 `int_ctxid = 0`.
  - `BOTTOM_OF_PIPE_TS`: event 40, index 5 → `0x00000528` (PWS off).
  - `CS_DONE`: event 47, index 6 → `0x0000062F` (no GCR bits on GFX11
    `CS_DONE`/`PS_DONE`).
  - `EOP_CACHE_FLUSH`: event 20 (`CACHE_FLUSH_AND_INV_TS_EVENT`), index 5,
    GLM WB/INV, GL2 WB, SEQ forward, cache policy bypass:
    `0x06603514` (compute) and `0x0670F514` (GFX additionally invalidates
    GLV/GL1/GL2). `PWS_ENABLE` is never combined with `DATA_SEL != 0`.
- **Wait — `PKT3_WAIT_REG_MEM` / `PKT3_WAIT_REG_MEM64`:**
  - 32-bit (7 dwords, header `0xC0053C00`) when `ref` and high mask bits fit
    in 32 bits: DW0 `0x15` (`FUNCTION = GE (5)`, `MEM_SPACE = memory (1)`,
    `OPERATION = wait`), addr lo/hi, ref, mask, poll interval.
  - 64-bit `WAIT_REG_MEM64` (9 dwords, header `0xC0079300`, opcode `0x93`)
    otherwise: DW0 `0x15`, 8-byte aligned addr lo/hi, 64-bit ref, 64-bit mask,
    poll interval. Poll interval must be `1..65535`.
- **Intra-queue `MTLFence`:**
  - `GFX` (16 dwords): PWS `RELEASE_MEM` (`FLUSH_AND_INV_CB_DATA_TS` event 45,
    EOP index 5, GLM WB/INV, GLV/GL1/GL2 INV, GL2 WB, SEQ forward, PWS enable
    → `0x8070F52D`; 8 dwords) followed by PWS `ACQUIRE_MEM` in CP_ME (header
    `0xC0065800`, DW0 `0x00022800`, size `0xFFFFFFFF`, size_hi `0x01FFFFFF`,
    PWS enable `0x80000000`; 8 dwords).
  - `COMPUTE` (10 dwords): `EVENT_WRITE(CS_PARTIAL_FLUSH)` (header `0xC0004600`,
    word `0x00000407`) followed by `ACQUIRE_MEM` (header `0xC0065800`,
    size `0xFFFFFFFF`, size_hi `0x00FFFFFF`, poll `0x0A`, GCR `0x0000C381`).
- All emitters validate domains, 8-byte aligned nonzero VAs, pointer/overflow
  guards and buffer capacity before writing a single dword.

### Timeline state machine

- **Monotonic 64-bit timeline:** `nvmtl_sync_signal()` requires `value >
  signaled_value`; `nvmtl_sync_host_signal()` models
  `MTLSharedEvent.signaledValue` updates, immediately completing the value,
  pruning superseded records and releasing pending waits.
- **Wait rules:** `wait(event, value)` (`value > 0`) is immediately satisfied
  when `completed_value >= value` or when the same queue already signaled
  ≥ `value` earlier in its own program order. Otherwise it records a pending
  wait and runs wait-for graph cycle detection across all queues.
- **Fail-closed cycle/self-deadlock detection:** a queue signaling an event
  while it has a pending wait on that event is rejected `ERR_DEADLOCK`. Every
  signal or wait runs a DFS over the wait-for graph (waiting queue → earliest
  uncompleted producer queue); any cycle (including 2-/3-queue cycles and
  self-waits) is rejected with complete rollback of the record/wait and
  telemetry `deadlock_rejections`.
- **Retire ordering:** `nvmtl_sync_retire_signal(event, value)` must complete
  the earliest uncompleted enqueued signal value; it advances
  `completed_value`, prunes completed records and satisfies pending waits with
  `required_value <= completed_value` across all queues.
- **MTLFence scope:** each fence is bound to the first queue that updates it;
  cross-queue updates/waits return `ERR_FENCE_SCOPE`; waiting before any update
  returns `ERR_ORDER`.
- **Atomic queue wrappers:** `nvmtl_sync_queue_signal()`,
  `nvmtl_sync_queue_wait()` and `nvmtl_sync_queue_fence()` emit into a
  scratch buffer, verify caller capacity, then commit state. Any error leaves
  the caller buffer untouched, `*out_count = 0` and state rolled back.

## Verification (Strictly Offline)

```sh
nice -n 15 make -j2 test-native-scratch-heap-sync
nice -n 15 make -j2 check-nmplugin-compile
nice -n 15 src/nmplugin/build.sh
python3 -B .github/scripts/privacy_audit.py
```

`tests/test_native_scratch_heap_sync.c` (synthetic MIT code, compiled with
`-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all`)
executes 1586 assertions across all three pillars with 0 failures. All builds
and tests are CPU-only with zero live GPU submissions, zero live system edits
and zero privacy-audit violations.

## License Boundaries

New translation units under `src/nmplugin/` carry the repository PolyForm
Noncommercial 1.0.0 header; the synthetic unit test and this document are MIT.
Existing license files and third-party notices are unchanged.
