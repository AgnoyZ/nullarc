# GFX11 Hang Recovery, Attribution Telemetry & Colour-Image Spill Audit (Item 265 — P0 + P1 + P2)

> **Validation scope:** 100% offline. No `sudo`, no live system files (`/System`, `/Library`, the shared GPU state,
> `NMTrustList`, `AuxKC`, `EFI`, `nvram`, `sysctl -w`) were touched and no live GPU/Metal/Vulkan probe was run.
> `kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`); legacy `src/phxbringup/PhxBringup.cpp` was not
> modified. Offline validation does **not** authorize a hardware acceptance claim; the owner-approved staged
> deployment and live trial remain required (Section 7).

This document covers the implementation of the owner-approved P0 + P1 + P2 route from
the 2026-12-23 read-only investigation report (2026-12-23 10:56 and 13:02 780M
`hang=0->4` GFX-ring wedges, non-recovery, missing attribution, and the `< 1 MiB` colour-image spill).

---

## 1. What was broken (one paragraph)

`gfx11::softReset` was only an RLC-safe-mode `SQ_CMD` wave kill. `Scheduler::softReset` then zeroed the ring,
**published the queue fence as the newest sequence** and bumped the generation, so a ticket whose work was dropped
read the restarted fence as *finished*: `doWaitSeq` reported success (`VK_SUCCESS`) for lost work and `NVMTLDriver`
only noticed via the 1 s keep-witness miss. Nothing ever reset CP/MEC/MES state, cleared a latched GPUVM fault or
flushed TLBs; a post-reset queue that hung again simply restarted the 3 s/6 s/9 s ladder (`hang=0->4`), while the
compositor resilience budget (6 recoveries / 30 s) kept WindowServer submitting into a dead GPU until it was disabled
and relaunched onto the same wedged device. The kernel's stage lines went to `IOLog` only (not persisted), the
first-fault snapshot had no IB/register fields, and `BoTable::create` capped CPU-visible VRAM at 256 MiB so a
sub-1 MiB opaque colour image was refused and spilled to system memory with 2250 MB free.

---

## 2. P0 — Real GFX11 recovery, liveness proof and honest device loss

### 2.1 The GFX11 hardware reset (`src/phxbringup/core/ip/gfx11_reset.{h,cpp}`, wired from `ip/gfx11.cpp`)

`gfx11::soft_reset` keeps the live `gfxKillWavesLocked(0, true)` first (so `debug.phx_hang_kills` keeps its
meaning: one kill per reset) and then, when the shell has bound a `BootIo` seam (`BindParams::bootIo`, the same
BAR0/BAR2/MMIO seam `mes11_bootstrap` uses), runs `gfx11HardwareReset()`:

