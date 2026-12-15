# WindowServer Compositor Optimization & Audit (Item #83, Stage 1)

Status: **offline audit and staged candidate only**. No live bundle, kext, AuxKC, NVRAM,
`nvrm610.conf`, `app-profiles.conf`, EFI, or GPU/MMIO state was changed. No GPU workload was
submitted and no hardware acceptance is claimed. This document reports the code audit, the
safe offline fixes, the pure CPU regressions, and one read-only profiling helper.

Branch: `AgnoyZ/item83-windowserver-opt`

## 1. Executive summary

| Area | Finding | Stage 1 disposition |
| --- | --- | --- |
| Accelerator service name | `nvmtl_vk_accel_surface_wait()` looked only for `NVAccel`; this tree publishes the accelerator as `NMXAccel`. The check returned 0 on NullArc, so WindowServer never entered the early per-part ordering. | Fixed to match both classes and to honor `NVMTL_NO_WS_EARLY_MARK=1`; pure matcher plus compiled production function tested. |
| `holds->early` on AMD/RADV | Per-part release is safe only when publication takes no surface lock and no copy-out. A private per-process surface (or a refused commit dirty mark) can otherwise be released ready before its CPU copy-out, exposing stale system memory to a display/page-off waiter. | Fail-closed eligibility gates: early ordering only for host-backed surfaces or shared-VRAM surfaces whose commit dirty mark succeeded. All other command buffers keep the legacy whole-command-buffer ordering. |
| Exact receipt vs legacy arm | With early marks, `nvmtl_ws_part_landed()` can call the legacy newest-ticket surf-share arm before the exact submit receipt is published, allowing a newer ticket or an already-composited record to make the exact publish fail. | Exact receipt publication now precedes per-part release in the early path; the non-early order is unchanged. Fallback semantics remain silent/refusal-safe. |
| Visible-function memo | `nvmtl_needs_visible_link()` re-ran the translator for every query and cached nothing. | NullMoth `#567`-style `os_unfair_lock`-protected weak-key memo caches only definite JSON-array answers; errors, unparsable replies and missing translator fall back and retry. Empty/nil AIR bypasses the memo. |
| `NVMTL_RP_LIGHT=1` | WindowServer-only exit-dependency elision is covered for the serial render/blit/compute paths by the next pass entry dependency, copy/blit full barriers, the first compute dispatch barrier, and the end-of-command-buffer memory barrier. Two residual edge cases are documented below. | Keep it opt-in. Verdict: safe for WindowServer's serial compositor usage with the documented conditions; not enabled by default. |
| WindowServer STIME | A live 5 s sample shows `CompositorMetal::composite` dominated by `newTextureWithDescriptor:iosurface:plane:`; the largest leaf is a synchronous GPUVM UNMAP from `nvmtl_surface_keep()` evicting a backing whose transient IOSurfaceRef went away, immediately followed by a re-map/export of the same surface. | Bounded 500 ms grace plus 64-entry / 256 MiB caps added to `nvmtl_surface_keep()`; `NVMTL_SURF_KEEP_GRACE_MS=0` restores old behavior. Background release is documented but deliberately not enabled in Stage 1. |

## 2. Scope and invariants preserved

- `kKextBuild` remains **36** in `src/phxbringup/v2/PhxV2Tables.h`.
- Legacy `src/phxbringup/PhxBringup.cpp` has **0 lines changed**.
- Wave32 interlocks (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing `cswave32`,
  scoped `NVMTL_ALLOW_NN`) are untouched.
- No live path was mutated: no `/Library/GPUBundles`, `/System`, `/Library/Extensions`,
  `/Volumes/EFI`, `kmutil`, NVRAM, `nvrm610.conf`, or `app-profiles.conf` operation was run.
- License/SPDX headers remain intact. The staged plugin is an ignored local build artifact and
  is not committed.

## 3. `NVAccel` vs `NMXAccel` surface-wait probe

### 3.1 Root cause

