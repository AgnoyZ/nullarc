# Item 308 — No-copy fallback buffer ownership and synchronization contract review (offline)

- **Status:** CPU-only defensive maintenance; no GPU/Metal device, Vulkan object, live probe, process image,
  live-state read/write, sudo, deployment, reboot or hardware claim. No changes to `kKextBuild=36`, the Wave32
  interlock, existing `NVMTL_RENDER_*` gates, resident/native paths or shared CI catalog files.
- **Trigger:** Item 307 redacted evidence — historical driver `2AF190CF` faulted on `nvmtl.execution` reading an
  unmapped source in `memmove` from `nvmtl_buffer_sync_in` via `nvmtlAdvancePart`; concurrent CA Shmem destruction
  is circumstantial. The `.ips` files were not reread and no live repro was attempted.

## 1. Contract review: wrapper retention vs storage lifetime

The shipped no-copy path has two distinct lifetimes that must not be conflated:

1. **Wrapper retention (sound in the reviewed paths).**
   - `NVMTLDevice_contract.m` constructs an `NVMTLBuffer` wrapper. Strong owners are the command buffer
     (`_cb->_resources`, `NVMTLResSet`) and, after seal, `NVMTLSubmissionPart->resources` plus
     `NVMTLSubmissionPart->copyInputs` (strong `NSArray<NVMTLBuffer *>` prepared once per sealed part by
     `nvmtl_prepare_submission_copies`).
   - `-[NVMTLCommandBuffer nvmtlAdvancePart]` runs `nvmtl_buffer_sync_in` on `copyInputs` after preparation and
     before `nvmtl_vk_submit_begin`/submit; after a successful submission it runs the writeback selection
     (`nvmtl_submission_copies(part->resources, YES)`) -> `nvmtl_buffer_sync_out` before releasing the part slot
     (`_parts[_nextPart++] = [NSNull null]`). `-[NVMTLCommandBuffer nvmtlFinishExecution:]` drains inflight GPU
     work (`nvmtl_gsub_finish`) before clearing `_parts` and `_resources`; completion callbacks are dispatched by
     the pump only after `AdvancePart` returns. Thus the wrapper cannot deallocate while the execution worker is
     inside `nvmtl_buffer_sync_in`/`sync_out` for that part.
   - `nvmtl_submission_copies` includes direct buffers and texture `_backBuf`/`_parent->_backBuf` only when
     `_hostPtr` (copied fallback) or `_shadow.map` (Managed) is present; the written-only writeback keeps the
     existing texture-usage filter (`ShaderWrite`/`RenderTarget` or `Unknown` usage). No mapping precheck, silent
     skip, or skip of the sync path was added.