| Step | What is written | Verified provenance |
| --- | --- | --- |
| 1. Snapshot + fault clear | read `GRBM_STATUS` (`0x1260+0x0DA4 = 0x2004`), `GRBM_STATUS2` (`0x2002`), `CP_STAT` (`0x1260+0x0F40 = 0x21A0`), `RLC_STAT` (`0xA000+0x4C04 = 0xEC04`), `GCVM_L2_PROTECTION_FAULT_STATUS` (`0x1260+0x15C8 = 0x2828`), `..._ADDR` lo/hi (`0x15C9/0x15CA`); if status != 0 write the read value back (write-one-to-clear) | `tools/phxctl/phxctl.c` `gc_regs`, `core/ip/gfxoff.h`, `tools/phxctl/mesboot.c:494` (SEG0(0x15c8/9/a) fault status/addr) |
| 2. MES legacy-queue reset | `MES_SCH_API_RESET` (opcode 8) 64-dword frame per queue, appended at the MES scheduler ring's current wptr (read from the VRAM shadow at `kBootSchWbOff+16`), followed by a `QUERY_STATUS` (opcode 11) frame; wptr shadow updated, doorbell `kBootDbSched` (0x16) rung; QUERY fence (`kBootSchWbOff+32`) polled <= `mesTimeoutMs` (50 ms) and the API status word (`+64`) must be non-zero. Frame fields: `reset_queue_only` (bit 0) + `reset_legacy_gfx` (bit 3); `doorbell_offset` (dw4) and `doorbell_offset_lp` (dw13) = doorbell index; `queue_type` (dw7) 0=GFX / 1=COMPUTE; `pipe_id_lp/queue_id_lp/vmid_id_lp` = 0 (what `ADD_QUEUE` mapped); `mqd_mc_addr_lp` (dw11-12), `wptr_addr_lp` (dw14-15) = MC addresses of the boot layout MQD and wptr shadow; `api_status` at dw24-27 (`{fence_addr, 1}`) | Frame layout: `tools/phxctl/mes_v11_api_def.h` `union MESAPI__RESET` — **static_asserted** against the real header in `tests/core/test_gfx11_reset.cpp`. Geometry/queue mode: `ip/mes11_bootstrap.cpp` (`ADD_QUEUE` with `map_legacy_kq` for the legacy gfx + compute KQ, `kBoot*Off`, `kBootDb*`) — the mode PhxBringup actually runs on Phoenix. Linux reference: `mes_v11_0_reset_legacy_queue()` in `mes_v11_0.c`, called by `gfx_v11_0_reset_queue()` in `gfx_v11_0.c` |
| 3. GRBM soft reset (fallback only) | **only when the MES reset was unavailable or refused**: enter RLC safe mode (`RLC_SAFE_MODE 0xA980 <- 0x3`, poll bit 0 clear, the verified `gfxKillWaves` handshake); `GRBM_SOFT_RESET` (`0x1260+0x0D60 = 0x1FC0`) `<- SOFT_RESET_CP|SOFT_RESET_GFX` (`0x3`); `delayUs(50)`; `<- 0`; poll the self-clearing bits `== 0` (bounded 100 x 10 us); exit safe mode (`0x1`, always, even on failure) | Linux amdgpu `gfx_v11_0_soft_reset()` (`gfx_v11_0.c`), `gc_11_0_0_offset.h` `mmGRBM_SOFT_RESET = 0x0d60`, `gc_11_0_0_sh_mask.h` `GRBM_SOFT_RESET__SOFT_RESET_CP` bit 0 / `__SOFT_RESET_GFX` bit 1. **Caveat:** CPF/CSF/SRLC/RLC reset bits are deliberately NOT set — resetting those engines without reloading MES/RLC firmware (`mes11_bootstrap`) would orphan the scheduler queues. A stuck reset bit or an RLC that never acks safe mode returns `Timeout` (GRBM_SOFT_RESET is not written outside safe mode) |
| 4. GCVM TLB flush | `phx::vm::tlbFlush(os, vmid)` for every hardware VMID 8..15 (invalidation engine 17 request/ack, bounded 1000 us each); any timeout fails the reset (`Timeout`) so the ring is never resumed on stale translations | `core/vm/tlb.cpp` (the live `vmFlushTlb` sequence verbatim); Linux `gfxhub_v3_0_program_invalidation` for the engine-17 layout already programmed by `mes11_bootstrap::gart()` |
| 5. Clear-state preamble | write `kBootCsbGfx11[960]` (`core/ip/csb_gfx11.h`, the exact table `ADD_QUEUE(gfx)` used at boot) to the head of the gfx ring; outcome: `gfxPreambleDwords = 960`, `gfxWptrAfter = 960` | `mes11_bootstrap::addGfxQueue()`, Linux `gfx_v11_0_cp_gfx_start()` |

The sequence is **fail-closed**: capability/geometry checks run before any write (`mcBase == 0x8000000000`, plan
clamped to the ring), every step's failure returns a non-Ok `Status`, and the scheduler's liveness probe (2.2) is
what turns a successful callback into a *verified* recovery. The shell's `schedSoftReset()` returns the `Status` and
maps the outcome's preamble into the scheduler's `ResetPlan` (`q[1].keepPrefixDw = 960; q[1].wptr = 960`).

**Hardware caveat (owner trial):** the MES `RESET` frame field combination (`reset_queue_only | reset_legacy_gfx`
with the lp `ADD_QUEUE` geometry) is derived from the in-tree Linux header and the bring-up that is running, but
has not been exercised on silicon in this offline item. If MES refuses it (API status 0 / fence timeout), the
sequence falls through to the GRBM reset; if the reset does not revive the ring, the liveness probe fails and
`deviceLost` latches (never a false success, never a reset loop).

### 2.2 Ring restart plan and the post-reset liveness probe (`core/sched/softreset.cpp`, `phx_sched.h`)

