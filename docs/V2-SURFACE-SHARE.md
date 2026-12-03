# v2 surface sharing and the async version fence (selector 23)

Two increments over the v2 shell (`phx-build` 36, stage V2):

1. **shared** — one authorized IOSurface plane's physical backing referenced by
   two clients in two GPUVM contexts, with no copy on either side;
2. **async** — a per-surface version fence that makes
   `submit(seq) -> GPU retired -> Ready -> composite -> present` provable, and
   releases the backing only after the last consumer.

Both are additive: ABI 1.12 is unchanged, selector 23 is reserved, the wire
struct is versioned, and the capability is negotiated through
`PHXN_HELLO_F_SURFSHARE` / `PHXN_INFO_SURFSHARE`. The existing
`VK_EXT_external_memory_host` path (selector 21) is untouched and remains the
fallback.

## References and what was actually reused

Pinned references (read over HTTPS; no code vendored):

- NullMoth `45040e97f705e7de684f8dac45ff71ade72a31ba`
  - `kexts/NVRM/nvrm_surfshare.cpp`, `accel/nvrm-accel.cpp`
    (`nvSurfGpuEscape`, `nvSurfMark`, `NVRM_SS_PLANE_GPU_MARK`,
    `IOSurfaceRoot::lookupSurface(id, task)`),
    PolyForm Noncommercial 1.0.0.
  - Reused as the *mechanism*: resolve the surface under the calling task,
    work per plane, mark composite completion. Not copied: the pending table
    (`nvSVPend`, 512 fixed slots, evict-oldest, late mark dropped) is exactly
    the failure mode this fence refuses, so it was only read and rejected.
- NVIDIA `open-gpu-kernel-modules` `f6913565e860631c94879f463d0f3e0a7e7da9e2`
  (620.85.02), MIT with per-file exceptions (`COPYING`):
  - `src/nvidia/src/libraries/resserv/src/rs_server.c`
    (`_serverShareResourceAccessClient`, `clientAddAccessBackRef`),
    `rs_client.c` (`clientShareResource`, `RS_ACCESS_DUP_OBJECT`),
    `rs_resource.c` (resource refcount/retirement),
    `src/nvidia/arch/nvalloc/unix/include/nv-kernel-rmapi-ops.h`.
  - `kernel-open/nvidia-drm/nvidia-drm-gem-dma-buf.c`
    (`getSystemMemoryHandleFromDmaBuf`, pin on import, free on release),
    `nvidia-drm-fence.c`, `nvidia-drm-modeset.c` (per-buffer submission fence,
    flip event, ordered retirement).
  - Borrowed semantics only: grant-subset rights, one reference per holder,
    ref-on-import/unref-on-free, and per-buffer sequence ordering. No RM
    handle, kAPI, dma-buf, `dma_resv` or ww-mutex is ported; XNU has none of
    those, and PhxBringup already owns the scheduler fence and BoTable
    generation.