2. **Storage lifetime behind `_hostPtr` (caller-owned for the copied fallback).**
   - For a COPIED-fallback Shared buffer, `_hostPtr` is the caller's `bytes` pointer and `_hostLen` is its
     `length`. `nvmtl_buffer_sync_in` copies from that caller-owned storage to the driver's host-visible staging
     `_b.map`; `nvmtl_buffer_sync_out` copies GPU output back to `_hostPtr`. The driver does not own those pages;
     Apple's `makeBuffer(bytesNoCopy:length:options:deallocator:)` page
     <https://developer.apple.com/documentation/metal/mtldevice/makebuffer(bytesnocopy:length:options:deallocator:)>
     documents the deallocator block for deallocating an existing wrapped buffer and documents `nil` on
     failure, but does not explicitly state whether the block runs when creation returns `nil`. NullArc's
     ownership expectation is that caller pages remain valid while the returned buffer retains them and that
     the callback receives the original `(bytes, length)` on normal release (`contents` still returns the
     caller's pointer for Shared buffers), following the existing-buffer deallocation model.
   - Therefore wrapper retention alone does not prove the storage behind `_hostPtr` is mapped if the caller frees
     or unmaps it independently. What the driver must guarantee is that it does not invoke the caller's deallocator
     prematurely and that the deallocator receives the original `bytes`/`length` only once, after the wrapper is
     released and after GPU backings are retired.

## 2. Demonstrated contract defects (fixed)

### Apple API documentation boundary vs NullArc ownership policy/inference

- **Apple page cited:** `makeBuffer(bytesNoCopy:length:options:deallocator:)`
  <https://developer.apple.com/documentation/metal/mtldevice/makebuffer(bytesnocopy:length:options:deallocator:)>
  documents deallocation of an existing buffer and `nil` on failure, without an explicit guarantee that the
  deallocator callback is or is not called when creation returns `nil`.
- **Observed NullArc behavior:** zero-length and Private/Memoryless refusals return `nil` before any
  `NVMTLBuffer` wrapper exists and therefore never invoke the caller callback (`NVMTLDevice_contract.m:22`,
  reproduced by the CPU mocks). The pre-fix failed-allocation path did invoke it because a wrapper had already
  been allocated and ARC ran `-[NVMTLBuffer dealloc]`.
- **NullArc ownership policy/inference:** a failed allocation returns `nil`, so no buffer exists to own the
  deallocator; clearing `_hostDealloc` before returning `nil` keeps the callback tied to a returned wrapper and
  avoids premature release of caller storage. That rule is a NullArc policy/inference from its observed
  zero-length branch and the existing-buffer deallocation model, not a verified guarantee from Apple's nil
  documentation.

Reviewed in `NVMTLDevice_contract.m`, `NVMTLEventSync.m`, `-[NVMTLBuffer dealloc]` (`NVMTLObjects*.m`) and the
command completion path. Two ownership defects are demonstrable by source inspection and CPU mocks:

1. **Deallocator invoked on failed creation (NullArc ownership-policy defect; nil-callback behavior is
   inference, not an explicit Apple documentation guarantee).**
   In `-newBufferWithBytesNoCopy:length:options:deallocator:` the wrapper stored `_hostDealloc` before the
   COPIED fallback's `nvmtl_vk_buffer_create`. When that allocation failed, the method returned `nil` and ARC
   immediately ran `-[NVMTLBuffer dealloc]`, which invoked the caller's deallocator with `(NULL, 0)`. Under
   NullArc's observed zero-length behavior and ownership policy a `nil` result should not call the callback;
   a caller deallocator that releases CA Shmem/storage ownership would lose a reference even though no buffer
   was returned (and a caller that also releases its own reference could destroy storage still used by another
   retained wrapper).

2. **Deallocator received wrong arguments after backend retire.**
   `-[NVMTLBuffer dealloc]` retired `_b` (and `_shadow`) via `nvmtl_vk_buffer_retire` *before* reading
   `_hostPtr ?: _b.map` and `_hostLen ?: _b.size`. `nvmtl_vk_buffer_retire` destroys or parks the backing and
   zeroes the `nvk_buffer`, so:
   - imported Shared zero-copy buffers (`_hostPtr == NULL`, caller pages in `_b.map`) delivered `(NULL, 0)`;
   - Managed large buffers (caller pages in `_shadow.map`, `_hostPtr == NULL`, `_b.map == NULL`) delivered
     `(NULL, 0)`;
   - Managed VRAM-refusal fallback (`_b = _shadow`) also delivered `(NULL, 0)`.
   Only the COPIED fallback happened to get the right `(a0, a1)` because `_hostPtr`/`_hostLen` were separate
   fields. This violates NullArc's no-copy deallocator `(bytes, length)` ownership contract, tied to the
   existing-buffer deallocation model, and breaks storage-owning deallocators (CoreAnimation/CA Shmem style
   unmap/free/reference release).

**Item 307 causality is not claimed.** These defects are real ownership contract violations and are reproduced
offline, but offline source review cannot prove that the historical `2AF190CF` fault came from either one:
the faulting app's allocation pattern, deallocator block contents, CA Shmem sharing/refcount lifetime and the
exact faulting buffer's creation path are absent from the redacted evidence, and no live repro was permitted.
If the caller released/unmapped its pages before the deallocator while the wrapper was retained, that is an
external caller ownership violation under the existing-buffer deallocation model, not something the driver can
fix without copying and breaking `contents` aliasing/visibility.

## 3. Narrow corrective maintenance

- `src/nmplugin/NVMTLObjects.h`: add `_hostBytes`/`_hostBytesLen` to `NVMTLBuffer` to retain the original
  caller `bytes`/`length` for the deallocator separately from the copied-fallback `_hostPtr`/`_hostLen` sync state.
- `src/nmplugin/NVMTLDevice_contract.m`:
  - capture `_hostBytes = a0; _hostBytesLen = (size_t)a1` on the no-copy wrapper creation path (and
    `(NULL, length)` for the NULL-pointer stand-in);
  - clear `_hostDealloc` before returning `nil` on failed COPIED allocation so the nil result does not invoke
    the caller deallocator (NullArc ownership policy/inference; see Apple boundary above);
  - leave all creation modes, `contents`/`didModifyRange`/copy fallback behavior and `_hostPtr`/`_hostLen` sync
    semantics unchanged.
- `src/nmplugin/NVMTLObjects*.m` (`-[NVMTLBuffer dealloc]`): capture `_hostBytes`/`_hostBytesLen` into locals
  before backend retirement, keep both `nvmtl_vk_buffer_retire(_b)` and `_shadow` retirement order, then invoke
  the caller deallocator once with the captured original `(bytes, length)`.
- No changes to `nvmtl_buffer_sync_in/out`, `copyInputs` preparation, command completion ordering, GPU submission,
  Metal visibility, or error/output semantics.

## 4. Offline deterministic verification

`tests/test_item308_buffer_lifetime.py` performs source contract checks and compiles the extracted shipped code
(`newBufferWithBytesNoCopy`, `-[NVMTLBuffer dealloc]`, `nvmtl_buffer_sync_in/out`,
`nvmtl_submission_copies`/`nvmtl_prepare_submission_copies`) with `-fobjc-arc -fsanitize=address,undefined` against
CPU doubles (`tests/buffer_lifetime_fixtures.m`, `tests/buffer_lifetime_cases.m`). Cases pin:

- zero-length / Private / Memoryless refusal returns nil and never calls the deallocator (observed NullArc
  behavior);
- NULL-pointer stand-in is zero-filled, restores `gNoNativeBuf`, and passes `(NULL, length)` once;
- failed COPIED allocation returns nil, does not invoke the caller deallocator, and leaves caller pages writable
  (pins NullArc's nil-return ownership policy/inference, not a documented Apple nil-callback guarantee);
- imported Shared and Managed VRAM-copy/refusal paths deliver the exact original `(bytes, length)` after backing
  retirement;
- COPIED fallback keeps wrapper/storage valid through `copyInputs` preparation, `sync_in`, simulated GPU write,
  `sync_out` and then retires the backend and calls the deallocator last with valid output visible at release;
- `copyInputs` selection for direct/texture host-copy and managed-shadow backings plus the written-only filter;
- Managed `sync_out` branch clears `_syncOut` after one ordered copy and guarded sync helpers are unchanged.

Pre-fix code fails the failed-allocation case (deallocator called) and the imported/managed deallocator-argument
cases (`(NULL, 0)` instead of the original `bytes`/`length`). The local SDK `MTLDevice.h` header text checked
offline only summarizes `newBufferWithBytesNoCopy:length:options:deallocator:` as wrapping existing address
space and contains no nil/deallocator guarantee.

```sh
nice -n 15 python3 -B tests/test_item308_buffer_lifetime.py
nice -n 15 make -j2 test-item308-buffer-lifetime
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

## 5. Remaining / release blockers

- Nil-callback behavior on a failed creation is not explicitly guaranteed by the cited Apple page; the
  nil-return no-deallocator rule is pinned as NullArc's own ownership policy/inference (with the zero-length
  branch as observed precedent).
- Offline CPU-only validation; no hardware/live run, no Item 307 `.ips` reread, no live repro. Exact fault
  causality for `2AF190CF` remains unconfirmed; if any non-driver code frees/no-copy pages before the deallocator
  while retaining a wrapper, that caller ownership violation under the existing-buffer deallocation model still
  needs a live trace. A hardware candidate and any deployment remain owner-gated and out of scope.
