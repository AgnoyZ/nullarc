# Wave 13 W13-NM2 — Windowed First-Frame Present Attach Fix (Item 244)

**Status:** Offline root-cause fix, pure-CPU simulated offline units, offline
load-record guard, and CI wiring complete. The original real-window AppKit/
QuartzCore test has been isolated behind an explicitly authorized build-only
manual entry and is never executed by `test-wave13-nm2`, `NATIVE_METAL_ALL_TARGETS`,
or the offline CI runner. No `src/phxbringup/` changes (`kKextBuild=36` unchanged),
no kext/AuxKC/EFI/NVRAM/system mutations, no live GPU probes. Live re-acceptance
of Gate S2-4c (`metal_native_present_probe --windowed --live
--i-understand-live-gpu`) remains pending explicit owner authorization.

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

## 3. Offline Verification (Pure-CPU Simulation + Load Guard)

The original `tests/test_wave13_nm2_window_attach.m` initialized AppKit/
QuartzCore/CoreGraphics/Foundation and created a real `NSApplication`/
`NSWindow`/`NSView`/`CAMetalLayer` in the offline target (including the
CLI variant). Those paths connected to WindowServer and could create
PhxAccel GPU tasks even without an explicit Metal device (linking
Foundation/CoreFoundation alone transitively loads QuartzCore/Metal/
IOAccelerator in this environment). The test was therefore changed as follows:

- `tests/test_wave13_nm2_window_attach.m` is now a pure-CPU simulation. It
  compiles with `NVMTL_PRESENT_WINDOW_ATTACH_TEST_HOOKS`, creates fake
  layer/view/window/application objects with the ObjC runtime, injects
  environment queries (main-thread predicate, process name, NSApp state,
  CGWindowList owner records), and calls the production classification
  functions in `nvmtl_present_window_attach.h` verbatim. It links only
  libSystem/libobjc (plus the sanitizer runtime), never AppKit, QuartzCore,
  CoreGraphics, Foundation, CoreFoundation, Metal, or a real window.
- Scenario coverage is preserved and extended: (a) headless standalone layer
  before/after AppKit becomes available, (b) first-frame windowed
  `NSWindow`/`NSView` ownership with `superlayer == nil` and `delegate == nil`,
  (c) subsequent `superlayer != nil` hierarchy, (d) background-thread calls
  (headless, first-frame, superlayer, delegate), (e) unrelated/hidden/
  unordered windows with zero process-wide false positives, (f) simulated
  `WindowServer` identity via an injected process-name query (the test never
  borrows a `WindowServer` symlink/procname), plus nested subview search,
  delegate NSView.window and `superlayer` cases, CLI CGWindowList fallback
  ownership (self vs other PID, missing list), NSApp-authoritative rejection,
  and explicit rejection negatives.
- An offline load-record guard runs at simulation startup: it verifies the
  process's own dyld loaded images and a spawned child process's loaded images
  against a forbidden-framework/driver list (AppKit, QuartzCore, Metal,
  CoreGraphics, Foundation/CoreFoundation, IOKit/IOAccelerator, OpenGL,
  Vulkan/RADV/Turnip, libLLVM, NVMTLDriver, PhxAccel, PhxBringup, WindowServer).
  Harmless child fixture modes simulate a violation record and missing
  detection data; both must fail closed, while the harmless fixture passes.
- The Python contract test preflights both simulated binaries with `otool -L`,
  `nm -u`, and `nm -gU` before execution (no framework/transitive links, no
  framework/driver symbols, `_main` entry present, no missing detection data),
  and checks the header contract, `NVMTLObjects.m`/`NVMTLObjects.h` wiring,
  Makefile/CI registration, and that `kKextBuild` stays `36`. The Wave 12
  contract test continues to cover the shared header tokens;
  `tests/test_native_present_closure.c` covers the
  `nvmtl_present_native_execute_ex(window_attached=0/1)` fail-closed contract.

### 3.1 Explicitly Authorized Manual Real-Window Entry

The original real-window AppKit/QuartzCore scenarios live in
`tests/test_wave13_nm2_window_attach_real_window.m`. They are built as a
dynamic module (`build/tests/test_wave13_nm2_window_attach_real_window.dylib`,
not an internal executable payload) only by the build-only Makefile target
`test-wave13-nm2-real-window-manual`. The module is reached only through the
libSystem-only launcher `tests/test_wave13_nm2_window_attach_manual.c` and
`test-wave13-nm2-real-window-manual`: without the exact
`--i-authorize-real-window-test` token the launcher exits 3 and refuses before
resolving or `dlopen`-ing the module, so AppKit/QuartzCore/CoreGraphics/Metal
are not loaded on refusal. Only after the token check does the launcher
`dlopen` the adjacent module and call `w13_real_window_module_main`; the
module repeats the token check before any AppKit call. This manual target is
not reachable from the default `all`/`test` targets, `test-wave13-nm2`,
`NATIVE_METAL_ALL_TARGETS`, or `tools/nullarc_offline_ci.py`, and must not be
run without explicit owner authorization.

The offline contract test exercises the launcher against a harmless stand-in
module with missing, wrong, and correct confirmation tokens plus a missing
module path; the real AppKit module is never executed by the offline target.
The launcher preflight allows only libSystem plus the post-authorization
`dlopen`/`dlsym` symbols and verifies no `exec*`/`posix_spawn` executable
payload path remains.

### 3.2 Offline GFXOFF/METAL/VCN Simulation Isolation

The GFXOFF soak and P12 Python suites keep the real scripts unchanged and
inject only harmless stand-in commands. `--with-mix` tests supply fake
`PHX_SOAK_METAL_BIN` / `PHX_SOAK_VCN_SCRIPT` stand-ins (or missing paths, or a
temp-root script copy with unset injection), cover missing injection, wrong
exit status, and the correct pass path, verify the Wave32/RADV_PERFTEST
interlock passed to the stand-in, and prove the poison `PATH` is never
invoked. The built-in `--self-test` is also run under a poison `PATH` with
ambient `PHX_SOAK_*` variables redirected to prove it uses internal mocks
only. No real METAL/VCN payload or live hardware path is executed.

Wired into `Makefile` (`test-wave13-nm2`, `NATIVE_METAL_ALL_TARGETS`,
`test-wave13-nm2-real-window-manual` manual-only) and
`tools/nullarc_offline_ci.py` (`wave13-nm2-windowed-present-attach-fix` suite,
which runs only `make -j1 test-wave13-nm2` simulation/contract).

## 4. Remaining Live Acceptance (Not Run Here)

After owner approval, re-run Gate S2-4c (`--windowed` full opt-in) and confirm
`present_native_ok=1`, `radv_fallbacks=0`, `headless_rejects=0`, and the
`native present: success descriptor ... window_attached=1` log line, while Gate S2-4b
(headless) still reports `headless_rejects=1` and `radv_fallbacks=1`.
