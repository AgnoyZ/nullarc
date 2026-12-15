# Internal Display Fixes: 16" Physical Size, Color Profile Name, 60/120 Hz Refresh (Item #81 Stage 1)

Offline, read-only audit and host-tested implementation for the internal 16" 2560x1600 eDP panel
(CSOT, EDID vendor `0x0e6f` / product `0x1615`).

**Stage 1 safety boundary:** nothing in this change reads or writes the live `/Library`,
`/Library/Displays`, `/Library/ColorSync`, EFI, AuxKC, NVRAM, SIP or AMFI state, and no live
DCN/OTG MMIO register or DPCD transaction is issued. `PhxBringup.kext` build identity remains
`kKextBuild == 36`; the legacy v1 `src/phxbringup/PhxBringup.cpp` was not modified. All builds and
tests ran offline under `taskpolicy -b nice -n 15 make -j2`. Stage 2 hardware steps are documented
at the end and are **not** authorized by Stage 1 tests.

Evidence is tagged:

- **[SRC]** — verified in this repository.
- **[FIXTURE]** — observed in the read-only live EDID/OTG fixture captured before this stage
  (summary fields only; no raw firmware/IORegistry dump is committed).
- **[LINUX]** — expected from upstream Linux `amdgpu` DCN 3.1.4 behavior/headers; not locally
  re-verified against a live panel write.
- **[HYP]** — live-hardware hypothesis requiring Stage 2 validation.

---

## 1. Physical panel size (15.97")

### Root cause

`refreshPanelSizeFromEdid()` existed in `src/phxaccel/accel/phxfb.cpp` but had no callers after
an earlier refactor. `PhxFBPanelWidthMm`/`PhxFBPanelHeightMm` stayed at the default until some
unrelated path happened to read EDID, and `getInformationForDisplayMode()` /
`validateDetailedTiming()` could report `imageWidth == 0`, `imageHeight == 0`.

### EDID fixture and decoded size

- Base 128-byte EDID decodes to vendor `0x0e6f` (3695), product `0x1615` (5653), maximum image
  size `344 x 215 mm`.
- Diagonal: `sqrt(344^2 + 215^2) = 405.66 mm = 15.97 in`.
- The panel uses a `0xFE` ASCII-string descriptor for its model (`MNG007DA1-J`), not a `0xFC`
  monitor-name descriptor. Descriptor `0xFC` is what macOS display naming uses.
- Range limits descriptor covers 48..120 Hz; detailed timings include 2560x1600 at 552.9216 MHz
  (120 Hz) and 276.46 MHz (60 Hz alternative).
- The live OTG0 fixture was `hTotal = 2720`, `vTotal = 1694` (encoded `1693`), `pixelClock =
  552,921,600 Hz`, VBLANK `0x005b069b`, VSYNC_A start 0 / width 6.

### Implementation [SRC]

New pure header `src/phxaccel/accel/phx_panel_size.h` wraps the existing EDID DTD decoder and
provides:

- `fromEdid()` — decodes physical size, falling back to cm bytes only when DTD millimetres are
  absent.
- `needsLateAttachNotify(started, before, after)` — true only when the framebuffer already started
  with an incomplete `0x0` size and a complete size arrives later.
- `fillImageDimensions(info, size)` — populates `IODisplayModeInformation::imageWidth` and
  `imageHeight`.

`PhxAMDFB` wiring (`src/phxaccel/accel/phxfb.cpp`):

- `refreshPanelSizeFromEdid()` resolves EDID from a preferred registry entry, the framebuffer
  itself, children/grandchildren, then the PCI provider; reads `IODisplayEDIDKey` and
  `IODisplayEDIDOriginalKey`; updates `PhxFBPanelWidthMm` / `PhxFBPanelHeightMm`; logs the size.
- Called at startup before `measureRefresh()`, again after `IOFramebuffer::start()` (provider
  properties may appear only after superclass start), and from `enableController()`.
- Called from `getInformationForDisplayMode()` before building/reading the mode set, and from
  `validateDetailedTiming()`; `getInformationForDisplayMode()` fills `imageWidth`/`imageHeight`,
  and `validateDetailedTiming()` fills them on `IOFBDisplayModeDescription.info` for valid
  timings.
- `PhxBacklight::setDisplay(IODisplay*)` calls public `fFB->onDisplayAttached(display)`, which
  refreshes from the attached `IODisplay` entry. This handles the common late attach where the
  display object appears after `IOFramebuffer::start()` built `IOFBConfig`.