`src/nmplugin/nvmtl_vk.c` matched only `IOServiceMatching("NVAccel")`. The NullArc accelerator
publishes its IOClass as `NMXAccel` (`src/phxaccel/accel/nmx_accel_names.h`; the Info.plist
IOClass follows it), and `src/phxaccel/accel/nvrm-accel.cpp` sets `NVAccelSurfaceWait=1`
unconditionally in `start()`. On NullArc the probe therefore returned 0:

- `nvmtl_ws_surface_wait()` stayed false;
- `nvmtl_ws_mark_pending()` never marked shared VRAM newest at commit;
- `holds->early` was never set;
- the entire per-part early ordering added for WindowServer remained dead code.

### 3.2 Fix and kill switch

`nvmtl_vk_accel_surface_wait()` now:

1. honors `NVMTL_NO_WS_EARLY_MARK=1` before any IOKit lookup;
2. probes `NVAccel` and `NMXAccel`, in that order;
3. reads `NVAccelSurfaceWait` from each matching service;
4. returns 1 only when `NVAccelSurfaceWait == 1` for a matching class.

The pure matcher lives in `src/nmplugin/nvmtl_accel_wait.h`, so the five required cases are
tested without an IOKit service:

- `NVAccel` and property 1 -> match;
- `NMXAccel` and property 1 -> match;
- missing service -> no match;
- property 0 (or a value other than 1) -> no match;
- `NVMTL_NO_WS_EARLY_MARK=1` -> no match (and the compiled production function makes zero
  IOKit lookups in that case).

The production function signature and position (`int nvmtl_vk_accel_surface_wait(void)`) were
preserved because the build34 DCN present staging script anchors on it.

## 4. `holds->early` on AMD/RADV: the complete ordering audit

### 4.1 The AMD backing model

On NullArc (`nvmtl_gpu_headless()` is true for vendor != 0x10de):

- `pnvk_surface_dirty == NULL`;
- `nvmtl_vk_surface_mark_newest()` returns `-1`, so `nvmtl_vk_surface_dirty()` is a safe no-op;
- `_vramOn` is false for shared IOSurface textures;
- `nvmtl_vk_surface_share_on()` is false.

An IOSurface-bearing texture is therefore either:

1. **host-backed** (`_hostOn = YES`): the GPU writes the IOSurface's own pages and
   `nvmtlSurfaceOutDirtied:` returns YES immediately, with no lock and no copy; or
2. **private-copy** (`_hostOn = NO`, `_hostCopy` possibly YES): the image is private and
   `nvmtlSurfaceOutDirtied:NO` locks the IOSurface and either uses an imported host buffer
   (`nvmtl_vk_image_host_xfer`) or reads the image back (`nvmtl_vk_image_read`).

The early ordering releases the kernel ready mark in `nvmtl_ws_release()` when the last part
holding a surface lands, and only then publishes the deferred textures through
`nvmtl_ws_publish_settled()`. For host-backed textures that is correct: the GPU's writes are the
surface's pages, so a display/page-off waiter woken by the ready mark sees final pixels. For a
private-copy texture it is a real race: the waiter can wake after the ready mark but before the
CPU copy-out, and read stale system memory (blank pane / torn band).

### 4.2 Checked invariants

- **Mark once per surface plane.** `nvmtl_ws_mark_pending()` deduplicates by
  `((uint64_t)sid << 8) | (plane & 0xff)` and increments `nvmtl_ws_pending_holds` once per unique
  IOSurface ID; `tests/test_nmplugin_ws_mark_once.py` still compiles that exact block from the
  production source.
- **Last holder release only.** `nvmtl_ws_release()` removes the holder and returns while
  `nvmtl_ws_pending_holds` still has another count for the sid. Overlapping WindowServer command
  buffers therefore cannot release a surface another committed command buffer still writes.
- **No publication while held.** `nvmtl_ws_defer()` records one latest publication per texture
  under `nvmtl_ws_lock`; the last release moves that surface's waiting list into `settled`.
  Publication runs after the release, and a later part's write cannot be bypassed by an earlier
  part's copy.
- **Exact receipt identity.** `nvmtlAdvancePart` only publishes when one part has one
  `NVMTLFrameTarget`, one non-zero receipt seq and matching surface/plane/generation; no global
  newest-ticket guess is used.

