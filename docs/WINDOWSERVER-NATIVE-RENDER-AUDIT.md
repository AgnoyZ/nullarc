# WindowServer Metal Compositing Hotspot Audit & Native Render G0 Feasibility

Status: **read-only audit and offline analysis only**. No live file was written, no driver or kext was
built or installed, no GPU workload was submitted, and `WindowServer` was not signalled, restarted,
injected or otherwise modified. The only host probe was a throttled (`nice -n 15`) 5-second `sample`
of the running `WindowServer` process; the temporary sample file was deleted after parsing. The
document contains no host identifiers, private paths or Apple-private symbols.

Base: `origin/main` `27e1a144f8f791bd7fdd434cc276e4eb8d005d2d`. All percentages below are relative to
the active user-space stacks captured in that one 5-second sample unless stated otherwise; they are
sample shares, not hardware PMU cycles.

---

## 0. Executive summary

| Question | Answer |
| --- | --- |
| Is a Native Render G0 worth pursuing? | **Yes, as a bounded, standalone, zero-WindowServer-touch experiment.** It is the cheapest way to prove the shared Native Compute P2 primitives (GFX11 `T#`/`S#` descriptors, `IOSurface` VMID B zero-copy texture BOs, GFX-queue PM4) and to measure real native encode/submit CPU cost against RADV. |
| Is a WindowServer G1 fast path a guaranteed win? | **No — conditional only.** The absolute ceiling if 100% of `NVMTLDriver`-attributable work in `WindowServer` cost zero is **23.9% of sampled active CPU** (33.4% of the main thread's active CPU; 8.8% of main-thread wall time, about **1.5 ms per 60 Hz frame**). A realistic simple-2D G1 that still pays native encode/submit cost is likely **~5–12% of WindowServer active CPU**, or roughly **0.4–0.9 ms per frame** on the main thread. |
| Where is the measured CPU today? | Outside the driver: **65.6%** SkyLight + CoreAnimation, plus **6.7%** WindowServer-direct IOKit/kernel and **3.8%** runtime/other. Inside the driver: **23.9%** on all threads (`262/1095`). On the main thread it is **33.4%** (`217/650`). |
| What dominates the driver share? | Texture wrapping/import **68** samples (31.3% of main-thread driver samples), render state/create/bind **64** (29.5%), draw **53** (24.4%), texture dealloc/destruct **12**, commit/scheduled **9**, sampler state **7**, command buffer **4**; plus **42** background submission-pump samples. |
| What from Wave 3 / Item #83 changed? | The earlier 5s sample put **604/922 (65.5%)** of the compositor path in `newTextureWithDescriptor:iosurface:plane:` (unmap/map/export thrash). The current sample puts **68/264 (25.8%)** of the compositor path there; the bounded surface-keep grace/caps are visibly effective. |
| Kernel prerequisite already present? | **Yes.** `PhxBringup` build 36 already adopts and submits the GFX ring (queue 1) alongside the MEC compute ring (queue 0); selector 7 accepts `PHX_AMDGPU_HW_IP_GFX`, and the live `phx-startup=31` includes both queue bits. No kernel change is needed for G0. What is missing is userspace: a graphics PM4 encoder, `T#`/`S#` builders, a GFX-aware native runtime, and `IOSurface` VMID B texture BOs. |

**Recommendation:** approve **G0 only** (standalone off-screen Metal-style render E2E on the `GFX` queue,
pixel-exact against RADV, no WindowServer touch, opt-in harness). Treat **G1** (in-driver simple-2D
RenderPass fast path with kill-switch) as a separate go/no-go reviewed against G0's measured
native-vs-RADV CPU cost and pixel-exact evidence. Before G1, also consider lower-risk work that attacks
the same 217 main-driver samples: the driver-side Objective-C/CoreFoundation/allocation wrapper
overhead is **~38%** of main-driver samples, larger than RADV recording itself (**32%**), and surface
wrapping still accounts for **31%**.

---

## 1. Live read-only baseline

Probe timestamp: 2026-12-18. Host is the live Radeon 780M (`gfx1103`) stack with `PhxBringup`
`phx-build=36`, `phx-stage=V2`, `phx-boot-state=2`, `phx-startup=31`.

### 1.1 WindowServer state

- `WindowServer` PID: **204** (unchanged before and after the sample).
- Snapshot `ps` CPU: 61.5% at the start; 49.8% after the sample. This is a live desktop, so CPU is
  dynamic; the sample's own active-thread share is reported in §2.
- Five-counter zero-copy tuple (read-only `sysctl`): `1/1/1/1/1`
  (`debug.phx_surfshare=1`, `debug.nvaccel_iop=1`, `debug.nvaccel_iop_flip=1`,
  `debug.phxfb_zerocopy=1`, `debug.phxfb_zc_async=1`).
- Hardware cursor: `debug.phxfb_hwcursor=1`, `debug.phxfb_hwcur_errors=0`.
- Fault / refusal counters: `debug.phxfb_zc_faults=0`, `debug.phx_uma_vram_faults=0`,
  `debug.phx_hang_kills=0`, `debug.phx_soft_resets=0`, `debug.nvaccel_iop_fail=0`,
  `debug.phxfb_zc_fallbacks=0`, `debug.phxfb_zc_present_refused=0`.
- Liveness counters: `debug.phxfb_zc_flips=61398`, `debug.nvaccel_iop_ok=527945`,
  `debug.nvaccel_iop_flip=1`, `debug.nvaccel_surface_gpu_marks=2896256`,
  `debug.nvaccel_surface_gpu=1`, `debug.nvaccel_surface_gpu_on=1`,
  `debug.phxfb_zc_tlb_flushes=3`.
- Prior live acceptance (`docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`) recorded the five-counter tuple as
  `0/1/0/0/0` (zero-copy/surfshare off). The live config now has `NVMTL_PHX_SURFSHARE=1` and the
  counters above are clean at `1/1/1/1/1`.

### 1.2 Live config relevant to the compositor (read only)

- `app-profiles.conf` defines `strict_sync`, `compositor` and `relaxed` runtime-only profiles, with
  `app WindowServer compositor` before `app * relaxed`:
  `compositor surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1`.
  `surface_commit_wait` is still refused for `WindowServer` by driver policy; `ws_wait_internal` only
  matters when kernel surface marks are unavailable.
- `nvrm610.conf` sets `NVMTL_WS_WAIT_INTERNAL=1`, `NVMTL_SURFACE_COMMIT_WAIT=1`,
  `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1`, `NVMTL_COMPUTE_WAVE_SIZE=32`,
  `NVMTL_ALLOW_NN` (scoped exact names), `NVMTL_PHX_SURFSHARE=1`, `NVMTL_PHX_SS_SAMPLE_MS=1000`, and
  the VCN flags. The Wave32 interlock is intact.

---

## 2. Live 5-second `WindowServer` sample

### 2.1 Method and accounting

- Command: `nice -n 15 sample 204 5 -f <temporary file>` via the root helper; parsed, then the file was
  removed. No process signal or injection was sent.
- The sample captured 18 threads and 2473 per-thread samples. We parsed the call graph into a tree,
  computed leaf samples (`count - sum(children)`), and excluded leaves sitting in idle kernel waits
  (`__psynch_cvwait`, `mach_msg2_trap` as a leaf, workqueue/kevent/ulock sleeps). "Active" means the
  sampled thread was executing user or syscall work, not sleeping.
- Active leaf totals:

| Thread group | Active leaves | Active / thread samples | Share of all active |
| --- | ---: | ---: | ---: |
| Main thread | 650 | 26.3% | 59.4% |
| CoreAnimation render-server thread | 210 | 8.5% | 19.2% |
| Background / root-queue / pump threads (16) | 235 | 1–3% each | 21.5% |
| **Total** | **1095** | **44.3% of one core** | **100%** |

- Caveat: this is one 5s snapshot under whatever live desktop activity occurred. It is not a
  benchmark arm; use the same procedure and workload for A/B comparisons.

### 2.2 Top-level CPU ownership buckets (all active leaves, `1095`)

A stack is attributed to the highest owning subsystem on it. Thus all `libvulkan_radeon`, IOKit and
Objective-C leaves reached *through* `NVMTLDriver` count inside the driver bucket, while WindowServer's
own IPC/IOSurface/syscall work is listed separately.

| Bucket | Samples | Share | Notes |
| --- | ---: | ---: | --- |
| SkyLight | 379 | **34.6%** | display update / compositor scheduling, layer preparation, event/serve loop |
| CoreAnimation (QuartzCore) | 339 | **31.0%** | Metal context draw/update-surface, render-server thread, layer graphs |
| **NVMTLDriver-attributable** | **262** | **23.9%** | main thread 217 + background pump/dealloc 45; includes RADV/IOKit leaves under driver calls |
| WindowServer-direct IOKit/kernel | 73 | **6.7%** | IPC/surface calls not under the driver |
| Metal framework + runtime/alloc/CF etc. | 42 | **3.8%** | Metal framework itself 3 (0.3%); rest Objective-C/CoreFoundation/malloc/libdispatch |
| **Total** | **1095** | **100.0%** | |

### 2.3 Main-thread path share (`650` active leaves)

| Path segment | Samples | Share of main active | Wall-time share (of 2473) | 60 Hz frame equivalent |
| --- | ---: | ---: | ---: | ---: |
| Display update path (SkyLight display-update subtree) | 426 | 65.5% | 17.2% | ~2.87 ms |
| — compositor layer-composite path | 264 | 40.6% | 10.7% | ~1.78 ms |
| — display-update preparation/other | 162 | 24.9% | 6.5% | ~1.09 ms |
| WindowServer event/service loop | 224 | 34.5% | 9.1% | ~1.51 ms |
| **NVMTLDriver within main thread** | **217** | **33.4%** | **8.8%** | **~1.46 ms** |
| — inside compositor composite path | 179 | 27.5% of main active | 7.2% | ~1.21 ms |
| — inside display-update other | 36 | 5.5% | 1.5% | ~0.24 ms |
| — inside event/service loop | 2 | 0.3% | 0.1% | ~0.01 ms |

The "60 Hz frame equivalent" column multiplies the thread's wall sample share by 16.67 ms. It is a
critical-path estimate, not a measured frame time; the live desktop may composite below 60 Hz.

### 2.4 NVMTLDriver main-thread entries (`217` samples)

| Driver entry / group | Samples | Share of driver main | Share of main active | Share of all active | Leaf composition notes |
| --- | ---: | ---: | ---: | ---: | --- |
| `newTextureWithDescriptor:iosurface:plane:` | 68 | 31.3% | 10.5% | 6.2% | 67 in `nvmtlNewSurfaceTexture`; includes 14 `nvmtl_surf_share_import_host`, 13 `radv_bo_from_ptr`/`radv_alloc_memory`, 11 `amdgpu_vamgr_find_va`, 11 IOKit trap leaves; 21 `nvmtl_surface_keep` inclusive; 4 `nvmtl_surf_share_bind_surface` |
| Render state / pipeline / bind / encoder | 64 | 29.5% | 9.8% | 5.8% | `renderCommandEncoderWithDescriptor:` 12, `setRenderPipelineState:` 22, `setFragmentTexture:atIndex:` 18, `endEncoding` 4, `setFragmentBuffer:` 3, `setVertexBufferOffset:` 2, `setScissorRect:` 1, `setFragmentSamplerState:` 1, `nvmtlBindBytes:` 1 |
| Draw | 53 | 24.4% | 8.2% | 4.8% | `drawIndexedPrimitives:...` 46, `drawPrimitives:...` 7; RADV `radv_CmdDrawIndexed` 8, `radv_UpdateDescriptorSets` 4, `radv_emit_all_graphics_states` 5, `nvmtl_vk_cmd_bind_set` 19 |
| Dealloc / destruct | 12 | 5.5% | 1.8% | 1.1% | `NVMTLTexture dealloc` 8 (7 IOKit leaves), encoder `.cxx_destruct` 2, `NVMTLCommandBuffer dealloc` 2 |
| Commit / scheduled | 9 | 4.1% | 1.4% | 0.8% | `commitAndWaitUntilSubmitted` 8, `addScheduledHandler:` 1; 1 sample reached `nvmtlTryNativeCommit` and returned early (WindowServer excluded) |
| Sampler state | 7 | 3.2% | 1.1% | 0.6% | `newSamplerStateWithDescriptor:`; Objective-C/CF lookups |
| Command buffer / queue | 4 | 1.8% | 0.6% | 0.4% | `commandBuffer` 4 |
| **Main-thread driver total** | **217** | **100.0%** | **33.4%** | **19.8%** | |

Background driver leaves (`45` total):

- `__nvmtl_pump_buffers_block_invoke_2`: **42** samples (3.8% of all active, 1.7% of one core wall).
  Spread across the worker/root-queue threads; leaves include submission setup, arrays/sets
  bookkeeping, `radv_queue_submit`/`radv_amdgpu_winsys_cs_submit`, `acd_*` sync attach, allocator/free,
  `clock_gettime`, condition lock/unlock and `nvmtl_prepare_submission_copies`.
- `NVMTLTexture dealloc` on root queues: 2 samples; scheduled/completed handler block: 1 sample.
- Total driver-attributable all threads: `217 + 45 = 262` (**23.9%**).

### 2.5 Driver leaf composition (main-thread driver `217`)

| Leaf owner | Samples | Share of main driver | Share of all active |
| --- | ---: | ---: | ---: |
| `libvulkan_radeon.dylib` (RADV command recording, descriptor updates, BO/VA ops) | 70 | 32.3% | 6.4% |
| IOKit / `libsystem_kernel` syscall leaves | 27 | 12.4% | 2.5% |
| `IOSurface` leaves | 2 | 0.9% | 0.2% |
| `NVMTLDriver` own leaf frames | 36 | 16.6% | 3.3% |
| Objective-C / CoreFoundation / malloc / platform / C++ runtime / dyld etc. | 82 | 37.8% | 7.5% |

Top named functions inside the main driver stack:

- **Texture wrapper/import**: `nvmtlNewSurfaceTexture` 67, `nvmtl_surface_keep` 21,
  `nvmtl_surf_share_import_host` 14, `nvmtl_vk_buffer_import_host` 14, `radv_alloc_memory` 13,
  `radv_bo_from_ptr` 13, `radv_amdgpu_winsys_bo_from_ptr` 13, `radv_bo_from_ptr` ->
  `ac_drm_bo_va_op_raw` -> `acd_ioctl` -> `acd_kext_gem_va` -> `IOConnectCallMethod`,
  `amdgpu_va_range_alloc2`/`amdgpu_vamgr_find_va` 11, `nvmtl_surf_share_bind_surface` 4.
- **Render encode / draw**: `nvmtl_vk_cmd_*` wrappers 31 inclusive, `radv_CmdBindPipeline` 8,
  `radv_CmdDrawIndexed` 8, `radv_emit_all_graphics_states` 5, `radv_CmdBindDescriptorSets` 5
  (bind/pipeline subset), `radv_UpdateDescriptorSets` 4, `radv_amdgpu_cs_add_buffer` 3,
  `nvmtl_address_snapshot` 6, `nvmtl_enc78_on` 2, `nvmtl_vk_cmd_bind_set` 19 (within the
  bind/pipeline/draw subsets).
- **Submit path on main**: `nvmtl_vk_submit_begin_at` 1, `vk_queue_submit` 1, plus
  `commitAndWaitUntilSubmitted` 8; the substantial submit/retire work is on the background pump
  (`42` samples) rather than the main thread.
- **RADV is absent as a standalone owner**: every `libvulkan_radeon` sample on the main thread is reached
  through `NVMTLDriver` (`0` samples of RADV not under the driver).

### 2.6 CoreAnimation render-server thread (`210` active leaves)

- Mostly CoreAnimation bookkeeping, allocation, hashing, context lookup/commit, plus IOKit/kernel
  leaves for mach-port and IOKit calls (23 `iokit_user_client_trap` + 20 mach port-deallocate leaves
  among the top leaves). No `NVMTLDriver` frames were attributed to this thread in this snapshot.
- This thread is **19.2% of all active** (8.5% of its own samples) and is not addressable by a native render path in the driver.

### 2.7 Comparison with the earlier Item #83 ("Wave 3") sample

The repository has no separate "Wave 3" document; the Wave 3-era WindowServer profiling/optimization
record is `docs/WINDOWSERVER-OPT-AUDIT.md` (Item #83 Stage 1). Its 5s live sample reported:

- compositor path: **922** samples; `newTextureWithDescriptor:iosurface:plane:` inside it: **604
  (65.5%)**, dominated by synchronous GPUVM unmap (from `nvmtl_surface_keep` evicting a backing) then
  re-map/export of the same surface every frame.

In the current sample:

- compositor path: **264** active samples; `newTextureWithDescriptor:iosurface:plane:` **68 (25.8% of
  that path; 10.5% of main active)**. The unmap/evict/re-map storm is gone; the remaining texture cost is
  import/alias/VA bookkeeping (host import, `radv_bo_from_ptr`/vamgr, IOKit traps) and wrapper overhead.
  Different sample denominators prevent raw-count comparison; use the normalized share and the
  driver-total share.

---

## 3. Codebase audit

### 3.1 How NVMTLDriver handles WindowServer render passes and draws

- Render encodes enter through `NVMTLObjects.m`: `-[NVMTLRenderCommandEncoder nvmtlBuildPass:]`
  builds an `nvk_pass` (color attachments, load/store, clear colors, depth/stencil, sample pattern,
  resolve textures, layers; framebuffer-fetch state), and `setRenderPipelineState:` / begin-pass calls
  `nvmtl_vk_cmd_begin_pass()`.
- `nvmtl_vk.c` `nvmtl_make_render_pass()` builds a single-subpass Vulkan render pass with full
  ALL_COMMANDS/MEMORY_WRITE → ALL_COMMANDS/MEMORY_READ|WRITE entry and exit dependencies (plus an
  optional framebuffer-fetch dependency). `NVMTL_RP_LIGHT=1` (WindowServer-only, opt-in, cached from
  the environment) drops only the exit dependency; the next pass entry / blit barrier / end-of-CB host
  barrier covers it. It remains opt-in with two documented residual edges (concurrent H7 compute after a
  pass; pre-pass clears of an image written by the immediately preceding pass).
- Framebuffer fetch is off by default in WindowServer (`NVMTL_FBFETCH_WS=1` opts in); the default
  avoids the input-attachment feedback-loop path, which also matters for any future native fast path.
- Draws go through `nvmtl_vk_cmd_draw()` / `nvmtl_vk_cmd_draw_indexed()`, which bind the Vulkan
  pipeline/descriptor state, bind the index buffer and issue `vkCmdDraw*`; `setRenderPipelineState:`
  binds the pipeline and descriptor set (with optional sampler specialization variants in
  `nvmtlSamplerPipeline`).
- `NVMTL_RP_LIGHT`, `NVMTL_FBFETCH_WS` and the per-process profile logic are all read once per
  process; no per-command-buffer config parsing is on the hot path.

### 3.2 IOSurface-backed texture handling (the 31% texture entry)

In `NVMTLDevice.m`:

- `newTextureWithDescriptor:iosurface:plane:` resolves the device cache under a short `@synchronized(device)`
  critical section and builds aliases/imports outside it. The device has a weak cache (strong-to-weak map)
  keyed by surface ID / plane / width / height / pixel format / resource options / framebuffer-only flag;
  entries are swept when the cache exceeds 256.
- On a cache hit with a non-VRAM (`_vramOn == NO`) or (with root sharing on) a VRAM root, a descriptor-variant
  alias is created on the root's image (cached handles, lazy view resync) and the root is touched in the keep LRU.
  A canonical root map keyed by `(IOSurfaceID, plane)` shares one Host Bo import + one selector-23 export across
  compatible `fbo` / `ropt` / sRGB-twin variants; incompatible dimensions, pitch, surface pixel format, element
  size, or ShaderWrite on a non-storage root falls back to a dedicated root. `NVMTL_WS_SHARE_ROOT_BACKING=0`
  (or `NVMTL_WS_HOTPATH_OPT=0`) disables root sharing. On a miss, `nvmtl_surface_image_create()` tries, in order:
  1. **Host-backed path** (`_hostOn`): if the IOSurface base is aligned, its pitch/height/alloc guards
     pass (`row % 32 == 0`, 256-byte-ish host import alignment, span computed by
     `phx_surface_export_span`), `nvmtl_surf_share_bind_surface()` exports/binds the surface via
     selector 23 and `nvmtl_surf_share_import_host()` imports the surface pages into RADV's host
     buffer import (`nvmtl_vk_buffer_import_host` → RADV `radv_bo_from_ptr` + GPUVM map). The texture
     is then a linear image aliasing those pages. The GPU writes the IOSurface's pages directly; no
     copy-in/out.
  2. **Shared VRAM path** (`_vramOn`) if surface sharing is on and the family VRAM import succeeds:
     `nvmtl_vk_surface_vram()` + buffer alias; tagged with an IOSurface VM tag/generation.
  3. **Private-copy fallback**: a private image, optionally with a GPU copy buffer over imported pages,
     or CPU copy in/out (`_hostCopy`).
- `nvmtl_surface_keep()` retains a surface backing across transient IOSurface reference gaps with a
  bounded grace window (`NVMTL_SURF_KEEP_GRACE_MS`, default 500 ms, `0` = kill switch; caps: 128 entries /
  512 MiB for WindowServer, 64 / 256 MiB for other processes, LRU eviction, cache-hit touch). Its byte budget
  sums every root entry's `_surfKeepBytes`, including `_retiredBackings` retained by in-place upgrades. Epoch
  changes still clear the keep cache, the descriptor-variant cache and the shared-root map, and re-register/
  upgrade long-lived WindowServer wrappers in place (`_retiredBackings` keeps old handles alive until root
  teardown; view/alias retirements are released with the view).
- Early per-part mark eligibility (`NVMTLEventSync.m`) is fail-closed: only host-backed textures or
  shared-VRAM textures whose commit dirty mark succeeded are early-safe; private-copy textures keep
  legacy whole-command-buffer ordering. This is what `docs/WINDOWSERVER-OPT-AUDIT.md` §4 documents.

### 3.3 Commit / present / WindowServer surface marks and the compositor profile

- `NVMTLCommandBuffer` commit path (`NVMTLEventSync.m`):
  - `nvmtlSubmitWithEvents` first calls `nvmtlTryNativeCommit` (compute-only, see §3.4), then seals
    parts, calls `nvmtl_surface_commit_prepare`, calls `nvmtl_ws_mark_pending`, and enqueues the
    command buffer to `nvmtl_pump_buffers` (worker queue or inline sync path).
  - `nvmtl_ws_kernel_waits()` probes selector 22 with surface 0 at most once per second; if accepted,
    `nvmtl_ws_mark_pending()` marks each unique `(surfaceID, plane)` pending in the kernel
    (`debug.nvaccel_surface_gpu` path), marks shared VRAM newest where eligible, and releases per
    part when the last part writing the surface lands (early ordering, gated by
    `NVMTL_NO_WS_EARLY_MARK=1` opt-out), or at command-buffer end (legacy). Exact submit receipts are
    published before per-part release; legacy surfshare ARM fallback is ordered after exact receipt.
  - Selector 23 (surfshare) is borrowed from the RADV winsys connection: EXPORT is once per
    surface/plane; ARM names the RADV ticket returned by the submitting connection; READY/COMPOSITE
    transitions the version. `nvmtl_vk_surface_gpu_mark()` also calls `nvmtl_surf_share_arm()` when
    the kernel takes a real ready mark.
- `commitAndWaitUntilSubmitted` (`NVMTLObjects.m`):
  - `[self commit]`, then for WindowServer:
    - if kernel waits are on, `waitUntilScheduled` (the display swap waits in the kernel for the mark);
      internal pass waits are skipped unless the user forces `NVMTL_WS_WAIT_COMPLETION`; this is why
      the live `ws_wait_internal=1` profile setting is bypassed on the kernel-mark path;
    - otherwise `waitUntilCompleted` if `ws_wait_internal` is set or the command buffer writes
      surfaces.
  - Non-WindowServer processes keep normal wait semantics.
- Live `app-profiles.conf` gives WindowServer the `compositor` profile; because `surface_commit_wait` is
  excluded for WindowServer by policy, the only live-relevant runtime toggle there is
  `schedule_after_surface_writes=1` (plus `ws_wait_internal=1` when kernel marks are off).
- `debug.nvaccel_surface_gpu_marks=2896256` and `debug.phxfb_zc_flips=61398` confirm the mark/flip
  path is hot and healthy on the live host.

### 3.4 Existing native compute path and why it does not cover WindowServer

- `NVMTLObjects.m` `NVMTLCommandBuffer (NativeStage2D)`:
  - `nvmtlTryNativeCommit()` only runs if `nvmtl_vk_native_optin_process()` is true and a native
    compute record exists. It calls `nvmtl_vk_native_commit()`, relinquishes the RADV parts on
    success, marks scheduled, and drives completion via `nvmtlFinishNative:`.
  - Any render, blit, or acceleration-structure encoder (and parallel render encoder) latches
    `_nativeIneligible`; textures/samplers/indirect/other non-buffer bindings latch ineligibility too
    (see `docs/NATIVE-COMPUTE-BACKEND.md` §9.5 and `nvmtl_native_driver.h`).
  - `nvmtl_compute_backend_excluded_process()` excludes `WindowServer`, `loginwindow`, `CoreDisplay`,
    `Dock`, `WindowManager` unconditionally, before reading `NVMTL_COMPUTE_BACKEND`. So no env value
    can move WindowServer off RADV, and no render path exists in the native backend.
- `nvmtl_pm4_compute.h/.c` implements GFX11 **MEC compute** PM4 only: the hardware-proven 36-dword
  compute preamble, compute PGM/RSRC/user-data registers, `DISPATCH_DIRECT`, MEC
  `DISPATCH_INDIRECT` (P1 fix), `CS_PARTIAL_FLUSH`/`ACQUIRE_MEM`, V# storage-buffer descriptors,
  and the CP packet-walk validator. It explicitly rejects non-MEC forms (`SET_BASE` on MEC) and has no
  graphics state packets, no `T#`/`S#` descriptor builders, and no render-target registers.
- `nvmtl_native_async.c` submits only `NVMTL_PM4_IP_COMPUTE` at its two submit call sites;
  `nvmtl_pm4_phxn_c.c` passes the chosen IP type straight into `phxn_cs_ib.ip_type`, so the transport
  layer already has the `IP_GFX` enum value but the runtime does not expose or use it.
- `docs/NATIVE-COMPUTE-ZEROCOPY.md` (P0) adds persistent VMID B zero-copy *buffer* BOs with a
  three-state coherence machine (`BOTH_CLEAN`/`NATIVE`/`RADV`), drain-before-RADV and copy-back rules,
  and safe deferred release. It is buffer-only; there is no texture BO, image descriptor, or native
  texture ownership state machine.

### 3.5 What `PhxBringup` already supports on `PHX_AMDGPU_HW_IP_GFX`

**Short answer: the GFX ring is already adopted, scheduled, fenced and selectable through the same
userspace ABI as the compute queue; no kernel change is needed for G0.**

- **ABI**: `src/phxbringup/PhxNativeABI.h` defines `PHX_AMDGPU_HW_IP_GFX = 0` and
  `PHX_AMDGPU_HW_IP_COMPUTE = 1`, `phxn_cs_ib { flags, va_start, ib_bytes, ip_type, ip_instance,
  ring }`, and selector 7 `PHXN_SEL_SUBMIT` with `phxn_cs_in`/`phxn_cs_ib`.
- **Client**: `PhxNativeClient.cpp::doSubmit()` accepts `ip_type` either `GFX` or `COMPUTE`
  (`ip_instance == 0`, `ring == 0`), checks the IB is covered by the connection's mapped VA ranges,
  picks `gfx = (ib[0].ip_type == PHX_AMDGPU_HW_IP_GFX)`, calls
  `owner_->sched().submit(vmid_, gfx, va, dw, h.num_ibs, &t, proc_selfpid())`, records the ticket bound
  to shared backings, and returns the sequence number. Also present: selector 21 `BOIMPORTHOST`
  (`doBoImportHost` → `BoTable::importHost`), selector 22 `SURF_GPU_MARK`, selector 23 `SURF_SHARE`
  (`PhxSurfaceShare.cpp`: EXPORT/IMPORT create a shared `Bo` in the caller's BoTable; ARM requires the
  ticket be from this connection and the writable shared backing be mapped in its VMID).
- **Scheduler**: `src/phxbringup/core/phx_sched.h` has `kQueues = 2` (`0 = compute`, `1 = gfx`).
  `src/phxbringup/core/sched/ring.cpp::adopt(qi, ...)` adopts both rings at boot; `submit.cpp`:
  - for `gfx == false`: emits the 8-dword compute prefix (the `0xc0065800...` packet), then
    `PKT3_INDIRECT_BUFFER` with the `VALID` bit (`kIbValid | vmid << 24`);
  - for `gfx == true`: no compute prefix, `PKT3_INDIRECT_BUFFER` **without** the `VALID` bit (GFX
    variant), same timestamp/fence `RELEASE_MEM` packets, WC drain and doorbell;
  - both queues share the `gpuLock`, ticket/history ring, watchdog and soft-reset paths; the ticket
    (`seq`, `generation`) is queue-agnostic and `retired()` considers the earliest unfinished queue.
- **Boot adoption**: `PhxBringup::bootBringup` (`v2/PhxBringupService.cpp`) runs the one-shot MES/KIQ/
  GART bootstrap and adopts queue 0 and queue 1 from `MesBootstrap::computeQueue()` / `gfxQueue()`.
  From `core/ip/mes11_bootstrap.h/.cpp`: GFX ring offset `0x2570000`, **2048 dwords (8 KiB)**, writeback
  `0x2574000`, doorbell `kBootDbGfx`, fence `kBootGfxFenceOff`, initial write pointer
  `kBootCsbDwords`, after the 960-dword `kBootCsbGfx11` clear-state preamble written into the ring and
  kicked at boot. Compute queue: `0x2540000`, 1024 dwords (4 KiB). `kMesQueueGfx = 0`,
  `kMesMapLegacyKq` maps the GFX queue; `mes11_bootstrap` also sets `cp_rb_doorbell_control` and
  `cp_gfx_hqd_active`.
- **Live proof**: `ioreg` shows `phx-startup = 31` (both compute and GFX queue bits set) and
  `phx-boot-state = 2`; the live `WindowServer` draws through RADV, which submits graphics work via
  selector 7 with `ip_type = GFX` on this same queue (its GFX submissions are the multi-megabyte
  `debug.nvaccel_iop_ok`/flip workload). `PhxBringup`'s GFX queue path is therefore live-exercised
  already, separate from the MEC compute path used by Native Compute.
- **Gaps / notes for G0**:
  - `doSubmit` chooses the queue from `ib[0]` only; it accepts a mixed-`ip_type` IB array without
    rejecting it. G0/G1 callers must submit homogeneous IB arrays (or the check should be tightened
    later); do not mix compute and graphics IBs in one call.
  - The GFX ring is 8 KiB (2048 dwords) versus compute's 4 KiB, shared with RADV/WindowServer graphics
    traffic. Native render submissions use one IB wrapper on the ring and keep the PM4 IB in a BO like
    compute; ring-space/backpressure behavior under concurrent RADV traffic must be measured.
  - `nvmtl_pm4_phxn_c` transport already exposes `nvmtl_pm4_ip_type`; the native async runtime does
    not yet submit `IP_GFX`.
  - The kernel's GFX clear-state preamble was authored for the boot GFX ring and is not a substitute
    for per-pipeline graphics state; the native render encoder must program its own PA/VGT/SQ/CB/DB
    state (or rely on a verified full-state preamble derived from Mesa).

---

## 4. Native Render G0/G1 ROI and scope

### 4.1 Maximum theoretical ceiling

Assumptions: every `NVMTLDriver`-attributable sample (main thread + background) is replaced by a
zero-CPU-cost native path, and nothing else changes. This is an upper bound only.

| Measure | Driver-attributable | Share of relevant total | 60 Hz equivalent |
| --- | ---: | ---: | ---: |
| All threads, active sampled CPU | 262 / 1095 | **23.9%** | ~1.77 ms if single-threaded (~1.77 ms/core per frame) |
| Main thread, active sampled CPU | 217 / 650 | **33.4%** | 8.8% of main wall → **~1.46 ms/frame** |
| Main thread, inside compositor path | 179 / 264 of compositor | 27.5% of main active | 7.2% wall → **~1.21 ms/frame** |
| Background pump/dealloc | 45 / 1095 | 4.1% | ~0.30 ms/frame equivalent |

Even at this impossible ceiling:

- SkyLight + CoreAnimation + WindowServer-direct IOKit/kernel + runtime/other remain **~76%** of
  WindowServer's active sampled CPU. A native driver does not reduce CoreAnimation layer graph/
  preparation, Metal context overhead, SkyLight scheduling/event work, or the render-server thread.
- The earlier surface-keep fix already removed the largest texture-storm component; the surviving
  driver cost is mixed across texture wrapping (31%), encoder/pipeline/bind state (29.5%), draw
  (24.4%), and background submit (17% of all-thread driver samples).
- Driver-internal leaf composition shows only **32%** of the main-driver samples are inside RADV
  itself; **38%** are Objective-C/CoreFoundation/allocation/runtime leaves in the driver's Metal
  wrapper, and **13%** are IOKit/kernel syscalls. A native path that replaces RADV but keeps Metal
  wrapper work will save less than the RADV share alone suggests.

### 4.2 Realistic G1 scenarios (upper bounds before native-side cost)

| Scope | Covered samples | Share of active sample | Main-thread frame ceiling | Plausible net after native encode/submit overhead |
| --- | ---: | ---: | ---: | --- |
| **G1-min**: replace draw + render state/pipeline/bind for eligible simple 2D passes; keep RADV texture wrappers, commit and pump | 117 main (`53 draw + 64 state`) | 18.0% of main active; 10.7% of all active | 4.7% main wall → **~0.79 ms/frame** | ~4–6% of WindowServer active CPU; ~0.3–0.5 ms/frame if 80% of the eligible path actually runs natively |
| **G1-full-simple2D** (needs P2 texture prerequisites): G1-min + native IOSurface texture wrapper (`T#`/`S#`, no RADV import/alias) | 185 main (`117 + 68 texture`) | 28.5% of main active; 16.9% of all active | 7.5% main wall → **~1.25 ms/frame** | ~8–14% of active CPU; ~0.6–1.1 ms/frame, only if most compositor IOSurface wraps and simple draws qualify |
| **G1+submit**: add native commit/receipt and retire for eligible command buffers (9 main + up to 42 pump) | up to ~236–262 all threads | up to 22–24% of active | up to ~1.5 ms/frame main + ~0.3 ms worker | ~10–15% at best; requires surfshare ticket/connection design and mixed-CB fallback discipline |
| **Theoretical max** | 262 all threads | 23.9% | 1.46 ms main + 0.30 ms worker | Unreachable: native still pays encoder, descriptor, syscall and retirement cost |

The realistic numbers are intentionally ranges. The main uncertainty is how many real CoreAnimation
compositor command buffers are simple enough for the fast path: CoreAnimation draws glyphs, masks,
shadows, backdrop filters and arbitrary Metal pipelines through the same encoder API. If only a
minority of passes qualify (e.g., solid fills and simple opaque/alpha blits), coverage falls toward
the low end or below. G0 should instrument a counter of candidate vs total draws in a read-only
manner before G1 is designed.

### 4.3 Latency view

- The compositor path as a whole takes **~1.78 ms per 60 Hz frame** on the main thread; driver work
  inside it is **~1.21 ms/frame**. So the best realistic G1 can shave is on the order of **0.3–1.0 ms
  from the main-thread frame critical path**, and only when the GPU submission path is not the
  bottleneck. Display flips already run on the asynchronous zero-copy path with zero faults; a
  native path is unlikely to fix display latency directly.
- The background pump (`42` samples, 1.7% of one core) is mostly off the main thread; reducing it
  improves overall CPU/power but not main-thread latency.

### 4.4 Verdict

1. **Pursue G0**: low-risk, bounded, reusable with Native Compute P2, and produces the exact missing
   measurements (native graphics encode/flush/submit CPU vs RADV, GFX queue behavior under live
   scheduler, descriptor/BO correctness, pixel-exactness).
2. **Do not start G1 by default**: gate it on G0 showing (a) bit-exact output, (b) native per-draw
   encode+submit CPU materially lower than the RADV path (target at least the 70-sample RADV share
   plus a meaningful part of the 117 encode/draw samples, net of native overhead), and (c) a
   read-only census showing enough eligible simple-2D passes. If G0 shows native per-draw cost is
   comparable to RADV (as the native compute A/B showed for small kernels: near parity on some
   kernels), stop at G0.
3. **Low-risk alternatives with comparable or better ROI**: continue reducing surface wrapping
   (now 31% of main driver samples), Objective-C/CoreFoundation overhead in the Metal wrapper (38% of
   main driver leaves), and background pump cost; A/B `NVMTL_RP_LIGHT=1` per the existing safe
   procedure. These do not require a graphics PM4 encoder or new kernel/display ordering proofs.

---

## 5. Shared prerequisites with Native Compute P2

Native Compute P2 (texture/sampler support for compute; currently textures/samplers force RADV
fallback) and Native Render G0/G1 need the same missing layer. Building G0 as a standalone probe lets
P2 reuse the result instead of duplicating it.

| Prerequisite | Why both need it | Current state | G0/P2 work item |
| --- | --- | --- | --- |
| **GFX11 image (`T#`) and sampler (`S#`) descriptor builders** | Compute P2 needs sampled/storage image descriptors; render needs color target (CB registers or image descriptor) and texture/sampler descriptors. | Only V# (storage buffer) descriptor exists (`nvmtl_pm4_compute.h`); no image/sampler descriptor constants or validation. | Add validated gfx11 `SQ_IMG_RSRC_WORD0..7` (8 dwords) and `SQ_IMG_SMPL_WORD0..3` (4 dwords) encoders for the supported formats (BGRA8/RGBA8/BGR10A2/P010/R8/RG8 per surfshare), 256-byte row-pitch rules, linear/untiled layout, swizzle, cache policy; CP-walk validation refuses unknown/reserved bits; offline descriptor decode tests. |
| **`IOSurface` VMID B zero-copy texture BOs** | Native GFX/MEC work runs in the native client's VMID B; RADV textures live in VMID A. P0 made buffers zero-copy via a persistent VMID B `nvmtl_native_buf`; textures need the equivalent over the shared IOSurface backing. | P0 covers plain `StorageModeShared` `MTLBuffer` only (1..64 MiB, coherence state machine). IOSurface textures are RADV images/host imports in VMID A (`nvmtl_surface_image_create`). PhxBringup offers selector 23 shared BO (per-connection `BoTable`, `SurfaceShare` cookie, ARM requires ticket from same connection) and selector 21 `BOIMPORTHOST` (host VA range into VMID B). | Decide the canonical route: (A) native client's own connection IMPORTS the selector-23 cookie (needs export from a connection the plugin can reach, and a surfshare ticket/ARM story spanning connections), or (B) host-import the IOSurface base span via selector 21 for G0 read/write (cheaper, but does not participate in selector-23 write binding/display versioning). Add an `nvmtl_native_tex` object with VMID B VA/handle/format/pitch/seed, lifetime tied to the native async retirement, and a coherence state machine analogous to `nvmtl_native_buf_coh.h` (native XOR RADV ownership, B↔A visibility if mixed). |
| **Coherence and cache visibility** | Native render writes a display IOSurface; WindowServer's swap/display reads it. RADV fallback may later read/write the same texture. | P0 has buffer A/B copies + drain. Textures need GPU cache flush/invalidate semantics across engines/submissions (`ACQUIRE_MEM`/`RELEASE_MEM` patterns from compute) and native-vs-RADV ownership (no stale pixels/black capture). | Define and test per-IOSurface ownership transitions; G0 must validate readback and a subsequent RADV read; G1 must validate WindowServer capture/swap and the selector-22/23 ordering. |
| **Graphics PM4 encoder & state validation** | Render needs VS/PS program, user SGPR, SPI/VGT/PA_SC/CB/DB state, primitive topology, viewport/scissor, color target format/pitch/base, blend state, draw packets and flush barriers. | `nvmtl_pm4_compute.c` is compute/MEC-only; `nvmtl_pm4_validate_ib` validates compute streams. GFX ring accepts arbitrary PM4 via selector 7 but the plugin has no graphics encoder. | New `nvmtl_pm4_render.*` derived from Mesa/RADV gfx11 sequences (not hand-guessed), with a CP packet-walk validator, max-dword bounds, reserved-bit rejection; G0 emits only a minimal 2D pipeline (one color target, no depth/stencil/MSAA, VS+PS, copy or src-over blend). |
| **VS/PS shader stage delivery** | G0/G1 need a vertex full-screen/quad shader and a fragment textured-blend shader. | Stage 3 AIR→NIR→ACO is compute-only; native compute uses checked-in GFX11 ISA fixtures (`nvmtl_gfx1103_*_spv.h`/ISA headers) and a compute-only RSRC/ABI. | G0: precompiled, checked-in fixed GFX11 VS/PS ISA with verified PGM_RSRC/SPI/PS user-SGPR ABI (no new compiler dependency). G1: either a tiny whitelist of precompiled fixed-function shaders matched against CA pipelines, or extend the AIR/NIR path to graphics stages — a large separate project; keep G1 narrow. |
| **Submission, ticket and surfshare receipt integration** | WindowServer display ordering depends on selector-22 pending/ready marks and selector-23 ARM/COMPOSITE naming the exact submit ticket; `nvmtlTryNativeCommit` currently assumes compute-only and RADV tickets. | RADV submit returns the ticket through `nvmtl_vk_submit_begin_at`; surfshare client is borrowed from the RADV winsys connection; `nvmtl_ws_mark_pending` / `nvmtl_ws_part_landed` / `nvmtl_ws_mark_ready` drive marks; `Arm` checks the ticket belongs to the same connection that exported/imported the shared backing. Native transport has its own connection. | G0: no WindowServer; use standalone fence/seq wait. G1: design a single-connection or dual-connection surfshare/ticket model first (who exports/imports, which connection submits, how ARM names the native ticket), integrate native completion into the command-buffer state machine (`Committed`/`Scheduled`/`Completed`, handlers, shared events), and preserve the exact-receipt-before-early-release invariant. This is the highest-complexity prerequisite and should be prototyped/audited before any live WindowServer trial. |
| **Fail-closed fallback and telemetry** | Mixed command buffers, unsupported formats/states, or native refusals must leave the RADV path intact and visible. | `NativeStage2D` always records a complete RADV fallback and abandons it at native commit; ineligible reasons are counted. | Reuse the record-then-abandon pattern for G0; for G1 measure whether always-record-RADV doubles CPU for eligible CBs and design eligibility pre-checks / early abandonment. Expose counters for native draws, fallback reasons, fault drift. |
| **Safety invariants** | No regression to Wave32, display, or kernel identity. | `kKextBuild=36`; Wave32 interlock enforced in compute; GFX queue already live via RADV. | No kernel change required for G0/G1 (selector 7 GFX path exists). Keep `kKextBuild=36`; keep `NVMTL_COMPUTE_WAVE_SIZE=32` / `RADV_PERFTEST=cswave32`; reject wave64 NN; no live WindowServer touch until G0 acceptance; staged driver only with kill-switch and rollback. |

---

## 6. Phased roadmap

### G0 — standalone off-screen Metal-style Render E2E on the GFX queue (recommended next)

**Goal:** prove one minimal 2D textured draw end-to-end on `PHX_AMDGPU_HW_IP_GFX` from the native
transport, pixel-exact against RADV, with **zero WindowServer touch**.

Scope:

1. **Harness and fixtures (offline/staged):**
   - One source IOSurface (BGRA8, e.g., 64×64/256×256 with non-trivial row pitch) and one destination
     IOSurface (BGRA8), or equivalent VMID B test BO for the first pure-PM4 smoke test, then IOSurface.
   - Fixed GFX11 VS (full-screen quad) and PS (texture sample + copy or src-over blend) ISA checked
     in with their RSRC/SPI/PS user-data metadata; a deterministic source pattern with alpha and
     edge cases.
   - Compute a RADV reference image via the existing plugin/RADV path; read back destination from
     GPU and compare RGBA8/BGRA8 byte-for-byte (allow no tolerance).
2. **Graphics PM4 encoder (`nvmtl_pm4_render.*`):**
   - Minimal full-state preamble for a 1-color-target pass: PGM_LO/HI + RSRC for VS/PS, user SGPR
     data, SPI/PS/VGT/PA_SC/CB state (viewport/scissor, color format/base/pitch, blend control, target
     mask), primitive topology, `DRAW_INDEX_AUTO` or `DRAW_INDEX_2`, `EVENT_WRITE`/`ACQUIRE_MEM`/
     `RELEASE_MEM` ordering as needed.
   - `T#`/`S#` descriptor builders and CP packet-walk validator (every packet header, payload count,
     register offset, descriptor bit range, terminator).
   - Selected from Mesa/RADV gfx11 sequences and the repo's hardware-verified packet conventions; no
     guessed opcodes.
3. **Native GFX submission plumbing:**
   - Allow the native async/probe runtime to select `NVMTL_PM4_IP_GFX` (homogeneous IBs only) on
     selector 7. Reuse existing BO allocation/VMID B mapping and fence/wait; no kernel change.
   - For the IOSurface BO, first try selector 23 import on the native connection if a standalone
     export path is available; otherwise selector 21 host import of the aligned base span for the
     offscreen proof, explicitly documenting that this is G0-only and does not solve G1 display
     versioning.
   - Check `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`,
     `debug.phxfb_zc_faults`, `debug.nvaccel_iop_fail`, WindowServer PID before/after every probe; any
     drift aborts the run.
4. **Measurement:**
   - Capture native PM4 encode + submit + wait CPU time versus the RADV equivalent for the same
     workload (median over repeated interleaved rounds, separate from probe bookkeeping/sysctl
     sampling).
   - Record whether a single draw's native encode cost is clearly below the RADV `nvmtl_vk_cmd_*` +
     `radv_Cmd*` path, and confirm the GFX ring behaves under concurrent desktop traffic.

**Exit gates:** bit-exact output; zero fault/refusal/reset drift; GFX queue accepts the stream without
hang; native encode+submit CPU measured; all offline ASan/UBSan tests and CP-walk validator green; no
live bundle or WindowServer change required (staged probe only). **Kill switch:** none needed in
production because G0 is standalone; probe is opt-in and never linked into WindowServer behavior.

### G1 — opt-in simple-2D RenderPass fast path (conditional, only after G0 meets gates)

**Goal:** for eligible simple 2D render passes in an explicitly opted-in compositor (initially only
a test harness process, not WindowServer), record native GFX PM4 instead of RADV, with per-command-
buffer fail-closed fallback and an immediate kill-switch.

Eligibility (start narrow, widen only with evidence):

- Exactly one color attachment, no depth/stencil, no MSAA/resolve, no framebuffer fetch, no
  multi-layer/array/3D/cube, no indirect draw, no mixed compute/blit/accel encoder in the command
  buffer.
- Attachment texture is an IOSurface-backed supported format (BGRA8/RGBA8 initially), linear
  row pitch meeting the 256-byte alignment and bounds guards already used by the surface-import path.
- Pipeline is in a small whitelist: fixed 2D quad VS + textured copy/src-over PS (or solid-fill),
  supported blend factors/ops, no sampler/write masks/swizzle requiring unsupported features.
- `NVMTL_NATIVE_RENDER2D` (example name) opt-in + exact process allow-list; default off; kill switch
  `NVMTL_NO_NATIVE_RENDER2D=1` checked before any allocation/connection; no effect on other apps.
- Fallback: any failed gate records the complete RADV path (or marks the whole command buffer
  ineligible before submit), increments a named fallback counter, and leaves the proven path intact.

Required integration before any live WindowServer A/B:

1. **Texture BO + ownership/coherence** (P2 prerequisite): native VMID B IOSurface import, state
   machine vs RADV, null-out on fallback, cache flush/invalidate at submission and before RADV reads.
2. **Ticket/surfshare ordering**: solve the connection/ticket model; the selector-23 ARM for a
   native-written surface must name the native connection's ticket and hold the writable shared
   backing in its VMID, or the native path must not write display surfaces at all (then G1 is
   pointless for display). Keep selector-22 pending/ready marks and the exact-receipt-before-early-
   release ordering; never release a ready mark before publication is safe.
3. **Commit/completion integration**: native submit must drive `Committed`/`Scheduled`/`Completed`,
   completion handlers, shared events, and `waitUntilScheduled`/`waitUntilCompleted` semantics; do not
   break `commitAndWaitUntilSubmitted`'s WindowServer wait contract.
4. **Measurement + acceptance**: read-only baseline/candidate A/B with `tools/bench/ws_profile_snapshot.sh`
   (read-only args) and 5s `sample`, plus visual workload checks (typing, Dock, menus, translucent
   surfaces, capture, window drag, video). Require a pre-declared meaningful reduction (e.g., at least
   the measured native-path net saving with no regression in faults/visuals); otherwise retire G1.
5. **Rollback**: env kill-switch, staged driver swap with backup, no in-place `codesign`, keep
   `kKextBuild=36` and Wave32 interlock; never deploy G1 without owner approval and the normal
   staged/atomic procedure.

**Stop conditions for G1:** G0 native encode+submit cost is not clearly lower than RADV; eligible
simple-2D command buffer coverage is low; surfshare ticket/connection integration cannot preserve
exact display ordering without a kernel change; or A/B shows no material WindowServer CPU/latency
win. In any of these, keep G0/P2 primitives and stop before G1.

### 6.1 Risk matrix

| Risk | Severity | Likelihood | Why | Mitigation / gate |
| --- | --- | --- | --- | --- |
| GFX ring CP hang / soft reset / GPU fault | High | Medium | Hand-written graphics state has far more registers/packets than the proven compute preamble; a wrong state word can wedge the PFP/ME or fault. | Derive packets from Mesa/RADV gfx11; strict CP packet-walk validator; G0 offscreen first; homogeneous single IB; watchdog/reset counters checked every run; no WindowServer until G0 passes; fail-closed no-submit on any validation error. |
| Visual corruption / stale pixels / alpha or pitch bug | High | Medium | Format, pitch, blend, color-space and cache visibility mismatches; IOSurface display readback is unforgiving. | Start with BGRA8/RGBA8 copy and src-over only; bit-exact pixel comparison vs RADV; 256-byte pitch/alloc guards; GPU cache flush/invalidate and ownership transitions; immediate RADV fallback. |
| Surfshare / display ordering race | High | Medium | Native connection/ticket must satisfy selector-23 ARM binding and selector-22 mark ordering; a released ready mark before publication can show stale/blank pixels. | Prototype and audit connection/ticket design before G1; preserve exact receipt ordering; keep native path off display surfaces until proven; kill-switch and fault/publish-refusal counters. |
| Mixed-CB fallback doubles CPU | Medium | High | Recording a full RADV fallback plus native work for every trial command buffer can erase the saving. | Track eligibility before recording; only native-record provably eligible CBs or abandon RADV early; measure both paths; G0-first CPU comparison. |
| Pixel-exactness across real CA pipelines | Medium | High | CoreAnimation uses glyphs, masks, filters, blend modes and arbitrary shaders; a narrow whitelist may cover little. | Read-only census of compositor draws/states before G1; whitelist small set; fall back everything else; evaluate coverage before committing. |
| Concurrency / overlapping command buffers / surface holds | High | Medium | WindowServer commits overlapping CBs writing the same surface; native async retirement thread adds another lifetime/ordering dimension. | Reuse P0/P2 retirement and hold counting; exact per-surface deferred publication; ASan/UBSan tests; no early release; fail-closed to legacy ordering. |
| Wave32 / NN interlock regression | High | Low | New fragment/vertex compiler path could emit wave64 for NN/MPS kernels. | Keep existing interlock for all native shaders; reject wave64 NN before emission; G0 uses fixed checked-in ISA; preserve `NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST=cswave32`. |
| Kernel/ABI scope creep | Medium | Medium | Temptation to add selectors or change ring geometry. | No kernel change needed: selector 7 GFX path exists on build 36. Reject kernel changes in G0/G1; keep `kKextBuild=36`. |
| ROI shortfall | Medium | High | Driver wrapper/Objective-C overhead (38% of main driver samples) and CoreAnimation/SkyLight (65.6%) remain. | Pre-declare net savings gate from G0; stop before G1 if native cost is not clearly lower than RADV; pursue wrapper/surface-keep optimizations in parallel. |

---

## 7. What this audit does not establish

- No live testing of any native graphics PM4 path, descriptor, or VMID B IOSurface mapping was
  performed; G0 correctness and performance are unproven.
- The 5s sample is a single snapshot of a live desktop; percentages are sample shares, not a
  reproducible benchmark arm. Hardware PMU, GPU timings and frame drop data were not collected.
- The exact share of CoreAnimation compositor command buffers that would qualify for a simple-2D fast
  path was not measured; a read-only draw/pipeline census is a prerequisite for G1.
- No claim is made that the existing `NVMTL_RP_LIGHT=1`, background release, or surfshare ARM/COMPOSITE
  optimizations have been re-A/B tested here; the audit only confirms current live config/counters and
  code behavior.
- No live configuration, bundle, kext, trust list, AuxKC, NVRAM, EFI, SIP/AMFI or boot-args state was
  changed by this audit.

---

## 8. Appendix — key live probe values

```
WindowServer pid                 204 (unchanged)
debug.phxfb_zerocopy             1
debug.phxfb_zc_async             1
debug.phx_surfshare              1
debug.nvaccel_iop                1
debug.nvaccel_iop_flip           1
debug.nvaccel_surface_gpu        1
debug.nvaccel_surface_gpu_on     1
debug.phxfb_hwcursor             1
debug.phxfb_hwcur_errors         0
debug.phxfb_zc_faults            0
debug.phx_uma_vram_faults        0
debug.phx_hang_kills             0
debug.phx_soft_resets            0
debug.nvaccel_iop_fail           0
debug.phxfb_zc_fallbacks         0
debug.phxfb_zc_present_refused   0
debug.phxfb_zc_flips             61398
debug.nvaccel_iop_ok             527945
debug.nvaccel_surface_gpu_marks  2896256
phx-build                        36
phx-boot-state                   2
phx-startup                      31 (compute + gfx queue bits)
```

Active sample counts:

- total active leaf samples: **1095** across 18 threads (2473 per-thread samples).
- main thread active: **650** (26.3% of its samples).
- CoreAnimation render-server active: **210** (8.5%).
- background/root-queue/pump active: **235** (9.5%).
- NVMTLDriver-attributable: **262** total (**217** main + **45** background).
- main driver entries: texture wrap **68**, render state/bind **64**, draw **53**, dealloc/destruct **12**,
  commit/scheduled **9**, sampler **7**, command buffer **4**.
- main driver leaves: RADV **70**, IOKit/kernel **27**, IOSurface **2**, pure NVMTLDriver **36**,
  runtime/objc/CF/malloc/other **82**.
- background pump entry `__nvmtl_pump_buffers_block_invoke_2`: **42** samples.