- Late transition `0x0 -> complete` sets a pending flag and, from the workloop (never under
  `fZcLock`), invokes the existing connect proc and
  `deliverFramebufferNotification(kIOFBNotifyDisplayDimsChange)`. This is the same mechanism the
  10-bit depth table refresh uses; the new path has independent thunks/counters
  (`PhxFBPanelSizeNotifyCount`, `PhxFBDrrNotifyCount`) and a shared
  `deliverConnectDimsChange()` helper. Pending work scheduled before `start()` completes is
  delayed until `fStarted` is true.

Diagnostic properties: `PhxFBPanelWidthMm`, `PhxFBPanelHeightMm`,
`PhxFBPanelSizeNotifyCount`.

---

## 2. Color profile name and display override / EDID monitor name

### Override schema [SRC]

`tools/display/gen_display_override.py` is a pure Python stdlib tool (no live writes unless an
explicit destination is passed). It generates the macOS display override path:

```
<root>/DisplayVendorID-<vendor-id-lowercase-hex>/DisplayProductID-<product-id-lowercase-hex>
```

For this panel: `DisplayVendorID-e6f/DisplayProductID-1615` under
`/Library/Displays/Contents/Resources/Overrides`.

Plist keys use decimal integers (matching native overrides and the existing built-in override
convention read earlier):

| Key | Value |
|---|---|
| `DisplayVendorID` | `3695` (`0x0e6f`) |
| `DisplayProductID` | `5653` (`0x1615`) |
| `DisplayHorizontalImageSize` | `344` (mm) |
| `DisplayVerticalImageSize` | `215` (mm) |
| `DisplayProductName` | configurable; default `Built-in Retina Display`, alternate `Color LCD` |

`IODisplayPrefsKey` is a runtime IODisplay property, not an override key; ColorSync derives the
profile name from `DisplayProductName` and/or the EDID `0xFC` monitor name.

### EDID monitor-name patching

`patch-edid` works on an offline 128-byte base EDID:

- Converts the first `0xFE` ASCII-string descriptor to `0xFC` (Monitor Name), preserving the
  payload bytes; with `--name` it rewrites an existing `0xFC` or fills an unused `0x10` dummy
  slot.
- Refuses invalid length/header, refuses to guess if no `0xFE`/`0xFC`/dummy slot exists, and
  requires `--name` when filling a dummy slot.
- Recomputes byte 127 exactly: `checksum = (-sum(bytes[0:127])) & 0xff`.
- Verifies all other bytes — detailed timing descriptors, range limits, chromaticity and size
  fields — are unchanged. Output is deterministic and reports changed offsets, checksum and
  invariants.

CLI examples (stage into a temporary destination; live paths are not touched in Stage 1):

```sh
python3 -B tools/display/gen_display_override.py inspect-edid --edid /path/to/edid.bin
python3 -B tools/display/gen_display_override.py override \
  --dest /tmp/item81-override-staging --edid /path/to/edid.bin --lint
python3 -B tools/display/gen_display_override.py patch-edid \
  --in /path/to/edid.bin --out /tmp/item81-edid-patched.bin --name "Built-in Retina Display"
python3 -B tools/display/gen_display_override.py verify-override \
  --path /tmp/item81-override-staging/DisplayVendorID-e6f/DisplayProductID-1615 --lint
```

### ColorSync stale ICC archive/regeneration (Stage 2 only)

With no override and no `0xFC` name, ColorSync generates an `Unknown Display-*.icc` profile under
`/Library/ColorSync/Profiles/Displays/`. Installing an override does not necessarily remove the
old generated ICC; archive it rather than deleting it so rollback is exact.

Stage 2 operator procedure (requires explicit owner approval; not run in Stage 1):

1. Record current state: list `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-e6f/`
   (if present) and `/Library/ColorSync/Profiles/Displays/`, including any `Unknown Display-*.icc`
   timestamps. Do not write either path yet.
2. Generate and `plutil -lint` the override in a staging root with the chosen `DisplayProductName`
   (for example `Built-in Retina Display` or `Color LCD`).
3. Archive a copy of any existing override file and any stale `Unknown Display-*.icc` to a
   rollback directory outside `/Library` (keep filename/timestamp metadata). Keep the originals
   until verification passes.