### 4.3 Hazard and fail-closed fix

`nvmtl_ws_mark_pending()` now computes early eligibility in two stages:

- `nvmtl_ws_early_possible(cb)`: every surface-bearing texture in `cb->_parts` must have a root
  that is host-backed, or shared VRAM with both the root and the texture marked `_vramOn`.
  Otherwise early is false before any commit dirty mark is attempted.
- `nvmtl_ws_early_dirtied_ok(cb, holds->dirtied)`: after the commit dirty marks, every
  surface-bearing texture must still be host-backed, or shared VRAM whose own texture object is
  in `holds->dirtied`. A refused mark downgrades the whole command buffer to legacy ordering.

Consequences:

- NullArc's private-copy surfaces fail the pre-gate and keep the original whole-command-buffer
  ordering. No ready mark can precede their CPU copy-out.
- Host-backed WindowServer surfaces — the path the live sample actually exercised — take the
  early per-part ordering and avoid holding all marks until command-buffer end.
- A view inherits backing flags from its root for the gate, but `holds->dirtied` identity is
  checked per texture object because `nvmtl_ws_defer`/`publish_settled` use that exact object.
  A root-only dirty mark does not make an unmarked view early-safe.
- Non-surface textures (buffer-backed or `_surf == nil`) never gate early eligibility and are
  ignored by both checks.

This is deliberately fail-closed. If any future backing state is not known to be no-copy-safe,
WindowServer gets the legacy ordering rather than a ready mark before a copy-out.

### 4.4 Exact receipt vs legacy surf-share arm

The legacy path has two surf-share publications:

- `nvmtl_ss_publish_receipt()` with the exact single-submit receipt; and
- `nvmtl_surf_share_arm(sid)` (the newest-ticket fallback) called by
  `nvmtl_vk_surface_gpu_mark()` when a real surface's ready mark returns status 0.

In the non-early path the exact receipt is published before the end-of-command-buffer ready mark,
so the legacy arm runs after it. In the original early path the per-part release ran first, so the
legacy arm could consume a newer ticket for the surface or transition the exact version to
Composited before the exact publish. `SurfaceReady::arm()` is idempotent for the same
binding/generation/producerId, but `composited()` accepts only a Ready record; an older exact seq
can also be refused as `StaleHandle` after a newer record exists. That would leave a successful
submit reporting `publish-refused` and could let a newer overlapping frame's ticket drive the
legacy arm.

Fix: in the early path, `nvmtlAdvancePart` publishes the exact receipt **before**
`nvmtl_ws_part_landed()` releases marks. The non-early path keeps its original order:
part publication, exact receipt, settled publication, end-of-buffer ready marks. The helper
`nvmtl_ws_publish_part_receipt()` preserves the old validation/fallback semantics. Any refusal
still falls back to the copy/mark path that already succeeded; it never fails the command buffer.

### 4.5 Verdict

For the audited NullArc/RADV paths, with the gating and receipt-order fixes:

- host-backed surfaces: per-part ready release after all parts writing the sid have landed, with
  publication deferred until no holder remains — no known blank-pane/torn-band window;
- private-copy surfaces: legacy ordering, unchanged from the proven behavior;
- overlapping command buffers: the kernel pending-hold count plus the per-sid deferred list
  prevent an earlier completion from releasing or publishing a surface a later command buffer
  still writes;
- surf-share: exact receipt is consumed before the legacy newest-ticket arm in both paths.

## 5. Visible-function reference memo (`g_vlink_memo`)

`nvmtl_needs_visible_link()` previously called `xlate_vrefs` on every query. The port in
`src/nmplugin/NVMTLLibraryLoad.m` adds:

- `os_unfair_lock g_vlink_memo_lock`;
- `NSMapTable<NSString *, NSNumber *> *g_vlink_memo` created with
  `[NSMapTable weakToStrongObjectsMapTable]` (weak keys, strong boxed BOOL values);
- lookup before the translator call, store only after a successful `xlate_vrefs` reply that
  parses as an `NSArray`;
