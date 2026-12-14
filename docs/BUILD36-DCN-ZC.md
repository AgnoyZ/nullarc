# Build 36 v2: DCN 3.1.4 direct scanout of a WindowServer IOSurface

**Status: offline candidate only.** Nothing in this document was run on the
GPU. Real acceptance is the coordinator's, after #28 provides the native
copy-present comparison. Historical build34 evidence is reference material;
build 36 v2 field data is recorded separately.

## What this increment is

The 780M display pipe scans out the panel's native-raster WindowServer
IOSurface directly, instead of the existing CPU copy into the framebuffer, and
reports a frame **Presented** only after it has confirmed the *actual HUBP
latch* for that frame. It is the display half of
`docs/V2-SURFACE-SHARE.md`; the shared/async fence works without it.

Independent switches (no new tuning inputs):

| sysctl | default | effect |
|---|---|---|
| `debug.phxfb_zerocopy` | 0 | 1 enables the DCN flat-page-table direct scan; writing 0 immediately returns HOME and restores copy-present. |
| `debug.phx_surfshare` | 0 | the shared/async fence the Presented report is checked against. |

Read-only diagnostics added: `phxfb_zc_presented`,
`phxfb_zc_present_unconfirmed`, `phxfb_zc_present_refused`,
`phxfb_zc_present_unresolved`, alongside the existing `zc_flips`,
`zc_faults`, `zc_fallbacks`, `zc_pending_waits`, `zc_tlb_flushes`.

## Provenance (reused code, reference functions, commits, licences)

The increment is the historically hardware-verified build34 zero-copy set,
not the full `815102c` PhxAccel:

- `62b959f` *validate opt-in DCN 3.1.4 flat-page-table zero-copy scanout*
- `e4dcec3` *MMHUB ENG16 TLB invalidation, VMID reuse and l10r path*
- `2334d73` *wait for pending DCN flip and pace zero-copy on VBL*

plus this work's latch-evidence patch (commit `4f18e1f`, restricted to the four
files below). `9589cb7` (hardware cursor) and later changes are deliberately
**not** part of the candidate.

| file | licence | what is reused |
|---|---|---|
| `src/phxaccel/accel/phx_dcn_zerocopy.h` | PolyForm Noncommercial 1.0.0 | pure helpers: flat root/leaf PTE encoding, aperture and slot-VA validation, `validSurfaceRequest`, `dcnPixelFormatFor`, MMHUB invalidate request, context ownership, HUBP geometry/peer checks, **new** `latchConfirmed` and the two Presented contract structs |
| `src/phxaccel/accel/phxfb.cpp` | PolyForm Noncommercial 1.0.0 | `zcArm`/`zcAcquireSlot`/`zcFlip`/`zcWaitLatched`/`zcWaitCurrentLatched`/`zcHomeLocked`, ENG16 TLB flush and VMID recycling, VBL pacing; **new** pending-Presented machinery and the PhxBringup callback |
| `src/phxaccel/accel/nvrm-accel.cpp` | PolyForm Noncommercial 1.0.0 | `nvAccelIopFlip` builds the zero-copy request from the composited IOSurface; now fills `head`/`plane` |
| `src/phxaccel/nvrm_vram_abi.h` | PolyForm Noncommercial 1.0.0 | `PhxZeroCopyFlipRequest`; version bumped 1 -> 2 with `head`/`plane` |
| `src/phxbringup/v2/PhxV2Tables.h`, `PhxBringupService.*`, `PhxSurfaceShare.cpp` | MIT | the `phxSurfResolve` / `phxSurfPresent` receivers and the fence (see `V2-SURFACE-SHARE.md`) |

Reference-only (not copied): NullMoth `45040e97` composite selection,
IOSurface/native-backing resolution and flip completion/fallback; NVIDIA
`f6913565` resource release and flip events. AMD register semantics are the
repo's existing `phx_dcn_zerocopy.h` validation and build34 evidence
(`docs/BUILD34-PRESENT-COPY.md` lines 1914–2038, 2118–2177).

## Acceptance chain (what "Presented" means)

```
authorized IOSurface backing
  -> producer ticket (real Scheduler::submit, same scheduler generation) succeeds
  -> cache/memory visibility (WC drain/end of submit; unchanged build34 path)
  -> the backing enters that head's scanout mapping
  -> HUBP programmed address/VMID == EARLIEST_INUSE and pending/update-locked clear
  -> phxSurfPresent (object, plane, seq, backingRef, head, latchToken)
  -> the fence marks that version Presented and recycles older versions
```

- `phxSurfResolve` is called **before** programming a flip, with the exact
  IOSurface object PhxAMDFB is about to scan. It answers the live registry
  backing generation and the newest **Composited** version bound to it. No
  answer means the flip still runs, but it carries no Presented evidence.
