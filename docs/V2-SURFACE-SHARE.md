# v2 surface sharing and the async version fence (selector 23)

Two independently switchable increments over the v2 shell (`phx-build` 36,
stage V2):

1. **shared** — one authorized IOSurface plane's backing referenced by two
   clients in two GPUVM contexts, with no copy on either side;
2. **async** — a per-surface version fence that makes
   `submit(seq) -> GPU retires that ticket -> Ready -> composite -> latch-confirmed present`
   provable, and keeps a backing alive until the last holder releases it.

A third increment, **DCN direct scanout**, is the display path that consumes
the fence and reports the actual panel latch; it is documented separately in
`docs/BUILD36-DCN-ZC.md` and is not required for shared/async to work.

Both selector-23 increments are additive: ABI 1.12 is unchanged, the wire
struct is still 96 bytes and versioned, and the capability is negotiated
through `PHXN_HELLO_F_SURFSHARE` / `PHXN_INFO_SURFSHARE`. Selector 21
(`VK_EXT_external_memory_host`) and the ordinary copy-present path are
untouched. Selector 22 keeps its original meaning (forward the accelerator's
composite mark and report its status); it no longer advances this fence.

## Switches

| sysctl | default | effect |
|---|---|---|
| `debug.phx_surfshare` | 0 | selector 23's mutating ops (EXPORT/IMPORT/ARM/COMPOSITE). READY/CANCEL/RELEASE stay available so a client can always drain. HELLO/QUERYINFO advertise SURFSHARE only while it is 1. |
| `debug.phxfb_zerocopy` | 0 | the DCN direct-scan increment; see `BUILD36-DCN-ZC.md`. |

Each gate is read per call (and at HELLO for advertisement), so turning one off
stops new work without tearing down grants already held. `phxSurfPresent` /
`phxSurfResolve` are kernel platform functions; a user client cannot reach
them, and selector 23 PRESENT is refused.

## References and what was actually reused

Pinned references (read over HTTPS; no code vendored):

- NullMoth `45040e97f705e7de684f8dac45ff71ade72a31ba`
  - `kexts/NVRM/nvrm_surfshare.cpp`, `accel/nvrm-accel.cpp`
    (`nvSurfGpuEscape`, `nvSurfMark`, `NVRM_SS_PLANE_GPU_MARK`,
    `IOSurfaceRoot::lookupSurface(id, task)`), PolyForm Noncommercial 1.0.0.
  - Reused as the *mechanism*: resolve the surface under the calling task, work
    per plane, mark composite completion. Not copied: the pending table
    (`nvSVPend`, fixed slots, evict-oldest, late mark dropped) is exactly the
    failure mode this fence refuses, so it was only read and rejected.
- NVIDIA `open-gpu-kernel-modules` `f6913565e860631c94879f463d0f3e0a7e7da9e2`
  (620.85.02), MIT with per-file exceptions (`COPYING`):
  - `src/nvidia/src/libraries/resserv/src/rs_server.c`
    (`_serverShareResourceAccessClient`, `clientAddAccessBackRef`),
    `rs_client.c` (`clientShareResource`, `RS_ACCESS_DUP_OBJECT`),
    `rs_resource.c` (resource refcount/retirement).
  - `kernel-open/nvidia-drm/nvidia-drm-gem-dma-buf.c` (pin on import, free on
    release), `nvidia-drm-fence.c`, `nvidia-drm-modeset.c` (per-buffer fence,
    flip event, ordered retirement).
  - Borrowed semantics only: grant-subset rights, one reference per holder,
    ref-on-import/unref-on-free, per-buffer sequence ordering. No RM handle,
    kAPI, dma-buf, `dma_resv` or ww-mutex is ported; XNU has none of those.