- no cache entry when the translator is unavailable, `xlate_vrefs` fails, the reply is not an
  array, or JSON parsing fails; those paths return the existing `why`-string fallback and retry
  on the next call;
- empty and nil AIR bypass the memo entirely.

Tests compile the production block with translator doubles and prove: same AIR object calls the
translator once; a definite empty array caches NO and wins over the fallback text; an error
fallback is retried and can later become a cached definite answer; an unavailable translator or
missing symbol fallback is not cached; empty/nil AIR never calls the translator and leaves the
memo empty. A concurrent-access test is not claimed; the lock covers map access and the translator
call runs outside it.

## 6. `NVMTL_RP_LIGHT=1` audit

### 6.1 What changes

`nvmtl_rp_light()` is enabled only when `getprogname() == "WindowServer"` and
`NVMTL_RP_LIGHT=1` at process start (it is cached). Both render-pass builders then drop the
subpass-exit dependency (`deps[1]`: subpass 0 -> external, ALL_COMMANDS/MEMORY_WRITE ->
ALL_COMMANDS/MEMORY_READ|WRITE). The entry dependency (`deps[0]`, external -> subpass 0) and the
framebuffer-fetch dependency (`deps[2]`, when applicable) remain. At submit,
`nvmtl_vk_submit_begin_at()` emits a full ALL_COMMANDS -> ALL_COMMANDS|HOST memory barrier
(`MEMORY_WRITE -> HOST_READ|MEMORY_READ`) for a light command buffer when no render pass is open.

### 6.2 Path-by-path coverage

- **Next render pass:** its entry dependency is a full ALL_COMMANDS/MEMORY_WRITE ->
  ALL_COMMANDS/MEMORY_READ|WRITE barrier, so it covers the previous pass's writes and the
  attachment layout transition.
- **Blit/copy paths:** `nvmtl_vk_cmd_copy_image_sub3`, the buffer/image copies, fills and word
  writes call `nvmtl_vk_cmd_barrier()` (ALL_COMMANDS -> ALL_COMMANDS, MEMORY_WRITE ->
  READ|WRITE) before their transfer; the short-circuit when a layout already matches is
  preceded by that full barrier.
- **Compute:** every serial compute dispatch follows `nvmtlE78Barrier`; the first dispatch in a
  serial compute encoder uses a full barrier after render/blit encoder creation flushes the G79
  state. Later compute-to-compute transitions use the narrower
  COMPUTE -> COMPUTE / SHADER_WRITE -> SHADER_READ|WRITE|UNIFORM_READ barrier, which is valid for
  compute-to-compute. Sampled-image preparation uses a full source barrier into COMPUTE_SHADER.
- **Host/fence and readback:** the end-of-command-buffer memory barrier makes colour writes visible
  to the fence and to host reads; readback/copy command buffers also begin with full barriers.
- **Present/export:** the zero-copy and copy-out paths run after the completion/fence ordering, so
  they observe the same end-of-buffer visibility rule.

### 6.3 Residual edges (do not ignore)

1. An **explicit concurrent compute encoder** using the `NVMTL_E78_H7` path can choose kind 2 (no
   barrier) for its first dispatch after a render pass. Before light, the render pass's exit
   dependency ordered it. WindowServer's normal compositor path is serial, but this combination
   must not be enabled without a targeted test.
2. Pre-pass transfer clears/full clears emit a TOP_OF_PIPE -> TRANSFER barrier with
   `srcAccess = 0` and a layout of UNDEFINED. If the same image was written by a previous render
   pass in the same command buffer, ordering formally depends on RADV's queue/UNDEFINED handling
   and the later full barriers. No WindowServer failure was found in the audited serial paths,
   but this is the second reason to keep the switch opt-in and A/B tested.

### 6.4 Verdict and safe A/B procedure

Verdict: **acceptable for WindowServer's serial render/blit/compute composition**, with the
end-of-command-buffer host barrier as the required companion. Do not enable it for a process that
uses explicit concurrent compute on the H7 path or for a pass sequence relying on pre-pass clears
of an image written by the immediately preceding pass without an intervening full barrier.

Offline Stage 1 does not run this A/B. For a later owner-approved hardware session:

1. Baseline with the existing WindowServer profile and `NVMTL_RP_LIGHT` unset; restart
   WindowServer/login session as the operator runbook requires.
2. Candidate: set `NVMTL_RP_LIGHT=1` for WindowServer only (through the existing approved
   per-app/profile or launch-environment path used by the operator; do not edit live config from
   this item), and restart the same session.
3. For each arm, run `tools/bench/ws_profile_snapshot.sh --duration 60 --with-sample` as root,
   plus a fixed desktop workload; compare WindowServer `ps` TIME, `top` CPU share, the
   `debug.phx*` counters, and the leaf frames in `sample WindowServer`.
4. Visual checks: typing in Spotlight/Messages, Dock icons, menu-bar translucency, window
   dragging, full-screen video, no missing glyphs or stale top bands.
5. Rollback is immediate: unset `NVMTL_RP_LIGHT`, restart the session, confirm the old dependency
   is back (or use the staged binary rollback described in the release record).

## 7. WindowServer STIME and the live surface-keep finding

### 7.1 Live evidence incorporated

A read-only 5-second `sample WindowServer` (PID 204, 1 ms interval) taken outside this offline
item shows:

- `CGXUpdateDisplay`: 1849 samples on `ws_main_thread`;
- `CompositorMetal::composite`: 922 samples;
- **604 / 922 (65.5%)** inside `-[NVMTLDevice newTextureWithDescriptor:iosurface:plane:]`:
  - 270 samples: `nvmtl_surface_keep` -> `-[NVMTLTexture dealloc]` (246) ->
    `radv_amdgpu_winsys_bo_destroy` -> `acd_kext_gem_va` UNMAP (204 `IOConnectCallMethod`) +
    `acd_kext_bo_free` (26), running synchronously on `ws_main_thread` inside
    `@synchronized(device)`;
  - 231 samples: `nvmtl_surf_share_import_host` -> `radv_bo_from_ptr` -> `acd_kext_gem_va` MAP
    (201 `IOConnectCallMethod`) + `amdgpu_vamgr_find_va` (16);
  - 95 samples: `nvmtl_surf_share_bind_surface` -> `phx_ss_export` (78
    `IOConnectCallStructMethod`).
- A second chain: 339 samples in `commitAndWaitUntilSubmitted` -> `waitUntilScheduled`, waiting
  on the worker thread; that worker spent 84 samples in `acd_kext_wait_seq`, 85 in
  `phx_ss_arm_acked` + `phx_ss_composite`, and 40 in `acd_kext_submit`.

The mechanism matches the source: `nvmtl_surface_keep()` scanned every retained backing on every
insert and immediately removed any whose `CFGetRetainCount(_surf) <= 1`. In WindowServer the
client's window IOSurface lives across frames in the client process while WindowServer releases
its transient local `IOSurfaceRef`; the backing was therefore evicted and unmapped every frame,
then re-imported, re-mapped and re-exported milliseconds later on the next frame.

### 7.2 Safe Stage 1 fix: bounded grace and caps

`src/nmplugin/NVMTLDevice.m` now keeps an unreferenced backing for a bounded grace window instead
of evicting it immediately:

- default `NVMTL_SURF_KEEP_GRACE_MS=500`; `0` is the kill switch and restores immediate release;
- values above 5000 ms clamp to 5000 ms; invalid values use 500 ms;
- strict caps: at most **64** entries and **256 MiB** of accounted backing bytes, evicting the
  least recently used first;
- an entry with an external IOSurface reference is pinned and resets its grace stamp; an
  unreferenced entry's stamp is not refreshed, so the window is bounded from first observation;
- a cache hit in `nvmtlNewSurfaceTexture` touches the root through `nvmtl_surface_keep_touch()`,
  clearing any countdown another insert started and refreshing LRU recency. Without that touch an
  unrelated miss could age an actively hit WindowServer backing out after 500 ms even though every
  frame reused it;
- epoch changes still call `[keep removeAllObjects]` immediately (a new registration must not
  reuse a pre-grant backing);