* **`RingRestart` / `ResetPlan`** (`phx_sched.h`): `Ops::softReset(void *ctx, ResetPlan *plan)` may return a per-queue
  restart: `keepPrefixDw` leading ring dwords the hardware reset wrote (kept, never zeroed) and `wptr` the write
  pointer the ring continues from. Zero-initialized it is the historical empty-ring restart. The scheduler sanitizes
  the plan (`keepPrefixDw <= wptr < ringDw`) before `restartQueue()`.
* **`restartQueue()`** zeroes only `[keepPrefixDw, ringDw)`, sets `wptr`/writeback to the plan wptr, clears the
  history (incl. the new first-IB attribution fields), and writes the fence = newest sequence as a *generation
  barrier*; the per-ticket generational `result()`/`resultLockFree()` answer `Faulted` for the lost ranges (and the
  probe timeout below makes every unfinished ticket `Faulted`).
* **`probeQueue()`** (Item 265): with `resetInProgress` set (submits return `Busy`, the watchdog tick is a no-op),
  the scheduler emits `NOP (0xC0001000, 0)` + `RELEASE_MEM` (the exact live `kFenceGcr` encoding) writing
  `kProbeMagic = 0x5048523100000001` to the queue's fence at the queue's current wptr; updates the wptr shadow, drains
  the WC path and rings the doorbell; polls `queueFence == kProbeMagic` (yielding `phx_os_sleep_us`, no lock held) for
  at most `probeTimeoutMs` (default 50 ms); then scrubs the 10 probe dwords and republishes the scheduler's fence
  value. **wptr stays after the probe** (`plan.wptr + 10`): the CP's read pointer is there and rewinding would
  desynchronise the ring. An offline seam `Ops::probeArm` lets the sim fixture retire the probe synchronously
  (TSan-clean, no helper threads); production leaves it null and the hardware retires it.
* `softReset()` returns **`Ok` only when `Ops::softReset` returned `Ok` AND every restarted queue retired the probe**;
  a failed callback returns its status (`deviceLost` latched `ResetCallbackFailed`), a failed probe returns
  `Timeout` (`deviceLost` latched `ProbeTimeout`).

### 2.3 Bounded retries and the `deviceLost` latch (`watchdog.cpp`, `softreset.cpp`)

* `Scheduler::softReset()` refuses once `deviceLost` is latched (`Status::Faulted`), so no reset loop can start.
* The retry window (`resetRetryWindowMs = 30000`, `resetRetryMax = 2`) counts resets per window: when watchdog stage
  3 fires again with the window already at the cap, `tick()` latches `deviceLost(ResetRetryCap)` instead of calling
  `softReset()` again. `tick()` is a no-op while `deviceLost` or `resetInProgress` is set.
* `Scheduler::submit()` returns `Status::Faulted` on a latched device (`Busy` while the probe runs, bounded);
  `result()`/`resultLockFree()` return `Faulted` (not `Busy`) for any unfinished ticket once `deviceLost` is latched.
* `Scheduler::lostSeq(seq)` and the per-connection ticket ring (`kRecentTickets = 64`) let the client answer
  "lost generation" honestly (2.4).

### 2.4 Honest fence / generation-loss state machine (kernel ↔ winsys ↔ NVMTL)

```
           +------------------------------- kernel (PhxBringup v2) -------------------------------+
client --->| doSubmit: deviceLost? -> kIOReturnAborted ; Scheduler::submit (Faulted / Busy during probe)
           | doWaitSeq(target, timeout):
           |   deviceLost? -> kIOReturnAborted
           |   ticket = recentTicket(target) (seq -> generation)
           |     resultLockFree / exact result():
           |       Ok        -> completion (write pending fence, return success)
           |       Busy      -> wait (bounded by timeout)
           |       Faulted   -> kIOReturnAborted           (lost generation: NEVER VK_SUCCESS)
           |       Stale/old -> lostSeq(target) ? kIOReturnAborted : monotonic retired watermark
           +---------------------------------------------------------------------------------------+
                         | kIOReturnAborted (0xE00002EB)
     Darwin winsys / RADV (external) : maps the I/O error to VK_ERROR_DEVICE_LOST
                         |
     NVMTLDriver (nvmtl_vk.c, nvmtl_ctx_resilience.h):
       VK_ERROR_DEVICE_LOST (vkQueueSubmit / vkWaitForFences)
         -> nvmtl_ctx_resilience_on_device_lost(): latches backend_latched_down for EVERY role
            (WindowServer included), latch_reason = NVMTL_REFUSE_DEVICE_LOST. No 6x25 s grace loop.
       VK_TIMEOUT (own give-up without a device-loss answer) / completion witness miss on a fence that
       actually advanced (the kernel's probe proved the queue alive again)
         -> bounded compositor grace only: nvmtl_ctx_resilience_on_vk_failure / (on_verified_reset)
            <= 6 recoveries / 30 s, synthetic error CB for WindowServer after the budget.
```

