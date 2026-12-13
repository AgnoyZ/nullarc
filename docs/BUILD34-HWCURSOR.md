# Build34 DCN 3.1.4 hardware cursor (opt-in)

This change adds an opt-in DCN 3.1.4 hardware cursor path to `PhxAMDFB`
(`src/phxaccel/accel/phxfb.cpp`) on `upstream34/vram-layout-fix`, backed by
pure-C++17 register/layout helpers in `src/phxaccel/accel/phx_dcn_cursor.h`.

## Status

- **Offline compile-verified**, **CPU unit-tested** under ASan/UBSan, and
  **live Radeon 780M hardware-tested** on macOS 26.7.2 (`25G332`) in native 2x
  HiDPI zero-copy mode (`debug.phxfb_hwcursor` remains default-off `0` until
  opted in).
- Visual inspection of cursor pixels on the physical panel is performed by the
  owner; automated verification confirms register programming, counters,
  zero-copy coexistence, hot-toggle fallback, and zero faults/crashes.

## Design

- **Zero-copy VMID sharing**: HUBP0 shares one `VMID_SETTINGS_0` between
  primary scanout and cursor fetches. `PhxAMDFB` allocates a single physically
  contiguous 128 KiB double-buffered (ping-pong) 128x128 32bpp cursor buffer
  (32 4 KiB pages) and maps those 32 PTEs into the top 32 entries
  (`8160..8191`) of every zero-copy VMID slot's 8192-PTE flat page table
  (`kReservedCursorPages = 32`, reducing `kMaxScanoutPages` to `8160`; a
  2560x1600x4 scanout uses `4000` pages).
- **Atomic VMID/flip synchronization**: Inside `zcFlipTo()`, under the same
  `OTG_MASTER_UPDATE_LOCK` window as `VMID_SETTINGS_0` and
  `PRIMARY_SURFACE_ADDRESS`, `PhxAMDFB` updates `CURSOR_SURFACE_ADDRESS` for
  the target zero-copy VMID slot (or disables the hardware cursor on return to
  VMID 0 / HOME).
- **Scaled HiDPI coexistence**: the `#29` scaled session explicitly HOMEs the
  native zero-copy path (`fZcArmed = false`) and owns HUBP through its own
  four-slot transaction. `cursorEligibility()` therefore accepts a second frame
  path: a bound, armed scaled session (`fScanout.armed()`,
  `fHiDpi.boundLease()`) whose active slot's page table carries the same cursor
  BO PTEs. `fillPageTable()` maps the cursor PTEs at the top of every scaled
  slot and `programContext()` spans the whole 8192-entry table. The session
  calls back into the framebuffer while its OTG update lock is held: it
  disables the cursor before the VMID/address switch, re-points it at the new
  slot after the switch, and disables it again before the HOME on rollback, so
  no cursor fetch is ever translated through a VMID that does not map its BO.
  The cursor VA, hotspot and DST offset follow the scaled
  backing(`2880x1800`)->raster(`2560x1600`) mapping.
- **`IOFramebuffer` integration**:
  - `getAttribute(kIOHardwareCursorAttribute)` reports capability when the
    cursor buffer and full DCN MMIO window are available and un-tripped.
  - `setCursorImage()` converts cursor bitmaps via `convertCursorImage()` to
    unpremultiplied 32bpp ARGB (`kCursorModeColorUnPreMultAlpha`), repacks to
    DCN pitch (64 or 128 pixels), flushes cachelines (`clflush` + `mfence`),
    and programs HUBP0/CNVC0 cursor registers under `OTG_MASTER_UPDATE_LOCK`.
    When disabled, tripped, or outside zero-copy, it disables the hardware
    cursor and returns `kIOReturnUnsupported` so `IOFramebuffer` falls back to
    software cursor rendering.
  - `setCursorState()` clamps negative top-left coordinates into DCN
    `CURSOR_HOT_SPOT`, hides completely offscreen cursors, and updates
    position/enable registers under `OTG_MASTER_UPDATE_LOCK`. Visibility and
    coordinates use the mode's *backing* size (WindowServer's space), while
    `CURSOR_DST_OFFSET` converts the source offset with the DCHUB reference
    clock (24 MHz, or 12 MHz with `REFDIV=2`) over the stream pixel clock and
    then divides by the scaler's `h_scale_ratio` (backing/raster), matching
    Linux `hubp1_cursor_set_position`.
  - A successful `setDisplayMode()` disables the cursor for the new
    backing/raster geometry but keeps the converted image cached; the next
    zero-copy latch or OS cursor update restores it.
  - Power-off (`displayPower(false)`, `setPowerState(0)`), `zcHomeLocked()`,
    and `stop()` disable the hardware cursor before tearing down mappings.
    Power and mode transitions keep the cached image and only clear
    visibility, so wake re-programs immediately instead of waiting for
    `WindowServer` to resend it.

## Controls and rollback

