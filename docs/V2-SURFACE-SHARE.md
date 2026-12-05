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
  lost under a moved watermark is Faulted, not Ready. Generation 0 is not
  special: `Scheduler::init` starts there and a boot with no soft reset hands
  out real generation-0 tickets, so ARM accepts them while the live generation
  is still 0 and refuses them (StaleHandle) after the first reset bumps it.
  `Scheduler::resultLockFree` answers without `gpuLock`, because the fence
  holds a RANK_NONE lock.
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

- `make test-core`: 21 tests pass under ASan+UBSan, including rewritten
  `test_surface_share` (canonical join, identity mismatch, perm/exec refusals,
  destroy drain, leak counter 0), `test_surface_ready` (exact-ticket vs
  watermark, faulted tickets, latch token required, foreign composite/cancel
  refused, timeout, reset, 200-frame recycling with bounded `used`), and
  `test_surface_binding` (a ticket binds only while the exact writable grant
  was mapped in its VMID; READY is answered for the held backing generation;
  a read-only grant cannot bind or arm; the display pin is by object and keeps
  the canonical backing alive).
- `make kext-v2-compile KERNEL_SDK=…`: OK (K1–K5, 39 imports, no C++
  runtime).
- `make kext-v2-bundle KERNEL_SDK=…`: signed bundle verifies `--deep
  --strict`; 390 imports, all exported by the live KC. Against the #28 live
  control (`dedb2bc`, 383 imports) the additions are exactly the six IOSurface
  symbols and `IOService::waitForMatchingService`; `Info.plist` declares
  `com.apple.iokit.IOSurface 1.0`.
- PhxBringup candidate: SHA-256 `6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9`,
  UUID `74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1`.