The macOS/IOKit side follows the path already live in this tree:
`_ZN13IOSurfaceRoot13lookupSurfaceEjP4task` and
`IOSurface::getMemoryDescriptor` are declared exactly as
`src/phxaccel/accel/nvrm-accel.cpp` declares them, in the PhxAccel tree
pinned at `d182b7695fe24b061cce08361838ab41d8fea2cf` (with MacKernelSDK
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`). Built with `src/phxaccel/build.sh`
that snapshot reproduces the loaded PhxAccel B20053A6 bundle byte-for-byte
(binary SHA-256 `8e677b77caa23f40 4e3a011ca0648fd8 39bd6ab9264d8697
e27f8e2e70997564`); building from `815102c` source yields a
different UUID and DCN/hwcursor/zero-copy set. This change does NOT replace or
rebuild PhxAccel: it only calls the accelerator's existing `nvSurfVram`
composite-mark entry point (selector 22) and borrows the IOSurface resolution
idiom, so the control for any shared/async trial remains B20053A6.

## Design

- **Authority.** The shell resolves `surfaceID` through
  `IOSurfaceRoot::lookupSurface(id, task)` for the *calling* task, then checks
  the caller's geometry against the surface's own width/height/pitch/fourcc
  and bounds the window by the surface's memory descriptor
  (`v2/PhxSurfaceShare.cpp`). A bare surface id, a pid, a user pointer or a
  cookie is never authority; the cookie is an opaque, epoch-bound integrity
  token.
- **Registry.** `core/mm/surface_share.cpp`: 64 planes device-wide, 32
  references per plane, 4 GiB per plane, exactly one `phx_os_mem` per entry,
  owned by the entry. A repeated export with an identical layout joins; a
  different layout is refused. The last reference frees the backing outside
  the lock.
- **BOs.** `BoTable::createShared` adds `Backing::Shared`: the Bo owns one
  registry reference and never frees the entry's memory, so the exporter's
  `closeAll` cannot pull the backing out from under another client or the
  display path. `clientMemoryForType` refuses a Shared BO, so no descriptor
  crosses processes: the grant is GPU access, not a mapping.
- **Epoch.** `invalidate()` revokes every live entry and moves the cookie
  epoch; the shell calls it from `surfaceTick()` when the scheduler's
  generation changes (soft reset / S4 restore). Existing references stay valid
  until released; new imports of old cookies fail.
- **Fence.** `core/sched/surface_ready.cpp`: Ready requires the GPU to have
  retired *that* seq under *that* scheduler generation; a late retirement of an
  older writer never promotes or clears a newer one. Per surface, four
  in-flight versions; full is `Busy`, never an eviction of a live version.
  Timeout/cancel fail the version (never Ready). `composited`/`present` are
  ordered per key. A generation change fails Producing/Ready/Composited and
  keeps the last Presented frame on screen. `wait()` sleeps between checks and
  is capped at `PHXN_WAIT_CAP_NS`.

## Offline evidence

Built and run on this machine (host clang, ASan + UBSan, strict lock-order sim):

- `tests/core/test_surface_share.cpp` — layout boundaries; two BoTables over
  one registry and one fake GPU: same `phx_os_mem`, same PTE physical page,
  different VMIDs; negative import (wrong key/plane/permission, tampered and
  stale cookies, post-invalidate revocation); duplicate/stale refs; producer
  early exit while the consumer still maps; scanout reference; last-ref free;
  leak counter 0; 32-ref and 64-entry bounds fail closed.
- `tests/core/test_surface_ready.cpp` — arm/retire/generation exactness, older
  writer vs newer, ordered composite/present, full queue Busy, timeout,
  cancel, reset keeps Presented, bounded sleeper wait (Timeout/Faulted/
  StaleHandle), no lock held while sleeping.
- `tests/core/test_v2_abi_parity.cpp` — selector 23 in the table (28
  selectors), 96-byte struct, version/capability/op/state values.
- `make test-core`: 20 tests pass.
- `python3 tools/check_core_arch.py`: OK. The new `surface_share.cpp` /
  `surface_ready.cpp` pass R1-R9, and `backend_iokit.cpp` compiles under the
  kernel flags without `PHX_OS_SIM`.
- `make kext-v2-compile KERNEL_SDK=…` (MacKernelSDK present on this machine):
  OK. K1-K5 hold for `core_v2`; the 380-symbol live-core import table is
  unchanged because the IOSurface resolution lives in the shell, not the pure
  core.
- `src/phxbringup/v2/build.sh <MacKernelSDK>` builds and ad-hoc signs
  `PhxBringup.kext` offline. The shell image has 390 undefined symbols; all
  390 are exported by the live `BootKernelExtensions.kc` (measured with `nm`),
  including the six IOSurface symbols this change adds.

Not run here (requires the coordinator's machine): two-process Native
RADV/Metal readback on the same backing, DCN scanout of a shared plane, and
any hardware presentation.

## Integration state and gaps

- The shell now imports six IOSurface symbols (lookupSurface,
  getMemoryDescriptor, getWidth/getHeight/getBytesPerRow/getPixelFormat);
  `Info.plist` declares `com.apple.iokit.IOSurface`. This is a deliberate
  delta from the live kext's shell, which has no IOSurface import (it delegates
  to PhxAccel). Every symbol resolves in the live kernel collection. The G4
  K1/K2 audit covers the pure core only, so it neither rejects nor blesses the
  shell delta; a shell-level import audit should list these six explicitly
  when one is added.
- Plane 0's geometry is verified against the surface; a plane > 0 is bounded by
  the descriptor and pinned by the registry's exact-layout join, but has no
  independent plane-geometry getter in this path.
- `Composited` is driven by the accelerator's accepted composite mark
  (selector 22). `Presented` has an ABI op but no VBL/flip caller yet: wiring
  the framebuffer's VBL is the #28 workstream, not this change.
- RADV/NVMTL callers are not modified here; they still use the host-import
  fallback until the two-process hardware probe passes.

## Increments and rollback

| increment | commit | contents |
|---|---|---|
| shared | `surface-share: one authorized IOSurface backing across two clients (Phase A)` | `core/mm/surface_share.*`, `BoTable::createShared`, selector 23 export/import/release, IOSurface bridge, `test_surface_share` |
| async | this commit | `core/sched/surface_ready.*`, selector 23 arm/ready/present/cancel, composite-mark bridge, `test_surface_ready` |

Rollback: `git revert` the async commit to return to the shared increment, or
both to return to the pre-#30 tree. Nothing was installed: no EFI, AuxKC,
system plugin, NVRAM or launchd change is part of either commit, and no
hardware run is claimed.