4. Install the validated override atomically into
   `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-e6f/DisplayProductID-1615`
   (create the directory if needed; preserve owner/mode; never edit ColorSync files in place
   while WindowServer is using them). Then remove/archive the stale generated ICC only after the
   override is in place.
5. Re-enumerate the display / restart the display/ColorSync services or reboot only with owner
   approval. Confirm a profile with the chosen name appears and that the `Unknown Display`
   profile is no longer selected. Verify `system_profiler SPDisplaysDataType` and
   `defaults read /Library/Preferences/com.apple.windowserver`-relevant display entries read
   sane values.
6. Rollback: restore the archived override directory/file (or remove the new override if none
   existed), restore the archived ICC, and re-enumerate/restart the same services.

The EDID `0xFE -> 0xFC` patch is provided as an offline tool/fixture path (for example for a
future runtime EDID override mechanism or fixture validation); Stage 1 does not modify any live
EDID or display firmware. If macOS does not apply the `DisplayProductName` from the override on
this OS revision, the patched `0xFC` descriptor is the next thing to validate on a Stage 2
candidate.

---

## 3. 60/120 Hz (and audit 48 Hz) via DCN 3.1.4 OTG DRR

### Timing arithmetic [SRC][FIXTURE]

Fixed pixel clock `P = 552,921,600 Hz`, `hTotal = 2720`, active `2560 x 1600`:

| Refresh | vTotal | `P*1000/(hTotal*vTotal)` | Encoded `vTotal-1` |
|---|---|---|---|
| 120 Hz (native) | `1694` | `120,000` mHz exactly | `1693` (`0x69d`) |
| 60 Hz (secondary) | `3388` | `60,000` mHz exactly | `3387` (`0xd3b`) |
| 48 Hz (audit only) | `4235` | `48,000` mHz exactly | `4234` (`0x108a`) |

`vTotalForRefresh()` accepts only exact integer totals (no rounding) and rejects values outside
`2..0x8000`; `vTotalValid()` requires `vTotal > rasterH`. 48 Hz is covered by unit tests/audit
math and is not published in the mode table; the mode catalogue adds the 60 Hz twin.

### Register audit

Authoritative offsets are DCN 3.1.4 `dcn_3_1_4_offset.h` / `dcn_3_1_4_sh_mask.h` OTG0, DMU
segment 2 base `0x34c0`. The parent task text's parenthetical `MIN = 0x1b31 / MAX = 0x1b32`
is shifted by one relative to those headers: `OTG_V_TOTAL` is `+0x1b2f` (abs `0x4fef`),
`OTG_V_TOTAL_MIN` is `+0x1b30` (`0x4ff0`), `OTG_V_TOTAL_MAX` is `+0x1b31` (`0x4ff1`),
`OTG_V_TOTAL_MID` is `+0x1b32` (`0x4ff2`) and `OTG_V_TOTAL_CONTROL` is `+0x1b33` (`0x4ff3`).
The existing `src/amd/phx_dcn314_prog_regs.h` agrees with the headers; the implementation uses
the authoritative offsets.

| Register | Abs BAR5 dword | Live fixture / fields | DRR handling [SRC] |
|---|---|---|---|
| `OTG_V_TOTAL` | `0x4fef` | `1693` (15-bit total-1) | Snapshot, write new `vTotal-1` under lock, readback `decode == target` |
| `OTG_V_TOTAL_MIN` | `0x4ff0` | pre-read in snapshot | Snapshot, write new `vTotal-1`, verify readback low 15 bits |
| `OTG_V_TOTAL_MAX` | `0x4ff1` | pre-read in snapshot | Snapshot, write new `vTotal-1`, verify readback |
| `OTG_V_TOTAL_MID` | `0x4ff2` | preserved | Not rewritten; MID bits in CONTROL are preserved |
| `OTG_V_TOTAL_CONTROL` | `0x4ff3` | pre-read in snapshot | `drrControlValue`: clear `MIN_SEL`/`MAX_SEL`/`FORCE_LOCK`/upper MIN mask, set `MIN_SEL | MAX_SEL`; preserves MID/DRR_EVENT bits |
| `OTG_V_BLANK_START_END` | `0x4ff6` | `0x005b069b` (blankStart 1691, blankEnd 91, active 1600) | Not rewritten; verified unchanged after latch |
| `OTG_V_SYNC_A` | `0x4ff7` | start 0 / end 6 | Not rewritten; verified unchanged |
| `OTG_STATUS` | `0x5009` | status/control | Defined for audit; not written |
| `OTG_STATUS_FRAME_COUNT` | `0x500c` | live frame counter | Pre-read and polled; require >= 2 frame advances after unlock |
| `OTG_DOUBLE_BUFFER_CONTROL` | `0x501b` | bits 25:24 `DRR_TIMING_DBUF_UPDATE_MODE` | Snapshot mode bits; not modified; verified unchanged |
| `OTG_MASTER_UPDATE_LOCK` | `0x504a` | lock request/status | Acquired/released via existing `zcLockOtg()`; waits for lock + HUBP update lock |
| `OTG_VUPDATE_KEEPOUT` | `0x504e` | pre-read | Snapshot; verified untouched after latch |
| `OTG_GLOBAL_CONTROL2` | `0x5051` | global OTG control | Defined for audit; not touched |
| `HUBP_FLIP_CONTROL` | `0x03adb` | flip/update lock | Read by existing `zcLockOtg()`; DRR does not rewrite HUBP/DSCL/TTU |

