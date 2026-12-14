# Item #68 Stage 1 — Global sync audit and 120 Hz baseline

Date: 2026-12-14 (UTC) / 2026-12-14 local (UTC+8)
Branch: `AgnoyZ/item68-nvmtl-sync-profile` (based on `origin/main` `09ec453`)
Scope: read-only source audit, read-only live counter sampling, offline code/tests.
No live bundle, config, EFI or NVRAM was modified, and no `codesign` was run on
any live bundle.

## 1. Live global sync flags

Read-only inspection of `/Library/GPUBundles/nvmtl/nvrm610.conf` on the live
machine showed all three global sync switches enabled:

```
NVMTL_WS_WAIT_INTERNAL=1
NVMTL_SURFACE_COMMIT_WAIT=1
NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1
NVMTL_COMPUTE_WAVE_SIZE=32
NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService
NVMTL_PHX_SURFSHARE=1
NVMTL_PHX_SS_SAMPLE_MS=1000
NVMTL_VCN_VT=1
NVMTL_VCNVT=1
```

`/Library/GPUBundles/nvmtl/app-profiles.conf` did not exist. Every process
that loads NVMTL therefore inherited the same global sync policy.

### 1.1 `NVMTL_SURFACE_COMMIT_WAIT`

- **Resolution / call sites**
  - Read once per process in `src/nmplugin/NVMTLEventSync.m`
    (`nvmtl_surface_commit_wait_on()`), budget read once in
    `nvmtl_surface_commit_wait_ms()` (default 250 ms, valid range 1..2000 ms).
  - `nvmtl_surface_commit_prepare()` creates `_surfaceCommitGroup` in
    `nvmtlSubmitWithEvents` when the command buffer writes at least one
    IOSurface (`nvmtl_cb_writes_surfaces()`).
  - `NVMTLObjects.m -commit` calls `nvmtl_surface_commit_wait(self)` after
    submission. `nvmtlFinishCallbacks` sets `_completionReady = YES` and
    releases the group only after publication/completion handlers are
    dispatched.
- **Process scope**
  - Every app process that commits a command buffer writing an IOSurface.
  - `WindowServer` is excluded unconditionally in
    `nvmtl_surface_commit_wait_on()`.
  - `NVMTL_NO_SURFACE_COMMIT_WAIT` is an unconditional kill switch.
- **Bug / hazard addressed**
  - A cross-process reader (camera stack, VideoToolbox service, capture,
    compositor or another app sharing an IOSurface) may sample the surface
    while the GPU write is still in flight; the bounded CPU wait keeps the
    committing process from returning before publication is confirmed.
  - The deadline is bounded: on expiry the pending work and status are
    retained, no successful publication is forged, and the event is logged.
    It does not by itself fix WindowServer scheduling, UI stutter or FPS.
- **Cost / unnecessary stalls**
  - For an ordinary app that writes an IOSurface, every `-commit` blocks the
    calling CPU thread until GPU work/publication completes (up to the
    budget). This serialises CPU encoding against GPU execution and removes
    the async submission overlap that normal Metal clients expect.
  - The stall applies to *all* apps today because the flag is global, even
    when no other process reads that surface. High-frequency present loops
    (games, browsers, Electron/Orca helpers) pay it on every frame.
  - A timeout is bounded but still costs the full budget on the caller.

### 1.2 `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES`

- **Resolution / call sites**
  - Read once per process in `NVMTLEventSync.m`
    `-nvmtlSealPartWithSignal:value:restart:`.
  - For every part whose `surfaces` contains a non-drawable texture and the
    flag is on, `_scheduleAfterPublish = YES`.
  - `-nvmtlMarkScheduled` returns early while `_scheduleAfterPublish` is set;
    `-nvmtlFinishExecution` clears the flag and calls `-nvmtlMarkScheduled`
    after the GPU work has finished/publication has run. Metal
    `addScheduledHandler:` callbacks are therefore deferred to completion.
- **Process scope**
  - Any process writing a non-drawable IOSurface (the drawable-present
    texture itself does not set the flag unless the candidate schedule-policy
    patch is applied).
  - Not excluded for `WindowServer` at the literal flag read; source comment
    describes it as the cross-process publication ordering for surfaces whose
    writer is only scheduled.
- **Bug / hazard addressed**
  - Another process can observe an IOSurface as soon as the writer is
    scheduled. Without deferral, `addScheduledHandler:` fired about 450 µs
    after submit while GPU completion arrived about 20 ms later, so a reader
    could sample stale pixels (see the historical refresh-stall evidence).
    Deferring the handler moved it to about 19.8 ms, after publication.
- **Cost / unnecessary stalls**
  - Converts a submission-latency callback contract into a
    completion-latency contract for every non-drawable surface write. Apps
    that use scheduled handlers to pace uploads, capture, or multi-buffer
    pipelining lose CPU/GPU overlap even when no external process reads the
    surface.
  - Under the global live config, ordinary apps writing offscreen surfaces
    pay completion-coupled scheduling on every frame. This is the heaviest
    global policy cost for normal GPU clients.

### 1.3 `NVMTL_WS_WAIT_INTERNAL`

- **Resolution / call sites**
  - Read once per process in `NVMTLObjects.m`
    `-commitAndWaitUntilSubmitted`.
  - Effective only when `ws` is true (`getprogname() == "WindowServer"`),
    `!nvmtl_ws_kernel_waits()` (kernel-side surface wait not active), and
    either the flag is on or the command buffer writes IOSurfaces.
  - With the flag on, WindowServer waits with `waitUntilCompleted` for
    internal command buffers as well as IOSurface writers; otherwise it uses
    `waitUntilScheduled`.