- the newly inserted entry is never evicted by the grace sweep in the same call (the strict cap
  can still evict the LRU entry, including the fresh insert if it alone exceeds a cap, so the
  memory bound is absolute).

Holding the backing retains the IOSurface, so its ID cannot be reused by the kernel while the
entry is present. The caps bound that retention. The change is in the existing
`@synchronized(device)` path and does not alter the GPU work or the surface contents.

Expected effect: the per-frame UNMAP/MAP/export cycle in the sample should collapse into a cache
hit for the grace window, removing the dominant 604/922-sample chain. This is an offline
expectation; it needs the owner-approved live A/B before an acceptance claim.

### 7.3 Background release: design audited, not enabled

The remaining synchronous work is the actual `-[NVMTLTexture dealloc]` when an eviction is the
last reference. A candidate design is:

1. under `@synchronized(device)`, move evicted textures into an `NSMutableArray` (retaining them),
   remove them from the keep dictionary, and dispatch the array to a dedicated serial
   `DISPATCH_QUEUE_SERIAL` utility queue;
2. outside the device monitor, the block releases the array and lets the final texture dealloc run
   on that queue.

Why it is **not enabled** in this commit:

- `-[NVMTLTexture dealloc]` calls `nvmtl_vk_image_destroy`, `nvmtl_vk_buffer_destroy`,
  `nvmtl_vk_image_view_destroy`, `nvmtl_surf_share_retire_grant`, and the heap/buffer parking
  helpers. These touch process-global Vulkan/backend state; existing deallocs can run on
  application threads, but no device-wide serialization or teardown drain exists for a
  plugin-owned queue.
- On a fatal backend stop (`g_state = -1`) or process teardown, queued blocks would encounter a
  disabled backend or an unloading bundle. A queue flush hook before those transitions would be
  required first.
- Epoch retirement still runs synchronously; moving it too would require the same drain/lifetime
  proof.

The safe Stage 1 scope is therefore the grace/cap policy only, with pure tests. The exact
background-release design above is recorded for a follow-up that adds an explicit drain and
proves dealloc thread safety; no untested async release path is shipped.

### 7.4 Per-frame kernel transitions (audit notes)

- `nvmtl_ws_kernel_waits()` probes selector 22 with surface 0 at most once per second; it is not
  a per-frame probe.
- Each committed WindowServer command buffer marks every unique `(sid, plane)` pending once, and
  releases each unique sid once when the last part lands (early) or at command-buffer end
  (legacy).
- A real surface's ready mark returning status 0 calls selector 23 `nvmtl_surf_share_arm()`, which
  can be an ARM + COMPOSITE pair per surface; the exact-receipt path adds its own validated ARM +
  COMPOSITE only for a provable single-target part.
- Each part is submitted with `pvkQueueSubmit`/`acd_kext_submit`; completion waits on
  `acd_kext_wait_seq` on the worker thread. `commitAndWaitUntilSubmitted` for WindowServer uses
  `waitUntilScheduled` (not `waitUntilCompleted`) when kernel marks are on, so
  `NVMTL_WS_WAIT_INTERNAL=1` is bypassed on NullArc's kernel-mark path.

### 7.5 Ranked next steps

| Rank | Change | Expected effect | Risk / gate |
| --- | --- | --- | --- |
| 1 | Bounded keep grace/caps (this item) | Removes the dominant UNMAP/MAP/export cycle; largest STIME win in the sample | Low; memory bounded, kill switch available |
| 2 | Background release of evicted textures | Removes remaining dealloc-unmap spikes from `ws_main_thread` | Medium; needs drain + dealloc thread-safety proof (design in 7.3) |
| 3 | Early per-part marks + exact receipt ordering (this item) | Lets each part's kernel ready mark land without waiting for the whole command buffer; avoids legacy-arm ticket collisions | Medium; fail-closed gates and tests included |
| 4 | Verify `NVMTL_RP_LIGHT=1` on real compositor workloads | Removes one full pass-entry/exit drain per pass | Medium; residual H7/pre-pass-clear conditions; opt-in only |
| 5 | Reduce/observe surf-share ARM/COMPOSITE per surface | Possible fewer selector-23 round trips | Do not batch blindly; must preserve exact ticket/identity |