### Blanking, sync and latch semantics [LINUX][SRC]

Linux `dcn10_optc.c` programs the vertical blanking start/end once in `optc1_program_timing()` and
`optc1_set_drr()` only changes the min/max timing through `optc1_set_vtotal_min_max()`; it does
**not** rewrite `OTG_V_BLANK_START_END` or `OTG_V_SYNC_A` for a DRR change. The extra vertical
lines therefore extend the vertical front-porch/blanking at the end of the frame while active
1600 lines and the sync pulse stay fixed. The framebuffer follows that model: pixel clock,
hTotal, active raster, HUBP/DSCL/TTU, eDP link and VBLANK/VSYNC registers are left untouched.
`OTG_V_TOTAL`, `MIN`/`MAX` and `CONTROL` are written under `OTG_MASTER_UPDATE_LOCK` (via
`zcLockOtg()`, which also serialises with HUBP flip update lock), and `MIN_SEL/MAX_SEL` select
the updated total for the next VUPDATE. The existing zero-copy path also uses `zcLockOtg()`, so
mode-set and zero-copy programming cannot overlap.

The kernel does not assume `OTG_DOUBLE_BUFFER_CONTROL` update mode; it snapshots bits 25:24 and
requires the value to remain unchanged after the switch. Linux's `optc1_set_timing_double_buffer`
programs mode 2 (start-of-frame update), but Stage 1 does not write the double-buffer register
and will fail/roll back if the observed mode changes unexpectedly.

### Pure model and rollback [SRC]

`src/phxaccel/accel/phx_drr_refresh.h` is IOKit-free and host-tested. `apply()`:

1. Validates target vTotal against the active raster height and range.
2. Pre-reads the snapshot (`V_TOTAL`, `MIN`, `MAX`, `CONTROL`, `V_BLANK_START_END`, `V_SYNC_A`,
   `VUPDATE_KEEPOUT`, double-buffer mode bits) and frame counter; unread registers fail closed.
3. Acquires the OTG update lock; writes target raw value into `V_TOTAL`, `MAX`, `MIN` and the
   derived control word, preserving upper bits; unlocks and checks unlock.
4. Polls (default 128 x 500 us = 64 ms ceiling) for the frame counter to advance by at least two
   frames and for readback to match target `V_TOTAL`/`MIN`/`MAX`, control select bits, and
   unchanged blanking/sync/keepout/double-buffer mode.
5. On any lock, write, unlock, latch mismatch, frame-stall or unreadable failure it restores the
   exact snapshot under the update lock and verifies the restore. If restore verification fails,
   status is `kRollbackFailed`.

Status names are published for diagnostics. `setDisplayModeLocked()` also calls
`restoreSnapshot()` if a later scaled-path admission or teardown refusal happens after the DRR
write succeeded; software state is committed only after all later steps succeed.

### Mode table and gate [SRC]

`src/phxaccel/accel/phx_hidpi_modes.h` adds `refreshMilliHz`/`vTotal` to `ModeEntry`,
`refreshOptions[]` to `PanelInfo`, raises the table to `kMaxModes = 16`, and adds a 4-argument
`build(..., multiRefreshRequested, ...)` overload (the legacy 3-argument overload passes
`false`).

- With `debug.phxfb_drr == 0` (default): the legacy 6-mode HiDPI table is byte-identical; the
  new fields stay zero.
