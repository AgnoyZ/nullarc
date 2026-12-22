# Wave 13 W13-NM2 — Windowed First-Frame Present Attach Fix (Item 244)

**Status:** Offline root-cause fix, offline AppKit/QuartzCore unit test, and CI wiring complete.
No `src/phxbringup/` changes (`kKextBuild=36` unchanged), no kext/AuxKC/EFI/NVRAM/system
mutations, no live GPU probes. Live re-acceptance of Gate S2-4c (`metal_native_present_probe
--windowed --live --i-understand-live-gpu`) remains pending explicit owner authorization.

## 1. Observed Failure (Wave 12B Gate S2-4c)

`metal_native_present_probe --windowed --live --i-understand-live-gpu` with the full native
render/present opt-in (`NVMTL_RENDER_PRESENT=1`) rendered exact pixels (`exact=4096/4096`) but
the driver rejected the native present handoff:

- Driver log: `native present: used=0 reject_mask=0x200000 ... (attempts=1 ok=0 radv_fallbacks=1
  ... headless_rejects=1)`.
- Observer: `present_native_attempts=1 present_native_ok=0 present_radv_fallbacks=1
  present_headless_rejects=1`.
- The expected `native present: success descriptor ... window_attached=1` line never appeared.
- `0x200000` is `NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE` (`nvmtl_native_present_iosurface.h`).

### 1.1 Timing root cause

The probe follows the standard AppKit order:

1. `[NSApplication sharedApplication]` + `[NSApp setActivationPolicy:...]`;
2. create `NSWindow` (borderless) and `NSView` (`wantsLayer = YES; view.layer = metalLayer`);
3. `window.contentView = view`;
4. `[window orderFront:nil]`; `[NSApp activateIgnoringOtherApps:YES]`;
5. `[layer nextDrawable]` -> encode -> `[cb presentDrawable:drawable]` -> `commit` ->
   `waitUntilCompleted` -> only afterwards a 10 x 10 ms runloop pump.

A pure AppKit/CoreAnimation diagnostic (no Metal device, no drawable, no GPU submission)
reproduced the exact state at the instant `[window orderFront:nil]` returns, before the first
runloop turn:

```
[after_orderFront]  view.window=YES layer.superlayer=NO layer.delegate=NO del.window=NO
[after_orderFront]  CGWindowList owns_on_screen_window=0
[after_runloop]     view.window=YES layer.superlayer=YES layer.delegate=NO del.window=NO
[after_runloop]     CGWindowList owns_on_screen_window=1
```

The old `nvmtl_present_drawable_window_attached()` checked only `layer.superlayer != nil`,
`layer.delegate.window != nil`, and a process-wide `CGWindowListCopyWindowInfo` on-screen
window scan. All three were negative at `presentDrawable:` time on the first frame, so a real
windowed `CAMetalLayer` was misclassified as `window_attached=0` and failed closed to RADV
(`headless_rejects++`). The W12-NM1 headless leak fix was correct; its classification was
simply sampled too early and too coarsely.

## 2. Fix (Driver-Side, Generic for All AppKit/Metal First Frames)

The classification now lives in the header-only `src/nmplugin/nvmtl_present_window_attach.h`
(shared with the offline unit test; not linked as a separate object and does not link AppKit
into `NVMTLDriver.bundle`). `src/nmplugin/NVMTLObjects.m` includes it where the old static
helper was, and `nvmtlRecordDrawable:presentation:` stores `_presentDrawableLayer` plus the
classification in `_presentWindowAttached`.

Order of checks in `nvmtl_present_layer_window_attached()`:

1. **WindowServer fast path** — unchanged: if `getprogname()` is `WindowServer`, any drawable
   layer is display/window attached.
2. **QuartzCore layer tree** — walk `superlayer` from the layer; any non-nil superlayer means
   the layer is hosted in a layer/view hierarchy. A layer delegate (typically an `NSView`) with
   a non-nil `-window` also proves attachment. The delegate/`window` read is AppKit state and
   is only performed on the main thread; `superlayer` is QuartzCore state and is safe from any
   thread.