- `latchConfirmed(flip, vmidReg, programmed, earliest, vmid)` is the only
  predicate that mints the token: pending and update-locked clear, programmed
  address == EARLIEST_INUSE, and the programmed VMID agrees.
- The token increases only at a confirmed latch. A VBL arrival, a frame
  counter, or an incremented submit counter never reaches it.
- Front and pending are retained until the replacement latch is confirmed:
  the old front slot is not released until `zcWaitCurrentLatched` (or HOME)
  says the pipe is safe. Descriptor CPU pages, GPUVM pages and the backing
  DCN sees are distinct in the existing build34 layout; this patch does not
  merge them.
- The exact version is resolved **once**, at the display transaction entry
  (`nvAccelIopFlip`), against the IOSurface object the display holds, and
  travels in the flip request (`presentValid`/`presentBackingRef`/`presentSeq`,
  ABI v3). `zcFlip` consumes that pair and never resolves again, so a version
  superseded between resolve and flip is refused by the newest-composited rule
  instead of being flipped as if it were the resolved one.
- The pages the pipe scans are the **registry's**, not the descriptor's.
  `zcAcquireBackingLocked` pins the canonical backing through
  `phxSurfDcnAcquire`, requires the returned backing generation to equal the
  request's, compares every 4 KiB physical page of the descriptor against the
  registry's page for that offset, and then `zcAcquireSlot` builds the PTEs
  from the registry pages (still cross-checking the descriptor's). A page
  mismatch releases the pin before anything is programmed.
- A pin is released only when actual hardware ownership says the pages are no
  longer scanned: a replacement frame's confirmed latch, or a confirmed HOME.
  A frame displaced before its latch, or a flip that failed after acquiring,
  leaves its pin in a bounded orphan ring that only a confirmed HOME drains —
  leaking a pin is safe, freeing pages the pipe may still read is not.
  `phxfb_zc_lease_acquired` / `_refused` / `_page_mismatch` / `_released`
  make this visible.
- On timeout, reset, black-screen failure, process exit or switching back to
  the copy path, the HOME/old scanout is confirmed first. If it cannot be
  confirmed, the evidence is dropped (`phxfb_zc_present_unconfirmed`) and the
  slot/backing are not freed while their pages may still be scanned. The
  existing `zcHomeLocked`/`zcReleaseSurface` wait-and-refuse behaviour is
  unchanged.
- Unvalidated scaling/layout falls back: `validSurfaceRequest` refuses
  non-native geometry/stride/format and the caller keeps copy-present.
- **The scaled HiDPI desktop (1440x900 logical / 2880x1800 backing, pitch
  11520) is not programmed here.** `phx_dcn_handoff.h` is the versioned seam to
  the #29 DSCL transaction: layout admission for exactly that backing with a
  verified plan, the registry-page page table (`buildPageTable`), the release
  points (a newer confirmed latch or a confirmed HOME, nothing else), and the
  presented predicate. `zcFlip` recognises the generated backing and hands the
  verified pages plus a retained pin to `phx::dcnzc::scaledHandoff`; with no
  verified plan or no pin it refuses (`phxfb_zc_scaled_refused`) so the caller
  keeps its accurate fallback. Nothing on this path CPU-scales a frame, and
  native 2560x1600 is unchanged.
- **One production entry: `phx::dcnzc::scaledHandoff`.** #29 installs it at
  `start()` (only with `phxfb-hidpitrial=1` and a verified scaler path) and
  removes its own `phxHiDpiFrameV1` producer entry; the two branches converge
  here and nowhere else.
- **Pin lifetime after acceptance.** When `handoff()` confirms a replacement
  latch (`HandoffResult::NewLatch`), the pin is recorded as `(lease -> head)` in
  a 4-entry ring and every older scaled lease is released. A confirmed HOME
  releases the rest. #29 never names a head — it calls
  `phx::dcnzc::scaledRelease(lease)` (one argument) and the ring answers the
  head. On `NotTouched` (the transaction proved it never wrote a flip) the new
  pin is returned immediately. On `Uncertain` (a flip may have been written but
  no replacement latch/HOME was confirmed) **both** the new pin and every older
  one are retained; a kept pin is a bounded leak, a freed one under a scanning
  pipe corrupts the screen. Never on a timeout, a failed latch or
  `kTxHomeFailed`. Without the result channel the legacy bool is read
  conservatively: `false` is `Uncertain`, never a release.
- **NullMoth P0 drop classification, counted separately.** A frame is dropped
  under one of `phxfb_zc_drop_no_head`, `_asleep`, `_format`, `_geometry`,
  `_latch_timeout`. A dark panel or an absent head is a display state, not a
  bad frame, so it never inflates the fallback or latch-timeout totals that an
  operator reads as a scaling failure. Frame drops on a dark panel still take
  HOME, so display sleep cannot leave a slot frame on the pipe into wake.
- **Sleep/wake retains the front frame.** Both `setPowerState(0)` (system sleep)
  and `displayPower(false)` set one state flag before HOME; a frame racing the
  transition is dropped as asleep, not as a latch timeout. The pin over the frame
  on the pipe is kept through sleep (a kept pin is a leak, a freed one is a torn
  screen) and is given back only when the first post-wake frame's own latch
  confirms, or on a confirmed HOME. Repeated wake follows the same rule: one
  supersede per accepted frame, never a release on wake itself.
- Still not wired: #29 has not yet installed `scaledHandoff` (its transaction
  lands on its own branch), so until it does every scaled frame is refused
  here, which is the correct fail-closed state.