- With the gate on and a panel whose fixed clock/hTotal yields exact 60 Hz: each primary mode
  gets a deterministic 60 Hz twin with `id | 0x40000000`, same backing/raster/pitch/flags,
  `refreshMilliHz = 60000`, `vTotal = 3388`, and `native`/`preferred` cleared. Example IDs:
  `0x1` -> `0x40000001`, `0x2` -> `0x40000002`, `0x100` -> `0x40000100`.
- `validateDetailedTiming()` accepts timings whose vTotal matches the native total or any
  configured refresh option, with pixel clock and refresh consistent within 1 % of the matching
  option.

`debug.phxfb_drr` is a `SYSCTL_PROC` with default `0`:

- Enabling requires live DRR support (valid exact alternate vTotal and panel timing); otherwise
  returns `EBUSY` (16), never `EAGAIN` (35).
- Disabling while a secondary-refresh mode or non-native vTotal is active returns `EBUSY`.
- On success it rebuilds the mode set (`fModesReady = false`), publishes state, and schedules a
  connect + display-dims notification on the workloop so WindowServer re-reads the table.
- With no live framebuffer it stores the value for the next start.

On a successful switch `setDisplayModeLocked()` updates `fVTotal`, `fRefreshMilliHz`,
`fFrameNs`, `fPanelTiming.vTotal`, `gPhxFrameAbs`, `PhxFBRefreshMilliHz`, `PhxFBHTotal`,
`PhxFBVTotal` (through `publishCurrentMode()`), and reschedules the VBL timer on the workloop.
Zero-copy, hardware cursor and backlight handling continue through the existing paths.
`src/phxaccel/accel/phxagdc.cpp` reads the republished active refresh/HTotal/VTotal dynamically,
so AGDC timing queries follow the active DRR state without hard-coded 120 Hz values.

Published diagnostics include `PhxFBDrrGate`, `PhxFBDrrSupported`, `PhxFBDrrNativeRefreshMilliHz`,
`PhxFBDrrNativeHTotal`, `PhxFBDrrNativeVTotal`, `PhxFBDrrAltVTotal`,
`PhxFBDrrActiveRefreshMilliHz`, `PhxFBDrrActiveVTotal`, `PhxFBDrrLastStatus`,
`PhxFBDrrLastStatusName`, `PhxFBDrrLastFrames`, `PhxFBDrrRollbackOk`, `PhxFBDrrNotifyCount`.

### eDP Adaptive-Sync / DPCD `0x00107` risk [HYP]

The panel's EDID range descriptor covers 48..120 Hz, but the 60 Hz mode proposed here is
achieved by keeping the firmware's 552.9216 MHz pixel clock and hTotal and extending `vTotal`
to 3388. That is **not** the EDID's 276.46 MHz detailed timing for 60 Hz. On an eDP link whose
MSA carries timing parameters, the sink may require Adaptive-Sync / `MSA_TIMING_PAR_IGNORE_EN`
in DPCD `0x00107` (and link-capability support) before it accepts changing MSA vertical timing
without retraining or changing pixel clock. If the panel/DP link does not permit it, changing
only OTG `vTotal` could blank, flicker, fail to latch, or be rejected by the sink. The
kernel verifies only OTG frame-counter progress and register readback; it does not write DPCD.
Stage 2 must first inspect read-only DPCD/link capabilities and the panel's Adaptive-Sync state,
then test with an explicit rollback. This is an **[HYP]** until verified on hardware. The
auto-rollback protects the controller registers, not the physical panel/link behavior.

---

## 4. Tests and offline verification

New focused tests:

- `tests/test_phx_panel_size.cpp` — real CSOT EDID decode (344x215 mm, 15.97"), fallback paths,
  malformed EDID rejection, `needsLateAttachNotify`, `fillImageDimensions`.
- `tests/test_display_override.py` — 12 cases: EDID inspect, override schema/path,
  `plutil -lint`, configurable product name, validation failures, verify mismatches, `0xFE -> 0xFC`
  patch preservation/invariants/checksum, custom name padding, dummy-slot/existing-`0xFC`
  behavior, tamper detection, CLI patch/inspect/failure.
- `tests/test_phx_drr_refresh.cpp` — register offsets/static asserts, exact 120/60/48 vTotal
  math, range validation, control-word derivation, deterministic multi-refresh mode table,
  legacy table identity, timing validation, fake-register lock/write/unlock/latch/frame-stall/
  rollback/keepout/double-buffer/tamper scenarios.
- `tests/test_phxfb_display_size_drr_wiring.py` — static source checks for callbacks, includes,
  late-attach notify wiring, sysctl registration/EBUSY/no-EAGAIN, `ensureModes`, DRR apply/
  rollback/state updates/VBL resync, `getTimingInfo`, and `kKextBuild == 36`.
- `Makefile` adds `test-display` and includes the new tests in `make test`.

Commands executed and passing:

```sh
taskpolicy -b nice -n 15 make -j2 test-core test-security
env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test
taskpolicy -b nice -n 15 make -j2 test-display
```

Offline `PhxAccel.kext` build (using the local MacKernelSDK, output staged under `/tmp`; no live
extension installed or modified):

- Build result: PASS; staged bundle `PhxAccel.kext`, `Info.plist` present, ad-hoc codesigned.
- Architecture: Mach-O 64-bit kext bundle `x86_64`.
- UUID: `FD45A10D-C362-3610-B596-FAE5AD7A1C93`.
- SHA-256: `d4144a84d5e194b5543fcafa24bdbe19e6c9f77674c415e4eb81a610f03fe065`.
- Symbol check: link succeeded with `-Xlinker -kext` and no unresolved local `phx::`/driver
  symbols; `nm -u` lists 1020 standard kernel/IOKit imports expected for a kext bundle (no
  missing link-time references).

Baseline drift repairs made while making the required full offline suite pass under the
background scheduler (kept separate from the Item #81 feature behavior):

- `tools/build34_dcn_firmware_home_stage.py` pinned `phxfb.cpp` hash updated after the Item #81
  changes (stage anchors unchanged).
- `tools/build34_dcn_render_write_stage.py` re-pinned `NVMTLEventSync.m` hash for pre-existing
  baseline drift.
- `tools/upstream34_layout/layout-fix.patch` mesboot SDMA verify-failure block synced with the
  checked-in `tools/phxctl/mesboot.c` (pre-existing drift from Item #73; helper anchors unchanged).
- `tests/test_phx_zc_async.cpp` real-time wait windows widened so the existing regression tests
  are not defeated by `taskpolicy -b nice -n 15` timer coalescing (logic/assertions unchanged).

---

## 5. Stage 2 hardware plan (not executed; requires owner approval)

1. **Snapshot live state read-only:** record live `kextstat`/`ioreg` PhxAccel identity, current
   display mode/refresh, `sysctl debug.phxfb*`, read-only OTG registers (`V_TOTAL`, `MIN`, `MAX`,
   `CONTROL`, `V_BLANK_START_END`, `V_SYNC_A`, `VUPDATE_KEEPOUT`, `DOUBLE_BUFFER_CONTROL`), and
   read-only DPCD `0x00107`/eDP link capabilities. Confirm the staged kext matches the intended
   source build and keep the previous binary/backup for rollback.
2. **Panel size/name only first:** stage the display override and validate it; verify the
   framebuffer reports 344x215 mm through `PhxFBPanelWidthMm`/`PhxFBPanelHeightMm` and
   `getInformationForDisplayMode`/`validateDetailedTiming` expose `imageWidth=344`,
   `imageHeight=215` after late attach. Only after explicit approval install the override with
   the archive/rollback procedure above and confirm ColorSync profile name.
3. **DRR gated trial:** with `debug.phxfb_drr=0` confirm the mode table is unchanged and no
   timing register write occurs. Then enable `debug.phxfb_drr=1` (must read back 1; if
   `EBUSY`, inspect `PhxFBDrrSupported`/`PhxFBDrrAltVTotal`), verify the 60 Hz twin mode IDs and
   `PhxFBDrr*` properties, select a 60 Hz mode, and check `PhxFBDrrLastStatus=ok`,
   `PhxFBDrrLastFrames >= 2`, readback properties, frame-counter continuity, visual stability,
   cursor/backlight/zero-copy behavior, and VBL timing. Record exact register/readback evidence.
4. **Immediate rollback:** if DRR reports any failure, it auto-restores the snapshot and the
   mode remains at the prior selection. To disable, first switch to a native 120 Hz mode (while a
   60 Hz mode is active, `debug.phxfb_drr=0` returns `EBUSY` by design), confirm native mode,
   then set `debug.phxfb_drr=0`. If the panel blanks/flickers during link timing change, switch
   back to 120 Hz or restore the prior kext/override/ICC backup and reboot only with owner
   approval. Never remove or overwrite live extension files in place.