* `NVMTL_REFUSE_DEVICE_LOST` is an additive refusal code (`nvmtl_cmd_refusal.h`); `nvmtl_ctx_resilience_t` gains
  `device_lost_latched`, `device_lost_events`, `verified_reset_recoveries`; `nvmtl_ctx_resilience_on_vk_failure()`
  also fails closed once `device_lost_latched` is set (defensive).
* Additive ABI flag `PHXN_INFO_DEVICE_LOST = (1 << 3)` in `phxn_info::flags` (QUERYINFO) reports the latch.
* The client never sees a dropped pre-reset ticket reported as completed: `doWaitSeq` consults the ticket's
  generation (recent-ticket ring), then the lost ranges / deviceLatched state, and returns `kIOReturnAborted`.
* `PHXN_SEL_WAITSEQ` packet shape is unchanged (3 in / 3 out, ABI 1.12).

---

## 3. P1 — Durable first-fault and spill attribution telemetry

### 3.1 First-fault snapshot (`core/sched/fault.cpp`, `phx_sched.h`)

`Queue` now records the first IB's GPU VA and dwords (`fibVa`, `fibDw`) with every submission; `Fault` gains:
`ctx`, `ibVa`, `ibDw`, `grbmStatus`, `grbmStatus2`, `cpStat`, `rlcStat`, `vmFaultStatus`, `vmFaultAddr` (all captured
under `gpuLock` at the first confirmed fault, before any kill — `phx_os_mmio_read` is a plain non-blocking read).
Register indexes are the verified BAR5 dword indexes listed in `phx_sched.h` (`kFaultReg*`). **SQG_STATUS is not
captured**: no verified offset exists in this tree (nor in the pinned headers); inventing one was refused.
`debug.phx_hang_last_*` exposes every field; DEBUG selector 114 (`PHXN_SEL_DBG_FAULT`, packed `PHF1`) is unchanged.

### 3.2 Unified log (`core/backend_iokit.cpp`)

`phx_os_log` now mirrors every line through the public `<os/log.h>` KPI (`os_log_error` for errors,
`os_log`/OS_LOG_TYPE_DEFAULT — persisted — otherwise, constant format strings, `%{public}s` of the already-bounded
191-byte buffer) in addition to the existing `IOLog`. The kext SDK (`MacKernelSDK/Headers/os/log.h`) was verified to
compile and link (`__os_log_default`, `__os_log_internal`); the two imports are justified in
`tools/check_core_arch.py` (`K2_JUSTIFIED`) and listed for K5. `refreshHangTelemetry()` logs the retained snapshot
once as two lines (`phxf ...`, `phxr ib=.../dw wptr=... rptr=... grbm=... cps=... rlcs=... vmf=...@0x...`), and logs
the `deviceLost` latch once. Watchdog stage 1/2/3 lines, soft-reset ok/fail lines and the retry-cap line all go
through the same path.

### 3.3 Additive read-only sysctls (33 rows, 3 tables — `registerHangTelemetrySysctls()`)

Pinned 71-row table unchanged. Total OID demand 172 / 256 (headroom 84); `test_sysctl_oid_capacity` updated.

* `debug.phx_hang_last_reason|stage|queue|generation|vmid|pid|ctx|ib_dw|wptr|rptr|later_events|resets` (int)
* `debug.phx_hang_last_seq|fence|ib_va|vm_fault_addr|grbm_status|grbm_status2|cp_stat|rlc_stat|vm_fault_status` (quad)
* `debug.phx_soft_reset_attempts|probe_ok|probe_fail|fail|last_ms|last_status|mes_ok|grbm_used|tlb_fail|retry_cap` (int)
* `debug.phx_device_lost` (int 0/1) and `debug.phx_device_lost_reason` (0 none, 1 reset callback failed, 2 probe
  timeout, 3 retry cap) (int)