The macOS/IOKit side follows the path already live in this tree:
`_ZN13IOSurfaceRoot13lookupSurfaceEjP4task` and
`IOSurface::getMemoryDescriptor` are declared exactly as
`src/phxaccel/accel/nvrm-accel.cpp` declares them, in the PhxAccel tree
pinned at `d182b7695fe24b061cce08361838ab41d8fea2cf` (MacKernelSDK
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`). Built with
`src/phxaccel/build.sh` that snapshot reproduces the loaded PhxAccel B20053A6
bundle byte-for-byte (binary SHA-256
`8e677b77caa23f404e3a011ca0648fd839bd6ab9264d8697e27f8e2e70997564`, UUID
`B20053A6-6825-3EDF-90AA-3254C1436A68`). This shared/async work does not
modify PhxAccel at all, so B20053A6 remains the control for a shared-only or
async-only trial.

## Design

### Authority and identity

- **Authority.** The shell resolves `surfaceID` through
  `IOSurfaceRoot::lookupSurface(id, task)` for the *calling* task on every op.
  A bare id, a pid, a user pointer or a cookie is never authority. A client's
  geometry is checked against the surface's own width/height/bytesPerRow/fourcc
  and the window is bounded by the surface's memory descriptor.
- **Object identity, not just the id.** An IOSurface id can be released and
  reissued to a new object. `exportBacking` therefore takes ownership of the
  lookup's +1 reference and stores it in the entry; import, ARM, COMPOSITE and
  the display resolve/present calls compare the *object pointer* they resolved
  for the caller with the entry's. A recycled id can never alias the old
  backing, and `destroy()`/release return every retained object reference
  through `IdentityReleaseFn`.
- **Canonical backing.** A joining export may have created its own
  `phx_os_mem`; the registry returns the entry's canonical mem and frees the
  duplicate outside its lock. The shell must hand `*canonicalOut` to
  `createShared`, never its own mem, or a later release could free memory the
  other client is still mapping.

### Registry

`core/mm/surface_share.cpp`: 64 entries device-wide, 32 references per entry,
4 GiB per entry, exactly one `phx_os_mem` per entry, owned by the entry. A
repeated export with the identical layout *and identity* joins; a different
layout or object is refused. `invalidate()` revokes every live entry and moves
the cookie epoch, so old cookies stop importing; existing references stay
valid until released, and a revoked entry refuses Presented.

### BOs, grants and GPUVM

- `BoTable::createShared` stores the grant (`ShareRead`/`ShareWrite`) with the
  Bo. `BoTable::map` passes `writable = (grant & ShareWrite) != 0` to
  `GpuMapper::mapShared`; the shell maps the read grant with
  `kSharedRead` (no write bit) and the write grant with `kSharedWrite`, both
  never executable. An executable map of a Shared BO is refused.
- `free()` refuses a Shared Bo; `releaseShared()` (selector 23 RELEASE) is the
  only release path. A release while the GPU may still be reading the pages
  goes through the normal zombie path, which keeps the registry reference
  until the scheduler has retired `lastSeq`; the last reference frees the
  backing outside every lock.
- `holdsSharedSurface(surface, plane, need, &ref)` is how ARM proves the
  caller holds a writable grant and learns the registry generation to bind.
  `need == 0` asks "any live grant" (READY's form); otherwise every named right
  must be held.
- **The grant alone is not the write.** A grant says a Bo *may* point at the
  plane; it does not say the named ticket ever wrote it. `BoTable::noteSubmitShared`
  records `(ticket, VMID, surface, plane, SharedRef, Bo generation)` at the
  moment `Scheduler::submit` returns Ok, for every live `Shared` + `ShareWrite`
  Bo that has an active map in that VMID. ARM requires an exact match
  (`sharedWriteBinding`); bindings are dropped on release and on UNMAP, and the
  Bo generation is re-checked when the binding is read. A submit made before the
  import, over another plane, in another VMID, or after an unmap/release does
  not arm a version.
- **A pin for the display.** `SurfaceShare::pinBacking` takes a reference on a
  live entry *by IOSurface object* and returns its authoritative layout;
  `backingMem` resolves only while that reference is live. This is what
  `phxSurfDcnAcquire` hands the display path (see `BUILD36-DCN-ZC.md`).

### Fence

`core/sched/surface_ready.cpp`:

- **Ready is the scheduler's answer for the exact ticket.** `arm` binds
  `seq`, the ticket generation the submission carried, the producer
  connection id and the registry backing generation (`SharedRef.raw`). Ready
  comes from `SurfaceRetire::result(seq, generation)` — the scheduler's own
  Ok/Busy/Faulted/StaleHandle for *that* ticket — never from a retirement
  watermark. A ticket from before a reset is refused; a ticket the scheduler
  lost under a moved watermark is Faulted, not Ready. `Scheduler::resultLockFree`
  answers without `gpuLock`, because the fence holds a RANK_NONE lock.
- **Ticket provenance.** ARM accepts only a ticket this connection actually
  submitted (`IOAccelPhxNativeClient` records the last eight successful
  `Scheduler::submit` tickets). The CPU-simulated submit path records none, so
  it can never arm a version. Producer/consumer authority is per *connection*
  (`connId_`, assigned at start), not per pid: two connections in one process
  cannot composite or cancel each other's versions.
- **READY is answered for the held backing.** `stateChecked` refuses a version
  whose `backingRef` is not the generation the caller holds; READY requires the
  caller to hold a live shared grant over the plane. Naming the surface id and
  the seq is not enough — a stale or foreign backing cannot read another
  client's version.
- **Consumption and presented.** `COMPOSITE` (op 8) is the producer's
  version-specific consumption handoff: the actor must be the version's
  producer, the caller's IOSurface object must still be the registry's, and
  the version's bound backing must be the registry's live generation.
  `Presented` is set only by `phxSurfPresent`, which additionally requires the
  exact object, a live non-revoked entry, a nonzero `latchToken` and the
  version being the newest Composited one. A late latch of an older frame is
  refused, and no VBL arrival or submit counter is accepted as evidence.
- **Recycling and bounds.** Four in-flight versions per (surface, plane); the
  global table is 64; full is `Busy`, never an eviction of a live version. A
  successful present recycles every older and failed version for the key, so a
  steady stream of completed frames cannot exhaust the table (pinned by a
  200-frame test).
- **Reset.** A scheduler generation change fails Producing/Ready/Composited
  and keeps the last Presented frame as the valid on-screen picture; the
  registry revokes every cookie at the same tick.

## Wire contract (selector 23, version 1, 96-byte struct)

EXPORT (layout, `flags` = READ/WRITE) -> cookie + Shared BO; IMPORT (cookie,
`flags` <= the entry's grant) -> Shared BO with that grant; RELEASE (Shared BO
handle, the only Shared release); ARM (`seq` = a real submit ticket, 0 means
the connection's newest one); READY (sample state); COMPOSITE (op 8, the
version-specific consumption); CANCEL (producer only); PRESENT is reserved and
refused. `status` carries a `phx::Status` in band. No kernel pointer, physical
address or error string is returned.

## Offline evidence (2026-12-03, live baseline untouched)

- `make test-core`: 20 tests pass under ASan+UBSan, including rewritten
  `test_surface_share` (canonical join, identity mismatch, perm/exec refusals,
  destroy drain, leak counter 0) and `test_surface_ready` (exact-ticket vs
  watermark, faulted tickets, latch token required, foreign composite/cancel
  refused, timeout, reset, 200-frame recycling with bounded `used`).
- `make kext-v2-compile KERNEL_SDK=…`: OK (K1–K5, 39 imports, no C++
  runtime).
- `make kext-v2-bundle KERNEL_SDK=…`: signed bundle verifies `--deep
  --strict`; 390 imports, all exported by the live KC; the six IOSurface
  symbols and `IOService::waitForMatchingService` are the only additions over
  the live shell's 382 (K5 line). `Info.plist` declares
  `com.apple.iokit.IOSurface 1.0`.
- PhxBringup candidate: SHA-256 `dcc24611aca2d239d1d71bdc2757e0ff19b723a4a9503f0da1d0f4fcb3395ac5`,
  UUID `54243603-7999-3A4C-834D-8848E842D018`. The previous candidate
  (`1027188`) rebuilt from an archive with the same SDK is
  `0e5458a6772b190206e9b596456017a3950ce152bce8ebf39c660b4f9f5304ac`
  (`6E0918C4-D3F8-340A-8C05-BD3487D146EC`); import sets are identical
  (390/390), so this increment adds no dynamic dependency.
- Not run here: two-process Native RADV/Metal readback on one backing, a real
  DCN scanout of a shared plane, any hardware presentation. Those are
  coordinator-side acceptance steps.

## Known gaps and #28-dependent interfaces

- **Plane scope.** v1 shares plane 0 with `offset == 0` only, for packed
  formats whose geometry the IOSurface itself reports. Plane 1 (biplanar
  chroma) and a nonzero base are refused with `Unsupported`; callers fall back
  to the existing copy path. A plane-1 geometry getter or a verified base
  offset would lift this.
- **Display mapping proof.** The shell proves that the display path's
  IOSurface object is the registry's object and that the version and backing
  generations match. It cannot yet prove that the pages the DCN head mapped
  are exactly that object's pages: PhxAMDFB builds its own flat page table
  from the memory descriptor. The DCN increment passes the descriptor's
  IOSurface object through `phxSurfResolve`, but the final descriptor↔entry
  mem comparison becomes possible only when the accelerator obtains the
  backing through this service (the #28 takeover). Until then, the presented
  counter is evidence of the fence, not of descriptor identity.
- **Composite source.** `COMPOSITE` is the producer's version-specific
  handoff. Selector 22's mark carries no sequence, so it cannot stand in for
  it. An accelerator-originated, version-carrying composite mark is the
  #28-dependent refinement; until then the composite gate is an ordering gate
  owned by the producer, and Presented still requires the display latch.
- **RADV/NVMTL hooks.** Userspace is not modified here; callers keep the
  host-import fallback until the coordinator's two-process hardware probe
  passes.

## Increments and rollback

| increment | commit | contents |
|---|---|---|
| shared | `51c48c2` + `surface-share/-ready: bind every grant, ticket and latch to exact evidence` (`bbfeb64`) | registry identity/canonical join, Bo grants, selector 23 export/import/release, IOSurface bridge, `test_surface_share` |
| async | `1027188` + `bbfeb64` | exact-ticket fence, COMPOSITE, latch receiver, selector-22 decoupling, gate, `test_surface_ready` |
| DCN direct scan | `4f18e1f` (PhxAccel) | `docs/BUILD36-DCN-ZC.md` |

Rollback: write `debug.phx_surfshare=0` (mutating ops stop, clients can drain),
then `git revert bbfeb64` to return to the pre-fix shared+async base, or revert
`51c48c2`/`1027188` as well for the pre-#30 tree. Nothing in these commits
touches EFI, AuxKC, system plugins, NVRAM, launchd or the boot set; no
hardware run is claimed.