- **Process scope**
  - WindowServer only. Ordinary applications are unaffected by this flag
    (the `ws &&` guard is false for them).
- **Bug / hazard addressed**
  - CoreAnimation internal offscreen passes draw into the plugin's own
    textures that later work on the same in-order queue reads. The source
    history notes that enabling the internal wait restored the conservative
    ordering after cursor/offscreen refresh issues (2026-10-21 comment).
- **Cost / unnecessary stalls**
  - Waiting internal passes serialises CPU and GPU inside WindowServer.
    The source history measured about 1.8 ms per frame while a Phone window
    was dragged when every internal pass waited. With kernel-side
    `nvmtl_ws_kernel_waits()` active, this flag is already bypassed.

### 1.4 Interactions and scope summary

| Flag | Effective process scope | Global live value | Main value | Main cost |
|---|---|---|---|---|
| `NVMTL_SURFACE_COMMIT_WAIT` | all IOSurface-writing apps except WindowServer | `1` | prevents cross-process stale reads; bounded timeout | synchronous CPU wait per commit for every app |
| `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES` | apps writing non-drawable IOSurfaces (and drawable when candidate fallback applies) | `1` | delays scheduled handlers until publish/complete; prevents stale scheduled-reader observation | completion-coupled scheduled callbacks for all apps |
| `NVMTL_WS_WAIT_INTERNAL` | WindowServer only (when no kernel wait) | `1` | keeps internal offscreen passes ordered via completion | serialises WindowServer CPU/GPU; ~1.8 ms/frame observed historically |
| `NVMTL_WS_WAIT_COMPLETION` (legacy related) | WindowServer decision for `nvmtl_ws_kernel_waits()` | unset | disables kernel-wait shortcut | not part of this change |

Conclusion: the global `nvrm610.conf` applies app-visible stalls to *all*
processes to protect the small set of camera/video-call/compositor/IOSurface
publishers. The per-app runtime options added in Part B let the live config
keep strict publication ordering only for the video/camera/compositor
processes while ordinary apps inherit the normal Metal async/scheduled
behavior.

## 2. Read-only 120 Hz baseline sample

Method: a small Python `ctypes` sampler read `sysctlbyname` counters every
250 ms for 25.156 s on 2026-12-14 12:30:09 UTC (20:30:09 UTC+8), with zero
sysctl writes, zero input injection and no GPU/kext loading by the sampler.
Raw JSON was kept outside the repository (`/tmp/item68-baseline-sample.json`).
WindowServer PID observed: 204.

Live config keys above were read with `cat` only.

### 2.1 Aggregate counters

| Counter | Start | End | Delta / rate |
|---|---:|---:|---:|
| `debug.phxfb_zc_flips` | 184561 | 185992 | +1431 (≈56.9/s) |
| `debug.phxfb_zc_pending_waits` | 2386 | 2386 | +0 |
| `debug.phxfb_zc_async_wait_us_max` | 0 | 0 | 0 |
| `debug.phxfb_vbl_n` | 644876 | 647904 | +3028 (≈120.37 Hz) |
| `debug.phxfb_vbl_late_us_sum` | 92318804 | 92704376 | +385572 (≈127 µs/tick avg) |
| `debug.phx_wait_timeouts` | 8 | 8 | +0 |
| `debug.phx_gpu_util` | 40 | 39 | range 37..41 |
| `debug.phx_pm_gfxclk` | 800 | 800 | 800 MHz constant |
| `debug.phxfb_zc_presented` | 184561 | 185991 | +1430 |
| `debug.phxfb_zc_fallbacks` | 0 | 0 | +0 |
| `debug.nvaccel_iop_ok` | 97 | 97 | +0 |
| `debug.nvaccel_iop_flips` | 184562 | 185992 | +1430 |
| `debug.nvaccel_iop_vsync_late` | 0 | 0 | +0 |
| `debug.nvaccel_surface_gpu_waits` | 128 | 132 | +4 |
| `debug.nvaccel_iop_copies` | absent | absent | n/a |

Five-sample (1.25 s) sub-windows showed stable behavior: flips 69..75 per
window, VBL 151..154 per window, `pending_waits` 0 per window,
`vbl_late_us_sum` 16053..26179 µs per window, `nvaccel_iop_ok` 0 per window.

Top CPU consumers at start included `/usr/bin/find` 86.4%, Orca Helper 69.9%,
WindowServer 54.8%, Orca Helper (Renderer) 16.6%, Orca 12.9%, magpie 7.8%.
At end: UVFSService 63.1%, Orca Helper 61.4%, WindowServer 50.3%, Renderer
11.6%, fskitd 11.6%, find 7.5%, magpie 3.3%. This was a light desktop
polling workload, not a video call or camera capture.

### 2.2 Interpretation and limits

- The compositor VBL cadence was steady at ~120.37 Hz during the sample and
  zero-switch flips ran at ~56.9/s with no pending-wait growth, no async wait
  max, no fallbacks and no wait-timeout growth; GPU utilization stayed around
  40% at a constant 800 MHz GFX clock.
- `nvaccel_surface_gpu_waits` moved by only +4 over 25 s, and no camera or
  video-call process was active. This baseline therefore establishes a quiet
  desktop reference, not the behavior under the cross-process workloads the
  sync flags protect.
- Stage 2 A/B tests must exercise an IOSurface-writing app plus a
  cross-process reader/camera/video-call workload and compare the same
  counters, plus the per-process wait cost; offline tests alone cannot claim
  hardware acceptance.