Cell sources: `Scheduler::{faultSnapshot, resetAttempts, probePasses, probeFailures, resetFailures, lastProbeMs,
lastResetHwStatus, resetRetryCapHits, deviceLostLatch, deviceLostWhy}` and `gfx11LastReset()` for the last reset's
MES/GRBM/TLB outcome. Updated on every watchdog tick, PM tick and after every soft reset.

### 3.4 Allocation refusal telemetry

* `BoTable::create`/`importHost` log a rate-limited (first 16, then every 1024th) line for every refusal path:
  `bo refused: <pool> sz=<bytes> dom=0x.. flg=0x.. vis=used/total hi=.. gtt=.. host=.. bos=live/4096` — the exact pool
  (`vram visible`, `vram high`, `visible+hiuma`, `gtt`, `handles`, `wired cap`, `kernel alloc`, `kernel map`,
  `pool race`, `host import`), requested bytes/domains/flags and all pool occupancies.
* `IOAccelPhxNativeClient::doGemVa` logs `gemva refused (<why>): op handle va size off flags status ior pid`
  (first 16, then every 1024th) on every refusal path (non-canonical VA, GPU not ready, asleep, device lost, no
  VMID, page tables/map/unmap refusal).

### 3.5 NVMTL first-failure attribution (`nvmtl_vk.h/.c`, `NVMTLObjects.m`, `nvmtl_ctx_resilience.h`)

`nvk_cmdbuf` carries a fixed-size attribution block (no heap): last bound pipeline kind (1 graphics / 2 compute),
shape identity hash (`nvk_pipeline.shape_identity`), shader count (2 + 2 for tess; 1 for compute), draw/dispatch
count, and up to 4 bound IOSurface IDs (`nvmtl_vk_cmd_note_surface`, called from `setVertexTexture`,
`setFragmentTexture` and compute `setTexture`). On `completion witness missing`, `vkQueueSubmit` failure and
`vkWaitForFences` failure the driver logs one bounded privacy-safe line:
`hang_diag: ... proc=<sanitized> pid=<pid> pipe=<graphics|compute|none> hash=0x.. shaders=<n> surf=<n>:<id>,<id>,<id>,<id>`
(process names that look like paths are redacted; numbers only).

---

## 4. P2 — Trigger audits and the 256 MiB colour-image spill

### 4.1 Surface 61 `surface backing upgrade` path (13:02 prime suspect)

Audit of `NVMTLDevice.m:1470-1697` (`nvmtl_surface_view_resync_locked`, `nvmtl_surface_upgrade_root_locked`,
`nvmtl_surface_grant_live`, `nvmtl_surface_ensure_shared`) and `nvmtl_vk.c:11625-11726`
(`nvmtl_vk_image_create_buffer_alias`):

1. **Handle lifetime / UAF under in-flight command buffers — safe by construction.** An upgrade captures the old
   `nvk_image` + `nvk_buffer` into an `NVMTLRetiredBacking`, appends it to `_retiredBackings` and swaps in the new
   pair; the old VkImage, its views and the old host BO are destroyed only when the root deallocates (and views'
   replaced `_ownView`/`_swzView`/`_ownStorageView` are retired the same way). In-flight command buffers (which retain
   the wrappers) therefore never observe a freed handle. The new alias image binds the *same* IOSurface pages
   through a fresh host-pointer import, so an old view still samples the same pixels.
2. **Synchronisation hardening implemented.** The in-place swap happened before `_iGen++` and handle installation
   before `_viewGen = gen` with plain stores. Both are now **RELEASE-published after** the swap/retired-backing
   bookkeeping (`__atomic_store_n(&r->_iGen, r->_iGen + 1, __ATOMIC_RELEASE)`,
   `__atomic_store_n(&t->_viewGen, gen, __ATOMIC_RELEASE)`), matching the acquire loads on the read paths. The
   upgrade still runs under `@synchronized(root)` (+ `@synchronized(view)` for the resync, `@synchronized(dev)` for
   the cache/keep re-registration), and all reads of the root/device maps happen under those monitors.