- Control reproductions (same pinned SDK), scripted and re-read back with
  `tools/build36_surface_package.py --verify-only`:
  - the #28 live control `dedb2bc` rebuilds to
    `961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa`
    (`449631D4-A524-375E-8957-D40671EC73DA`) — the packaged control;
  - `1027188` (the earlier #30 candidate) rebuilds to
    `0e5458a6772b190206e9b596456017a3950ce152bce8ebf39c660b4f9f5304ac`
    (`6E0918C4-D3F8-340A-8C05-BD3487D146EC`) — a transitional control only.
- `/Library/Extensions`-free Phase 1 workload: `make test-surface-accept`
  (also `tests/test_phx_surface_accept.py`) builds `tools/phx_surface_accept.mm`
  and runs its non-GPU `--self-check`: pure BGRA/pitch/bounds logic, the exact
  kernel-refusal predicates (accept `BadArgument`/`NotFound`/`StaleHandle`,
  reject gate-off `Unsupported` and I/O), a CPU-fixture two-process run of the
  exact Mach-port/IOSurface handoff, and cleanup guards (a failed fork is never
  waited on or signalled, only the started child is cleaned up, the Mach-name
  handshake read is bounded, EPIPE still reaps, and a failed first GPU frame
  withholds the surface) — 40/40. The frozen executable and sources are in
  `build/surface-accept/` (`tools/surface_accept_package.py --verify-only` and
  `--rebuild-check`, hash `b9dded88...`, UUID `21A749CC...`); the prior `65511021…` and `3ac034bd…`
  packages are preserved byte-for-byte in `build/surface-accept-65511021/` and
  `build/surface-accept-3ac034bd/`. The opt-in
  `--live` path is the real GPU + selector-23 workload the Phase 1 runbook
  names; it was not run in this offline pass. It fails (exit 1) if SURFSHARE is
  withheld or any positive EXPORT/IMPORT fails, matches `StaleHandle` (5)
  exactly for a bad cookie or a no-ticket ARM (rejecting wire `NotFound`),
  bounds every inner wait at 10 s and the whole process at 180 s (exit 3, with
  no output in the deadline handler), and returns 20 only when both ends'
  authorization and the pixel phases are proven and the sole gap is the
  same-connection RADV submit ticket.
- Not run here: the `--live` GPU/Metal readback, a real
  DCN scanout of a shared plane, any hardware presentation. Those are
  coordinator-side acceptance steps. The live workload's selector-23
  ARM/READY/COMPOSITE leg is expected to be SKIP standalone (no N48N submit
  ticket on its own connection); the production RADV winsys must record the
  submit, so that is reported as a missing observation, never a pass.

## Known gaps and #28-dependent interfaces

- **Plane scope.** v1 shares plane 0 with `offset == 0` only, for packed
  formats whose geometry the IOSurface itself reports. Plane 1 (biplanar
  chroma) and a nonzero base are refused with `Unsupported`; callers fall back
  to the existing copy path. A plane-1 geometry getter or a verified base
  offset would lift this.
- **Display mapping proof.** The shell proves that the display path's
  IOSurface object is the registry's object and that the version and backing
  generations match. `phxSurfDcnAcquire` now goes further: it pins the
  canonical registry backing, enumerates its 4 KiB physical pages, and the
  display compares them one by one with its own descriptor before building
  PTEs from the registry's pages -- so a page mismatch refuses the flip rather
  than scanning pages the fence did not vouch for (`phxfb_zc_page_mismatch`).
  This is unit-tested offline; it has not run against a real IOSurface or HUBP,
  so the hardware trial is still what proves descriptor identity in the field.
  The `phx_dcn_handoff.h` contract carries the same identity to the scaled
  transaction (#29) as authoritative offset/length/stride/format.
- **Composite source.** `COMPOSITE` is the producer's version-specific
  handoff. Selector 22's mark carries no sequence, so it cannot stand in for
  it. An accelerator-originated, version-carrying composite mark is the
  #28-dependent refinement; until then the composite gate is an ordering gate
  owned by the producer, and Presented still requires the display latch.
- **RADV/NVMTL hooks and build boundary.** The offline winsys adapter
  (`src/winsys/radv_r3n_winsys.cpp`) is compiled ONLY into host tests (Makefile
  `test_r3n_abi`/`test_surf_share_client`); it is not linked into the shipped
  RADV dylib. The production dylib is built from external Mesa
  `f5cb8ee032adabef599ae892ec4e42d796b84da9` + Cobalt64 0001..0009 + the
  phoenix patches in `mesa-patches-phoenix/` (base build recipe in that dir's
  README). No provider for `phx_ss_adopt_process_client`/`phx_ss_note_submit`
  exists in those patches or any branch in this tree (git grep over all refs);
  the previous doc claim that the adapter was "wired into the RADV Darwin
  winsys" described the offline adapter, not the shipped Mesa dylib.
  The connection that actually records a submit ticket is the
  `io_connect_t` opened by `acd_kext_open_iokit()` in
  `src/amd/common/darwin/ac_darwin_iokit.c` (see patch 0003/0005): the kernel
  records `recentTicket()` on that `IOAccelPhxNativeClient` instance. A second
  `IOServiceOpen("PhxBringup", ..., 'N48N')` can negotiate SURFSHARE but can
  never ARM a RADV ticket. This tree now exports a stable C ABI
  (`phx_ss_adopt_n48n_connection`, `phx_ss_note_submit_for_surface`,
  `phx_ss_process_client`) from the NVMTLDriver bundle so a Mesa patch can hand
  that exact connection and each surface's ticket to the one process-global
  client; the C shim and the C++ winsys now share one registry, and publishing
  refuses an empty/mismatched ARM ACK instead of falling back to a guessed
  seq. The plugin remains opt-in (`NVMTL_PHX_SURFSHARE=1`) and fails open.
  Real selector-23 capability, DCN latch and GPU completion remain hardware
  evidence. The two-process Mach-port probe (`tools/phx_surface_xfer_probe.c`,
  8/8) proves only OS IOSurface authority across processes, not a GPU fence.
  `tools/phx_surface_accept.mm` combines that handoff with a real Metal
  render/clear and the production selector-23 client; its offline `--self-check`
  proves the plumbing, not a GPU fence, and its `--live` fence leg is SKIP
  until a real N48N submit ticket is recorded on the same connection.

## Increments and rollback

| increment | commit | contents |
|---|---|---|
| shared | `51c48c2` + `surface-share/-ready: bind every grant, ticket and latch to exact evidence` (`bbfeb64`) | registry identity/canonical join, Bo grants, selector 23 export/import/release, IOSurface bridge, `test_surface_share` |
| async | `1027188` + `bbfeb64` | exact-ticket fence, COMPOSITE, latch receiver, selector-22 decoupling, gate, `test_surface_ready` |
| DCN direct scan | `4f18e1f` + `68558a9` (PhxAccel) | `docs/BUILD36-DCN-ZC.md` |
| scaled HiDPI handoff | `phx_dcn_handoff.h` + the `zcHandOffScaledLocked` seam (PhxAccel) | the #30 -> #29 contract: 2880x1800/pitch 11520 admission, registry-page table, release points, presented predicate; `test_phx_dcn_handoff` |

The two bundles are separate artefacts. Rollback has two distinct states:

**Shared-surface only (direct scan never started).** The direct-scan gate
`debug.phxfb_zerocopy` stayed 0 for the whole trial (`debug.phx_surfshare` was
1 to run the shared path and is closed during recovery), so there is no HOME
transition to prove. Quit the sharing clients, set `debug.phx_surfshare=0`,
run the surface-pair recover, relaunch. If the diagnostic candidate was
installed, its request snapshot reads `state=none` (0) or `state=unarmed` (4),
never `complete`, with `terminal=0`; that is the explicit "no direct scan"
semantics, not a latch claim.

**After a direct-scan trial.** Run this after the display and system power
have settled awake; a sleep/wake revokes the proof even with the gate off
(it clears the retained HOME address and leaves `fZcArmed` false). Re-closing
the already-off gate after such a transition opens a new request but reports
`state=unarmed` with `terminal=0`, never a HOME proof; do not treat it as
verified and do not run `recover` on it. The established recovery is either an
explicitly authorized fresh direct-scan period (`debug.phxfb_zerocopy=1`,
let the display arm and present, then `0`) or a reboot to the 0 defaults
followed by the shared-surface rollback; the exact order and disposition are in
`docs/V2-SURFACE-TRIAL-PACKAGE.md` phase 3.
Close the direct-scan gate first: `sysctl -w debug.phxfb_zerocopy=0`, then
require positive HOME evidence from the diagnostic PhxAccel
(`debug.phxfb_zc_home_snapshot`, decoded once: `state=complete`,
`reason=disable`, `outcome=6`/`2`, `terminal=1`, `observed=1`,
`proven_latch=1`, `vmid=0`, `addr_match=1`, `teardown=3`, `gate_off=1`, and
the current request id) and normal copy-present over a same-request 2.0 s
window (no new `phxfb_zc_flips`/`phxfb_zc_presented`, no rising
unconfirmed/deferred counters, normal panel picture, and rising
`debug.nvaccel_iop_copy_h0` / `debug.nvaccel_iop_copy_h0_us_sum` for a quiet
head 0). The window also requires the exact loaded `com.luuumi.PhxAccel` and
`org.drip.PhxBringup` UUIDs (from the sealed manifest, or explicitly supplied
for a deliberately chosen compatible live PhxBringup); an empty or partial
`kextstat -l` is a failure, and it reads the end snapshot after the final
counter and identity read so an intervening invalidation is rejected. A 0
readback alone is not HOME proof: `phxfb_zerocopy_sysctl`
discards `zcDisableImmediate`'s return, and the old un-instrumented candidate
cannot report the latch. Absolute `acquired == released` is also not proof: a
page-mismatch release is counted in `phxfb_zc_lease_released` without a
matching acquire. `outcome=5` (teardown-incomplete) proves the latch but not
copy-present safety: do not run `recover` on it. Then quit the sharing
clients and `sysctl -w debug.phx_surfshare=0`. The full order is in
`docs/V2-SURFACE-TRIAL-PACKAGE.md` phase 3.

Then restore the bundles:

1. PhxAccel: restore the live B20053A6 bundle (rebuilds from `d182b769` with
   the pinned SDK), or the frozen trial candidate `9fc92152`/`8632A2AB` when
   coming from the diagnostic companion — never a mixed pair with a different
   PhxBringup.
2. PhxBringup: restore the #28 live `449631D4` bundle (rebuilds from
   `dedb2bc`). This is a different artefact from the older build-36 EFI
   `701B7D47`; restore only the one that matches the boot being reverted (see
   the identity table in `docs/V2-STARTUP.md`).

Nothing in these commits touches EFI, AuxKC, system plugins, NVRAM, launchd or
the boot set; no hardware run is claimed.