- **Default off**: `debug.phxfb_hwcursor` defaults to `0` (software cursor
  fallback). Enable at runtime with `sudo sysctl -w debug.phxfb_hwcursor=1`
  (once zero-copy is active) or at boot with `phxfbhwcursor=1`.
- **Immediate rollback**: `sudo sysctl -w debug.phxfb_hwcursor=0` immediately
  disables DCN hardware cursor registers and returns to software cursor
  fallback on the next cursor image update. The converted image stays cached,
  so setting it back to `1` re-programs the cursor at once (no ghost frame and
  no wait for `WindowServer` to resend the bitmap).
- **Diagnostics**: read-only sysctl counters `debug.phxfb_hwcur_images`,
  `debug.phxfb_hwcur_moves`, and `debug.phxfb_hwcur_errors`.

## Verification

- `build/tests/test_phx_dcn_cursor` (ASan/UBSan): DCN 3.1.4 register offsets,
  top-32-PTE VA slot layout, `kMaxScanoutPages` boundary, pitch and lines-per-
  chunk selection, control/CNVC bit encodings, offscreen/negative hotspot
  clamping, `dst_x_offset`, and 32bpp row repacking.
- `build/tests/test_phx_dcn_zerocopy`, `make test-upstream34-framebuffer`,
  `make test-upstream34-panel-timing` (including `kIOHardwareCursorAttribute`),
  and `tests/test_build34_dcn_firmware_observer_candidate.py`.
- Offline `src/phxaccel/build.sh` compile of `PhxAccel.kext`.

## Stage 1 offline audit, December 13, 2026

Audit of the first implementation against Linux 6.17 DCN 3.1.4 sources, Apple
`IOFramebuffer::convertCursorImage`, and this repository's HiDPI/zero-copy
code found and fixed:

1. **Wrong coordinate space.** `computeCursorPosition` used the raster
   (2560x1600) for both bounds and coordinates. In a scaled HiDPI mode the
   backing can be larger (e.g. 2880x1800 for 1440x900 @2x), so the right and
   bottom of the desktop hid the cursor. Mapping now separates
   `backingWidth/Height` (WindowServer coordinates) from
   `rasterWidth/Height` (DCN visibility window).
2. **Wrong `CURSOR_DST_X_OFFSET`.** The hardcoded 100 MHz reference and the
   missing `h_scale_ratio` division produced a wrong phase in every mode. The
   offset now uses the DCHUB reference clock from
   `dchubbub_global_timer_cntl` and divides by `backingWidth/rasterWidth`.
3. **No mode-switch handling.** `setDisplayMode()` now disables the cursor
   for the new geometry via `curModeChangedLocked()` and keeps the image
   cached.
4. **Lossy runtime toggle and power transitions.** Disabling used to free the
   cached image and power-off cleared it, so re-enabling waited for a new
   bitmap. The image is now retained across `0 -> 1 -> 0`, DPMS off/on, and
   mode switches; only visibility is cleared.
5. **Duplicated eligibility logic.** Image, position, latch, and toggle paths
   now share the pure `cursorEligible` / `cursorUpdateAction` /
   `cursorToggleAction` helpers, which the host tests exercise exhaustively.

Confirmed correct and unchanged: register offsets/masks, unpremultiplied
`kCursorModeColorUnPreMultAlpha` (Apple's `convertCursorImage` already
unpremultiplies), pitch/lines-per-chunk mapping, negative/edge hotspot
clipping, `clflush` + `mfence` before programming, double-buffered cursor BO,
and VMID page-table sharing under `OTG_MASTER_UPDATE_LOCK`. Cursors larger
than 128x128 remain intentionally unsupported: the descriptor advertises
128x128 and the cursor BO reserves 2x64 KiB.

Test coverage (`build/tests/test_phx_dcn_cursor`, ASan/UBSan) now includes
native 2560x1600 mapping, scaled 2880x1800-backing mapping and DST ratio,
12 MHz reference, negative/edge/offscreen coordinates, register limits,
pitch/LPC for every width, bit-exact 128x128 repacking and capacity limits,
and the eligibility/toggle/mode-switch/power state machine. The other 44 host
test binaries pass; see
`/Users/zhazhatao/phx-live-evidence/item46-hwcursor/STAGE1-OFFLINE-HWCURSOR-DELIVERY.md`
for the candidate hashes and the two pre-existing test failures
(`test_build34_*` ABI pins and the nmplugin mock link) reproduced on pristine
`origin/main`.

## Stage 2B offline fix — scaled HiDPI eligibility, December 13, 2026

Live Stage 2 showed native `2560x1600` hardware cursor working (0.37-0.60
flips/move, `hwcur_errors=0`, DPMS recovery and teardown clean) while scaled
HiDPI `1440x900 @2x` (`2880x1800` backing) stayed on the software cursor
(`hwcur_moves=0`, 1.22 flips/move). The scaled zero-copy/async path itself was
healthy (`scaled_attempts == scaled_handed`, 0 faults).

Root cause and fix:

1. **Eligibility was native-only.** `cursorEligibility()` required
   `fZcArmed`/`fZcFrontSlot`, but the scaled handoff takes the native HOME
   first (`phxfb.cpp` `zcHomeLocked`, `fZcArmed = false`). Eligibility now
   accepts `cursorFramePath() == kScaled` when the scaled session is bound,
   armed, powered and in a scaled mode; every other precondition still fails
   closed (gate, BO, cached image, fault, teardown, DPMS).
2. **Cursor BO was not reachable through the scaled VMID.** The scaled
   transaction zeroed the slot table above the plane and programmed a
   plane-sized VM context, so the cursor VA at the top of the table would have
   faulted. `Backing` now carries the cursor PTEs; `fillPageTable()` installs
   them at `8160..8191` and `programContext()` spans `kMaxPages`. The
   pure predicates `cursorPteRangeValid()` / `cursorContextPages()` are shared
   with the host tests.
3. **Slot rotation.** Each scaled frame swaps to another slot (own VA/VMID).
   The session calls a cursor hook under its OTG update lock: disable before
   the VMID/address write, re-point at the new slot after it, disable before
   the HOME on rollback. `cursorActiveSlot()` selects the native front slot or
   `fScanout.snapshot().slot` for the image/position/toggle paths.
4. **Mode switch / DPMS.** `setDisplayMode()` still disables at the old
   geometry; the first scaled frame that latches re-programs from the cached
   image at the new backing->raster mapping. DPMS off clears visibility and
   disables; wake restores from cache. The runtime `0 -> 1` toggle re-programs
   immediately when a frame path is active; as with native, a WindowServer that
   booted on the software cursor still needs a display/cursor re-probe to hand
   the cursor over (IOFramebuffer capability is per display-online event).

New host coverage in `tests/test_phx_dcn_cursor.cpp`: the frame-path selector,
scaled eligibility with `fZcArmed == false`, the fail-closed matrix around
scaled activation, cursor-PTE placement/context-range rules and per-slot VA
reachability, and scaled mode-switch/DPMS transitions with the
`2880x1800 -> 2560x1600` DST mapping.

## Live Radeon 780M hardware test, November 27, 2026

- **Candidate**: `PhxAccel.kext` UUID `DD297165-F4C4-349E-B886-504B95617A4D`
  (SHA-256 `30ad3ec5aba8d78e0aaf274a7020a87dd3e427c9b12d6db92909f5f107baa58f`),
  AuxKC UUID `6EA2A13B-85B2-A931-F5B0-7C8E7B87ECAB` (SHA-256
  `d4f77d901683e993962fe4c0f03bec13c39415591f0b8751698c57bfbc6ba01a`), built
  from `3bc015862a0548db76ff5aab334aaf4d4e9ec93b` with pinned `MacKernelSDK`
  (`3f750085caa17ec3a7880f11c11bf4f48cd6a164`). `PhxBringup` remained build34
  (`2D6C39B3-1A0C-3E7F-979A-2821456A53B3`). Prior v10 `PhxAccel.kext` and AuxKC
  backed up locally for rollback.
- **Post-reboot baseline**: `1280x800` logical / `2560x1600` pixels / `120 Hz`
  / `2x` (`make check-build34-scanout-mode`), `IOFBCursorInfo` published as
  `128x128 32bpp` (104-byte descriptor), `debug.phxfb_zerocopy=1`,
  `debug.phxfb_hwcursor=0`, `zc_faults=0`, `zc_fallbacks=0`.
- **Opt-in activation and stress test (`debug.phxfb_hwcursor=1`)**:
  - Exercised cursor shape transitions (`arrow`, `iBeam`, `crosshair`,
    `pointingHand`, `openHand`, `closedHand`, `resizeLeftRight`,
    `resizeUpDown`), screen corner/edge positions (`(0,0)`, `(1279,0)`,
    `(0,799)`, `(1279,799)`), hide/unhide, and concurrent zero-copy flips.
  - Counters advanced cleanly: `phxfb_hwcur_images=0 -> 41`,
    `phxfb_hwcur_moves=0 -> 119`, `phxfb_zc_flips=506 -> 1178`
    (`nvaccel_iop_flips=1178`, 100% zero-copy), `phxfb_hwcur_errors=0`,
    `phxfb_zc_faults=0`, `phxfb_zc_fallbacks=0`, `phxfb_zc_tlb_flushes=3`
    (unchanged), `nvaccel_iop_fail=0`.
- **Runtime hot-toggle rollback and re-enable**:
  - Setting `debug.phxfb_hwcursor=0` immediately froze hardware cursor counters
    (`41` / `119`) with clean software-cursor fallback and zero errors.
  - Re-enabling `debug.phxfb_hwcursor=1` resumed hardware cursor updates
    (`41 -> 45` images, `119 -> 128` moves, `zc_flips=1483`, `0` errors/faults).
  - `WindowServer` remained on PID `204` with zero new crash/spin reports in
    `/Library/Logs/DiagnosticReports`.