3. **Grant accounting.** Each `nvmtl_surf_share_import_host` claim is held by the buffer that wrapped it; a retired
   buffer keeps its claim until the root dies, so a binding is never released under an in-flight CB. A failed or
   unowned import and a failed alias creation destroy the temporary buffer, release the unowned binding and roll
   `_ssGeneration` back to 0 without touching the old backing.
4. **Churn (characterised, telemetry added).** Three upgrades of one surface in 71 ms (log: gen 56 -> 58 -> 60) each
   add one retired backing (pinned until the wrapper dies; accounted in `_retiredBytes` / keep size). That is the
   zero-UAF contract, not a UAF; the upgrade log line now reports `rapid=<n>` (upgrades inside a 1 s window) so
   churn is visible.
5. **Not a hang trigger in the logs**: the compositor submission queued right after the three upgrades is the
   *first observer* of the wedge; the 10:56 hang had no upgrade at all, so surface 61 is a temporal associate only.
   The liveness probe/reset fixes make any such submission recoverable or honestly fail.
6. **Offline replay test**: `tests/test_nmplugin_surface_upgrade_liveness.py` cuts the real
   `nvmtl_surface_view_resync_locked` / `nvmtl_surface_upgrade_root_locked` out of `NVMTLDevice.m` and replays three
   rapid upgrades (gen 56/58/60) with an in-flight command buffer holding the earlier image view and host buffer:
   no handle is destroyed during the upgrades, views resync to the new generation, old views are retired (not
   destroyed), root death frees every handle exactly once, and failed/unowned imports leave the old backing in
   place. It also checks the RELEASE-store ordering above.

### 4.2 `NVMTL_COMPUTE_WAVE_SIZE=32` / CoreImage / `VTMTSComputeFunction` audit (offline)

* The Wave32 interlock is intact: `nvmtl_wave_size.h` (`nvmtl_wave_pin` legality: `min <= size <= max`,
  `size >= local x` or full-subgroups with `x % size == 0`; `RADV_PERFTEST=...` token append; `NVMTL_ALLOW_NN`
  exact-token process list, never `1/all/*`), `nvmtl_vk.c` (`NVMTLLibraryLoad.m` env defaults), and
  `nvmtl_nn_allow_process` are untouched by Item 265.
* `VTMTSComputeFunction` (`newFunctionWithName ... 242 constants`, 95 604 B SPIR-V) and the CoreImage
  `ci_affine_*_hsvwheeldithered` compute pipelines go through the ordinary RADV compute path with the air-nir
  function-constant specialization (`nvmtl_air_nir_fc_encode.*`) and the required-subgroup-size pin; the pipeline
  creation failure at 13:02:45.651 (`compute pipeline creation failed`) happened after the ring wedged (the
  10:56 hang has no VTMTS/CoreImage activity), consistent with the report's victim classification.
* No translator change was made: no offline evidence of an unsupported AIR/SPIR-V construct in the surviving logs
  (the pipeline logs are absent); the real risk is a workload-specific GFX11 shader/ISA bug, which now fails
  closed by device-lost instead of hanging the desktop (and is attributed by the new telemetry).

### 4.3 `< 1 MiB` colour image `SPILLED to system memory (RM refused it)` — root cause and fix

**Root cause.** The v2 shell passed `phx::mm::Budgets{}` to every client `BoTable` (`PhxNativeClient::start`), whose
defaults are the legacy 256 MiB CPU-visible VRAM pool (`visTotal`), 1536 MiB wired high pool, 512 MiB GTT. RADV's
opaque device-local image BO request (`domains = VRAM|GTT`, CPU access not required; `wantsHiUma == false` because
`NO_CPU_ACCESS` was not set) is placed in the CPU-visible pool; once WindowServer's traffic filled that 256 MiB pool,
a sub-1 MiB image was refused (`Refusal::Vis` -> `VK_ERROR_OUT_OF_DEVICE_MEMORY` from `pvkAllocateMemory`), the
eviction pass found every registered texture undrained and evicted 0 MB, and NVMTL spilled to a system memory type
(while the card had 2250 MB free). The live build34 budget module (#17,
`tools/upstream34_layout/apu_mem_budgets.py`) already sized clients 1 GiB visible / 3 GiB high / 2 GiB GTT /
512 MiB max BO; the v2 shell never adopted those values.

**Fix (GPU path, no CPU fallback):**