- **Production publish chain (offline-verified).** The real Metal producer path
  is `NVMTLDevice.m` binds `IOSurfaceRef` -> `nvmtl_surf_share_bind` (one
  EXPORT) -> GPU mark -> `nvmtl_surf_share_publish`: it ARMs the exact RADV
  submit ticket the kernel acknowledged with `phx_ss_arm_acked`, then
  COMPOSITEs that **same** seq with `phx_ss_composite`. Only that call advances
  the fence to `Composited`; the display may then name one exact version. A
  plugin old entry `nvmtl_surf_share_arm` now delegates to publish. The
  task-scoped `IOSurfaceRoot::lookupSurface(id, task)` authorization and the
  DCN page table remain hardware steps, not claimed by these offline tests.

## Offline evidence

Reproduced on this machine (2026-12-03) with MacKernelSDK
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`:

| binary | SHA-256 | UUID | imports |
|---|---|---|---|
| PhxAccel control = `git archive d182b769 src/phxaccel` | `8e677b77caa23f404e3a011ca0648fd839bd6ab9264d8697e27f8e2e70997564` | `B20053A6-6825-3EDF-90AA-3254C1436A68` | 1003 |
| DCN candidate = this branch's `src/phxaccel` at HEAD | `9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d` | `8632A2AB-2500-3241-876B-F95D46515B15` | 1019 (+20 / -4) |

The control hash and UUID are the loaded B20053A6 bundle. The candidate's
import delta is the two features landed since the control that are **not**
part of the direct-scan increment itself: the per-process telemetry
(`IOAccelStatistics2`/`IOAccelSubmitter2`/`IOReport`, `8cd45d7`) and the
opt-in hardware cursor (`IOFramebuffer::setCursorImage`/`setCursorState`
dropped, replaced by the DCN cursor programming, `9589cb7`). None of the
direct-scan code adds a dynamic dependency; every added symbol belongs to one
of those two, and all of them are exported by the live KC.

The recipe is scripted in `tools/build36_surface_package.py`; it stages the
two increments as separate patches and `--verify-only` re-reads the manifest
and re-hashes both built bundles. Offline; it writes only under `build/`.

- `tests/test_phx_dcn_zerocopy.cpp` (pure, `-O2 -Wall -Wextra -Werror`):
  PTE/aperture/geometry/context/HUBP checks plus the new latch predicate
  refusals — pending set, update-locked set, another slot's VMID, programmed
  != EARLIEST_INUSE, a different frame's address, zero address, failed
  register reads — and both contract struct layouts (48 B / 40 B).
- `test_phx_dcn_cursor` still passes.
- The PhxBringup side: see the evidence table in `V2-SURFACE-SHARE.md`
  (signed bundle, all imports exported by the live KC).
- `tests/test_phx_dcn_handoff.cpp` (pure, ASan + UBSan): the #29 seam. The
  fixture writes a known pattern through a "GPU submit" into one canonical
  backing's own bytes, then proves every DCN page-table entry built from the
  registry's page list resolves into those same bytes (not a same-sized copy),
  that the ticket must be retired before any page is read, that a different
  backing with the same surface id and geometry is refused by generation, that
  the lease ring resolves a release to the head it was pinned for exactly once
  (a second release is a no-op, a newer latch supersedes the older leases and
  keeps the new one, and a full ring keeps rather than evicts), and that the
  P0 drop classification ranks no-head/dark over format/geometry and never
  merges a latch timeout with them. It also proves that 1440x900 as a backing
  is refused entirely (no plan, not the generated
  layout) rather than reaching a CPU scale.

Not run: any GPU/VCN/DCN execution, a real panel flip, a real two-process
shared surface, or the A/B below.

## A/B acceptance after #28 (coordinator only)

The control and the candidate are different binaries, and the control does not
have this increment's sysctls. Step 1 must not read them from the control.

0. **Native B20053A6 baseline (evidence only, no A/B).** With the exact live
   B20053A6 PhxAccel (and its matching PhxBringup build) record the identities
   (`kextstat`, `ioreg -rn PhxAccel`, `ioreg -rn PhxBringup`) and the normal
   copy-present picture/copy counts. `debug.phxfb_zerocopy` does **not** exist
   in this binary: do not read it there. Keep this record separate from the
   A/B below; it is the reference the candidate is compared against, not a leg.
1. Install and boot the **candidate** PhxAccel (the DCN increment over that
   control) plus the matching PhxBringup candidate. Confirm the live
   identities and that the candidate's switches are at their defaults —
   `debug.phxfb_zerocopy=0` and `debug.phx_surfshare=0` — i.e. the candidate is
   running its copy path, byte-for-byte the control's behaviour.
2. Same workload on the candidate, copy path (both switches still 0): record
   `debug.phxfb_zc_*` (all zero/inactive), `debug.nvaccel_iop_copy_h0` and
   `debug.nvaccel_iop_copy_h0_us_sum` (completed head-0 CPU copies and elapsed
   time over a fixed 2.0 s window; `src_surf`/`src_res` also count flip and
   suppress cases, so they cannot establish zero copies), and window/picture
   state. This is the candidate's own A-leg. The diagnostic PhxAccel
   companion adds `debug.phxfb_zc_home_snapshot` and these two counters; it
   does not change scanout behaviour.
3. Enable `debug.phx_surfshare=1` and `debug.phxfb_zerocopy=1`; drive the same
   workload. Accept only if: `phxfb_zc_presented` increases, head 0's actual
   latch/zero-copy present counters increase, the 2.0 s head-0
   `nvaccel_iop_copy_h0` delta is zero (and `_us_sum` does not grow), windows
   and panel are normal, and there is no new GPU/UMA fault, hang, reset or
   `zc_present_refused` storm.
4. Write `debug.phxfb_zerocopy=0`: decode one
   `debug.phxfb_zc_home_snapshot` and require `state=complete`,
   `reason=disable`, `outcome=6`/`2`, `terminal=1`, `observed=1`,
   `proven_latch=1`, `vmid=0`, `addr_match=1`, `teardown=3`, `gate_off=1` and
   the current request id (`python3 -B tools/phx_home_snapshot.py
   --require-disable`), then the same-request 2.0 s window with a rising
   `nvaccel_iop_copy_h0`/`_us_sum` delta, zero new flips/presented, a normal
   picture, and no new unconfirmed/deferred flips. Run that window only after
   the display has settled awake (a sleep/wake revokes the proof even with the
   gate off) and pass its exact loaded identities:
   `--window 2.0 --expect-request <req> --expect-manifest
   build/surface-home-evidence/manifest.json`; a deliberately chosen
   compatible live PhxBringup needs its exact UUID passed explicitly.
   `outcome=5` is a proven
   latch with unfinished teardown, not success; `state=unarmed` is shared-only
   or reset, never terminal. Then `debug.phx_surfshare=0` and confirm a drain.
5. Rollback: restore the exact B20053A6 PhxAccel and the prior PhxBringup
   bundle from the EFI backup; this increment never runs on its own. The
   PhxBringup rollback target and the older 701B7D47 build-36 EFI are
   different artefacts: see the identity table in `docs/V2-STARTUP.md`, and
   restore only the one that matches the boot being reverted.

## Boundaries

- First phase: internal-panel native raster, packed BGRA/l10r geometry the
  IOSurface reports. Scaling, rotation, tiling and unsupported formats take
  the existing path.
- Descriptor identity: the display no longer assumes it. `phxSurfDcnAcquire`
  pins the canonical registry backing and enumerates its physical pages; the
  driver compares them one by one with the descriptor's and builds the PTEs
  from the registry's. This is wired and unit-tested offline; it has **not**
  been run against a real IOSurface or a real HUBP, so the hardware trial is
  still the step that proves it.
- Still not wired: the PhxAccel side cannot yet obtain the display object
  through a genuinely cross-process path — it holds the IOSurface object that
  `nvAccelIopFlip` already had. `tools/phx_surf_share_probe.py` now runs as a
  REAL two-process probe (forked producer/consumer, the descriptor passed over
  SCM_RIGHTS, the consumer reading after the producer exits): it proves
  unauthorized refusal, same-generation readback, descriptor-owned lifetime
  after producer exit, and refusal of a process that never received the
  descriptor. That is the host authorization shape, not the kernel's
  IOSurfaceRoot lookup and not a GPU write; `--live` additionally speaks
  Hello + selector 23 to a loaded PhxBringup and reports the kernel's own
  answer instead of a claimed result.
- The scaled HiDPI seam is `phx_dcn_handoff.h`; it is compiled and unit-tested
  but `scaledHandoff` is installed only by the #29 branch, so in this tree a
  scaled desktop is always refused (fail-closed).