3. **AppKit first-frame ownership (`NSApp` window/NSView tree)** — the key fix for S2-4c:
   - `objc_getClass("NSApplication")` must be non-nil and `NSApp` (resolved via
     `dlsym(RTLD_DEFAULT, "NSApp")` and loaded atomically) must already be non-nil. The driver
     never calls `[NSApplication sharedApplication]`, so a pure CLI/headless process does not
     initialize AppKit and has no `NSApp`.
   - Only on the main thread (AppKit UI is main-thread state; off-main calls fail closed to
     RADV without touching AppKit, avoiding main-thread assertions/crashes).
   - Traverse `[NSApp windows]`; skip windows that are neither visible nor have
     `windowNumber > 0`; recursively walk each window's `contentView` `subviews` tree and
     compare `-[NSView layer]` pointer identity against the drawable's `CAMetalLayer`.
   - In the S2-4c state `view.layer == metalLayer` is already true immediately after
     `orderFront:` (the layer tree and delegate are not built yet), so the first frame is
     classified `window_attached=1`.
   - When `NSApp` exists this result is authoritative: if no `NSView` in any window holds the
     layer, the layer is headless/offscreen.
4. **Non-AppKit host fallback** — only when AppKit has no initialized `NSApp`: the existing
   process-wide `CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly)` /
   `kCGWindowOwnerPID` on-screen-window check. A pure CLI headless process owns no window, so
   this returns 0. This fallback is deliberately **not** consulted when `NSApp` exists, so a
   process that happens to own an unrelated window cannot mark a standalone offscreen
   `CAMetalLayer` as window-attached (zero false positives).

### 2.1 Commit-time re-check

`-[NVMTLCommandBuffer commit]` re-runs the layer classification once when
`_hasPresentDesc && !_presentWindowAttached && _presentDrawableLayer`, covering an app that
records `presentDrawable:` before the window/layer is attached and commits afterwards. The
retained layer (`_presentDrawableLayer` in `NVMTLObjects.h`) is cleared in both completion
paths (`nvmtlFinishNativeStatus` and `nvmtlFinishExecution`). Off the main thread the re-check
can still observe a superlayer tree and otherwise fails closed to RADV.

## 3. Offline Verification

New test `tests/test_wave13_nm2_window_attach.m` replicates the probe's NSWindow/NSView/
`CAMetalLayer` sequence without creating a Metal device or drawable (zero GPU submissions):

| Case | Scenario | Expected |
|---|---|---|
| a | standalone headless `CAMetalLayer` (no `NSApp`, and with `NSApp` but no window) | `0` |
| b | first-frame windowed `NSWindow` + `view.layer = metalLayer` + `orderFront:` (no runloop yet; asserts `superlayer == nil`, `delegate == nil`) | `1` |
| c | after a runloop turn (`superlayer != nil`) | `1` |
| d | background-thread calls on headless, first-frame, and attached layers | no crash / no AppKit main-thread violation; `0` / `0` / `1` |
| e | unrelated visible `NSWindow` + standalone offscreen `CAMetalLayer` | `0` (no process-wide false positive) |
| f | binary invoked as `WindowServer` (symlink) | `1` (WindowServer fast path) |

The test is built twice: an AppKit variant (full NSWindow scenarios) and a `-DW13_CLI_ONLY`
variant without AppKit linkage (pure-CLI headless path), plus a `WindowServer` symlink run from
`tests/test_wave13_nm2_window_attach_fix.py`. The Python contract test also checks the header
contract, `NVMTLObjects.m`/`NVMTLObjects.h` wiring, Makefile/CI registration, and that
`kKextBuild` stays `36`. The Wave 12 contract test was updated to look for the helper tokens in
the shared header; `tests/test_native_present_closure.c` continues to cover the
`nvmtl_present_native_execute_ex(window_attached=0/1)` fail-closed contract.

Wired into `Makefile` (`test-wave13-nm2`, `NATIVE_METAL_ALL_TARGETS`) and
`tools/nullarc_offline_ci.py` (`wave13-nm2-windowed-present-attach-fix` suite).

## 4. Remaining Live Acceptance (Not Run Here)

After owner approval, re-run Gate S2-4c (`--windowed` full opt-in) and confirm
`present_native_ok=1`, `radv_fallbacks=0`, `headless_rejects=0`, and the
`native present: success descriptor ... window_attached=1` log line, while Gate S2-4b
(headless) still reports `headless_rejects=1` and `radv_fallbacks=1`.