1. `PhxNativeClient::start` now initializes each client `BoTable` with the proven #17 pools
   (`PhxV2Tables.h kClientVisTotal=1024 MiB, kClientHiTotal=3072 MiB, kClientGttCap=2048 MiB, kClientGttMaxBo=512 MiB`,
   host pools unchanged). Core `Budgets{}` defaults stay untouched for the pinned-parity gate (G6).
2. `doQueryInfo` reports `table_.budgets()` (the real pools) instead of a locally constructed default.
3. Additive `Budgets::vramOverflowToHiUma` (default **false**): when enabled by the shell and a VRAM request that
   does **not** require CPU access overflows the visible (and wired high) pools while a UMA pool exists, the BO is
   placed in the verified high-UMA carve-out (`Backing::Uma`, `kPlacedHiPool`) — never for `CPU_ACCESS_REQUIRED`
   requests (CPU-mapped BOs keep the CPU-visible, `SYS_PAGES`-backed path and `clientMemoryForType` mapping).
4. Refusal telemetry names the exact pool/request/occupancy (Section 3.4).
5. Offline tests (`tests/core/test_bo_table_spill.cpp`): reproduce the 257 MiB opaque refusal with the legacy
   defaults (`Refusal::Vis`); succeed with the shell budgets; mix CPU-visible + GTT BOs and verify the CPU-mappable
   overflow is refused without touching UMA; verify the high-UMA fallback places a plain-VRAM overflow in UMA and
   leaves it off by default; verify refusal log contents and rate limiting.

---

## 5. File index (Item 265 changes)

| Area | Files |
| --- | --- |
| Scheduler reset/probe/latch | `core/phx_sched.h`, `core/sched/softreset.cpp`, `core/sched/watchdog.cpp`, `core/sched/submit.cpp`, `core/sched/ring.cpp`, `core/sched/fault.cpp` |
| GFX11 reset | `core/ip/gfx11_reset.h`, `core/ip/gfx11_reset.cpp` (new), `core/ip/gfx11.cpp`, `core/ip/ip_table.cpp`, `core/phx_ip.h` |
| BO pools / telemetry | `core/phx_mm.h`, `core/mm/bo_table.cpp` |
| Unified log | `core/backend_iokit.cpp`, `tools/check_core_arch.py` (K2 justification) |
| v2 shell | `v2/PhxV2Tables.h`, `v2/PhxNativeABI.h`, `v2/PhxBringupService.h/.cpp`, `v2/PhxNativeClient.h/.cpp` |
| NVMTLDriver | `nvmtl_vk.h/.c`, `NVMTLObjects.h/.m`, `NVMTLDevice.m`, `nvmtl_ctx_resilience.h`, `nvmtl_cmd_refusal.h` |
| Tests | `tests/core/test_gfx11_reset.cpp` (new), `tests/core/test_softreset_liveness.cpp` (new), `tests/core/test_bo_table_spill.cpp` (new), `tests/core/sched_fixture.h`, `tests/core/test_softreset.cpp`, `tests/core/test_submit_golden.cpp`, `tests/core/test_sysctl_oid_capacity.cpp`, `tests/core/test_v2_abi_parity.cpp`, `tests/test_winsys_resilience_hang_diag.cpp`, `tests/test_nmplugin_surface_upgrade_liveness.py` (new) |

---

## 6. Offline validation

All commands ran under `nice -n 15` with `-j2`. `kKextBuild = 36` is checked by `test_v2_abi_parity`,
`test_sysctl_oid_capacity` and `test_item265_hang_recovery_contract`.