## 8. `tools/bench/ws_profile_snapshot.sh`

Read-only profiling/A-B helper:

- `--dry-run`: prints the planned `date`/`sysctl`/`top`/`ps`/`sample` commands and executes
  nothing. The regression shadows every external command with a marker-writing stub and confirms
  zero invocations.
- `--duration <sec>`: positive integer observation window (default 5).
- `--with-sample`: in live mode, additionally runs `sample WindowServer <sec>`; requires root
  (`EUID 0`).
- live mode only reads `debug.phx*`/`debug.nvaccel*` sysctls, `top`, `ps`, and optionally
  `sample`; it never writes NVRAM, loads kexts, changes bundles, or submits GPU work.

`bash -n` and the zero-live-call dry-run are in `tests/test_windowserver_opt.py`.

## 9. Validation performed (offline, CPU only)

All commands were run under `taskpolicy -b nice -n 15` (and `make -j2` where applicable), with
`NVMTL_VCN_VT`/`NVMTL_VCNVT` removed for the full suite:

- `make -j2 test-core test-security` — **passed** (`test-core: OK (35 tests, ASan + UBSan)` plus
  security hardening/NMTrust/simulator suites).
- `make -j2 test` — **passed**; final target ends with `All unit tests passed successfully!`
  (2423 checks, 0 failures in the final build34 suite).
- `tests/test_windowserver_opt.py` — **16 tests OK**: accel matcher (NVAccel/NMXAccel/missing/
  property 0/kill switch), early-release eligibility and receipt order, visible-link memo,
  surface-keep grace/caps incl. cache-hit grace/LRU touch, and profile-script dry-run/syntax.
- Existing affected regressions: `test_nmplugin_ws_mark_once.py`,
  `test_nmplugin_surface_epoch.py`, `test_build34_dcn_render_write.py`, and
  `test_nmplugin_descriptor_mask.py` all pass after the source/digest updates.
- Staged `src/nmplugin/build.sh` bundle build: exit 0, **334 warnings** total (same class/count as
  the pre-change baseline build; no new warnings in the changed ranges), zero compile errors.
  `nm -u` contains only normal dynamic imports (376 system/framework/libc++ symbols); no new
  unresolved project symbols were introduced.

## 10. Staged offline `NVMTLDriver` identity

Built with:

```sh
OUT=$(mktemp -d /tmp/nvmtl-driver-build.XXXXXX) \
  taskpolicy -b nice -n 15 sh src/nmplugin/build.sh /path/to/Vulkan-Headers/include
# The command used the existing local Vulkan-Headers installation and wrote only to the temp
# OUT plus the ignored src/nmplugin/NVMTLDriver.new.
```

| Field | Value |
| --- | --- |
| UUID (x86_64) | `13F89A9B-4408-371F-A32E-20AB8BBB43E8` |
| Unsigned Mach-O SHA-256 | `1f67f2bf0eff64646628bccbfb9da8a6bbc55a5554520debba25aa7f28b7af01` |
| Ad-hoc signed SHA-256 | `ce7be0848fcd89687515d9c450f22e5c6d12e4bca285d67efe6edd780bcf7159` |
| CDHash (20 B) | `e5145c49c2d733e51defdb39d22c6360c96ef466` |
| CodeDirectory | v=20400, adhoc, SHA-256, 406+2 hashes |
| Signature | ad-hoc, `codesign --verify --strict` valid |

The artifact is a local staged build only, not installed or loaded.

## 11. Rollback and no-go conditions

- `NVMTL_NO_WS_EARLY_MARK=1` restores the legacy whole-command-buffer ordering.
- `NVMTL_SURF_KEEP_GRACE_MS=0` restores immediate backing release.
- Do not take the early path or the keep grace into a hardware candidate if the live A/B shows
  any blank pane, torn band, missing Dock icon, stale system-memory read, or a
  publish/arm refusal increase. The code is staged only; the pre-existing live bundle is
  untouched.
- Do not deploy this staged bundle without the normal owner-approved deploy/sign/AuxKC procedure
  and a rollback backup.