| Gate | Result |
| --- | --- |
| `sh src/phxbringup/v2/build.sh <MacKernelSDK>` | PASS — `-Wall -Wextra -Werror -Wframe-larger-than=1024`, largest frame 904 B, ad-hoc signed, 3-file bundle, 397 imports (395 + `__os_log_default`/`__os_log_internal`) |
| `tools/check_core_arch.py --audit-kext-bundle` (K1–K4) | PASS — K1 904 B, K2 no C++/STL runtime, K3 bundle+codesign `--deep --strict`, K4 clflush/mfence/PTE policy; K5 (live KC exports) deferred to CI/owner (needs the live kernel collection) |
| `sh src/nmplugin/build.sh <Vulkan-Headers>` | PASS — no new warnings from the changed files, no AppKit linkage (CoreFoundation/Foundation/IOKit/IOSurface/Metal/libc++/libobjc/libSystem) |
| `make test-core` | PASS — **45/45** tests (ASan+UBSan), incl. new `test_gfx11_reset`, `test_softreset_liveness`, `test_bo_table_spill` |
| `make test-core-tsan` | PASS — **7/7** tests, ThreadSanitizer, 0 races (incl. `tsan_fault_churn` with 347 resets / 1000 submits / 0 false-Ok, `tsan_sched_vm_churn`) |
| `make test-winsys-resilience-hang-diag` | PASS — 249 checks (device-lost fail-closed + attribution formatter added) |
| `python3 -B tests/test_nmplugin_surface_upgrade_liveness.py` | PASS — 3 rapid upgrades (gen 56/58/60) with in-flight CB handles, resync, retire/free-once, unowned/alias-failure rollback |
| `python3 -B tests/test_item265_hang_recovery_contract.py` | PASS — kKextBuild 36, WAITSEQ lost-generation rejection, no EAGAIN, os_log K2 justification, ABI/plan/budget wiring |
| `python3 -B tests/test_nmplugin_device_loss.py` / `test_nmplugin_surface_root_share.py` / `test_nmplugin_surface_epoch.py` / `test_nmplugin_surfshare_lifecycle.py` | PASS |

Staging-pin maintenance required by the additive changes: `tools/build34_dcn_render_map_stage.py` `ABI_SHA256`
(new `PHXN_INFO_DEVICE_LOST` define in `PhxNativeABI.h`; ABI 1.12 structures/selectors unchanged) and
`tools/build34_dcn_render_write_stage.py` `INPUTS` digests for `NVMTLDevice.m`/`NVMTLObjects.m`/`nvmtl_vk.c`/
`nvmtl_vk.h` (plus `NVMTLEventSync.m`, which had already drifted on `main` after Wave 14d). Every staged anchor still
matches exactly once.

---

## 7. Hardware acceptance plan (owner approval required — NOT executed)

1. Build the kext with the reviewed MacKernelSDK, run `make kext-v2-bundle KERNEL_SDK=...` (K1-K5) and the
   `KeepsCheckArc`/CDHash manifest steps; `kKextBuild` MUST read 36; `phxdebug=1` stays in boot-args and the sealed
   `boot_args_sha256` configs stay untouched.
2. Stage the signed kext, validate, atomically swap (never in-place on the live bundle), regenerate `NMTrustList.kext`
   (`tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`), rebuild AuxKC preserving existing kexts; keep
   rollback backups intact.
3. Live trial (single variable at a time): verify `debug.phx_hang_last_*` / `debug.phx_soft_reset_*` /
   `debug.phx_device_lost*` exist (172 OIDs registered), the unified log shows `phx[I]`/`phx[E]` lines, and
   `debug.phx_hang_ms=3000` is unchanged. Then a controlled hang injection (only with an approved probe) to observe
   the MES/GRBM reset path, the liveness probe and the `deviceLost` latch; confirm the desktop either recovers with
   the GFX ring alive or fails closed cleanly (WindowServer receives a real device loss instead of a 6 x 25 s loop).
4. Rollback: restore the prior `PhxBringup.kext`/AuxKC/NMTrust list from the preserved backups and reboot.

---

## 8. Remaining risks not covered offline

* Real MES `RESET` frame acceptance on Phoenix firmware, GRBM_SOFT_RESET timing/self-clear on silicon, and the
  effect of a CP/GFX-only soft reset while MES keeps running; the liveness probe + fail-closed latch bounds the
  consequence (no false success, no reset loop) but only hardware can confirm recovery probability.
* Whether the clear-state preamble is mandatory after an MES legacy-queue reset (the probe decides; if it is not needed
  the extra 960-dword preamble is harmless).
* The exact trigger of the 10:56/13:02 shader/IB wedge remains unattributed until the new telemetry captures a
  live occurrence (IB VA/dw, pid/ctx/name, GRBM/CP/GCVM fault state, NVMTL pipeline/surface attribution).
* Retired surface backings accumulate per upgrade until the wrapper dies (by design); churn telemetry (`rapid=`) now
  surfaces it, but a long-lived WindowServer wrapper upgraded every epoch still pins one old Host BO/grant per upgrade.
