# NullArc Graphics Architecture — Per-Context GPU Hang Isolation & Self-Healing Resilience (Item 127)

> **Validation Scope:** 100% offline audit, standalone pure-C11 recovery state machine, and ASan+UBSan fault-injection unit tests. No live kext, EFI, AuxKC, NVRAM, SIP, AMFI, sysctl, or GPU hardware submission was mutated or executed. Offline validation does **not** constitute hardware acceptance.

---

## 1. Executive Summary

Prior work (Item #74, `docs/UMA-GPUVM-HANG-RECOVERY-AUDIT.md`) hardened the v2 scheduler watchdog (`Stage 1 -> Stage 2 -> Stage 3 softReset`), fixed generation-ordering races in `Scheduler::result()` / `resultLockFree()`, and preserved `MTLCommandBufferErrorDeviceRemoved` in `NVMTLDriver`. However, our deep audit of `src/phxbringup/` and `src/nmplugin/` reveals six structural resilience gaps that still allow a single misbehaving client shader (e.g., an MPS/WebGPU infinite loop or repeated GPUVM page fault) to repeatedly wedge the shared rings or trigger WindowServer session restarts:

1. **No per-context strike accounting or banning:** After a guilty client triggers `Stage 1` wave kill or `Stage 3` soft reset, `IOAccelPhxNativeClient::doSubmit()` immediately admits its next submission. A tight retry loop can re-hang the GPU every `3 * hangMs` (9 s) indefinitely.
2. **`PHX_AMDGPU_CTX_OP_QUERY_STATE2` is a zeroed stub:** `IOAccelPhxNativeClient::doCtx()` (`src/phxbringup/v2/PhxNativeClient.cpp:424-443`) returns an all-zero `phxn_ctx` for `QUERY_STATE2`, so RADV / `radv_device_check_status()` never learns whether a context suffered a guilty vs. innocent reset.
3. **No compositor-aware innocent-vs-guilty batch attribution:** `Scheduler::restartQueue()` (`src/phxbringup/core/sched/softreset.cpp:93-140`) drops every unfinished submission on both queues uniformly without distinguishing the guilty head submission from innocent `WindowServer` frames queued behind it.
4. **No multi-context soft-reset storm valve:** If multiple independent contexts experience unrecoverable soft resets in rapid succession, the watchdog keeps resetting forever without forcing opt-in features (`GFXOFF`, native compute/render opt-in) off or shedding non-compositor load to protect the display.
5. **Binary process-wide backend death in `NVMTLDriver`:** In `src/nmplugin/nvmtl_vk.c:9035-9098`, any `vkQueueSubmit` or `vkWaitForFences` failure sets `g_state = -1` permanently. In `WindowServer`, the next `-[MTLCommandQueue commandBuffer]` returns `nil` (`nvmtl_cmd_refusal.h:11-16`), causing CoreDisplay to abort the desktop session.
6. **Coarse Metal error mapping:** `nvmtl_cb_metal_code()` (`src/nmplugin/nvmtl_completion.h:243-253`) and `-[NVMTLCommandBuffer nvmtlFinishNative:]` (`src/nmplugin/NVMTLObjects.m:6493-6512`) collapse timeouts, page faults, and native transport timeouts into `MTLCommandBufferErrorInternal` (1) instead of distinguishing `MTLCommandBufferErrorTimeout` (2), `MTLCommandBufferErrorPageFault` (7), and `MTLCommandBufferErrorDeviceRemoved` (11).

This deliverable introduces a standalone, freestanding-compatible pure-C11 recovery policy & state machine (`src/common/phx_ctx_recovery.{h,c}`), a 499-check ASan+UBSan fault-injection suite (`tests/test_ctx_recovery.c`), and the exact integration blueprint below for `PhxBringup` (preserving `kKextBuild = 36`) and `NVMTLDriver`.

---

## 2. Deep Read-Only Audit of Existing Hang & Reset Paths

### 2.1 `PhxBringup` Kernel Scheduler, IP & UserClient Paths

| File & Lines | Component | Observed Behavior | Gap vs. Resilient Per-Context Isolation |
|---|---|---|---|
| `src/phxbringup/core/phx_sched.h:47-91` | `Scheduler` / `Queue` | Two hardware rings (`q[0]` compute, `q[1]` gfx), `kDepth = 64` history slots storing `fseq`, `fend`, `fvmid`, `fgen`, `fpid`, `fSubmitNs`. Global monotonic `generation` bumped on soft reset. | No per-context health/ban table, no `fctx` slot (only `fvmid` + `fpid`), no compositor role tag. |
| `src/phxbringup/core/sched/watchdog.cpp:18-108` | `Scheduler::tick()` | 500 ms watchdog (`debug.phx_hang_ms`, default 3000 ms). Finds oldest `fseq > done`. **Stage 1:** `ops.killWaves(vmid, false)` (single VMID). **Stage 2:** `ops.killWaves(0, true)` (all waves). **Stage 3:** `softReset()`. Progress clears `killedSeq`/`killedAll`. | Always waits `hangMs` between stages even for a repeat offender; no Stage 3 context ban or Stage 4 fail-closed storm valve; does not feed Stage 1 outcome back to per-context strike counters. |
| `src/phxbringup/core/sched/softreset.cpp:93-182` | `Scheduler::softReset()` & `restartQueue()` | Calls `ops.softReset()` unlocked, increments `generation` before republishing fences, records `lost[]` ranges, zeroes both rings & writebacks, sets fences to `gSeq`, invokes `ops.lost(seq, pid)`. | Calls `ops.lost()` without guilty/innocent distinction; `ip::Device::softReset()` only executes `gfxKillWavesLocked(0, true)` rather than MES queue reset/re-map. |
| `src/phxbringup/core/sched/fault.cpp:51-150` | `captureFaultLocked()` & `noteWaitTimeout()` | Retains first-fault snapshot (`PHXN_SEL_DBG_FAULT`, magic `PHF1`) with `vmid`, `pid`, `vmCtx`, `seq`, `fence`, `proc_name`. Matched client wait timeouts counted separately while watchdog is armed. | Read-only diagnostic snapshot only; never drives admission control or context quarantine. |
| `src/phxbringup/core/ip/gfx11.cpp:15-64` | `gfxKillWaves()` / `gfx11Ops()` | `gfxKillWaves` enters RLC safe mode (`kRegRlcSafeMode = 0x3`), writes `SQ_CMD` (`0x13 \| (all ? 0 : (0x80 \| (vmid & 0xf) << 28))`), exits safe mode (`0x1`). `softReset` calls `gfxKillWavesLocked(0, true)`. | Kills shader waves only; if the CP/MEC ring fetcher itself is wedged (bad PM4 packet or unrecoverable GPUVM fault), `SQ_CMD` cannot unstick the ring without MES `REMOVE_QUEUE` / `RESET` or CP reset. |
| `src/phxbringup/core/ip/mes11.cpp:13-53` & `mes11_bootstrap.cpp:35-480` | `MesBootstrap` & `mes11Ops()` | Boot-time MES `SET_HW_RESOURCES` (`kHwRsrcFlags` sets bit 0 `disable_reset`!), `ADD_QUEUE` for legacy GFX KQ and Compute KQ. `mes11Ops()` has `soft_reset = nullptr`. | No runtime MES `RESET` (`MES_SCH_API_RESET = 14`) or `REMOVE_QUEUE` + `ADD_QUEUE` per-queue reset path yet; `disable_reset` bit in `kHwRsrcFlags` suppresses MES autonomous queue reset. |
| `src/phxbringup/core/vm/tlb.cpp:10-40` & `gpuvm.cpp:196-247` | `tlbFlush()` / `Space` / `VmidLender` | 8 hardware VMIDs (8..15) lent LRU across up to `kMaxCtx = 96` isolated 4-level page-table spaces. `tlbFlush()` polls `kRegInvEng17Ack` up to `kTlbPollUs`. | No GCVM/MMHUB page-fault interrupt / status register (`VM_L2_PROTECTION_FAULT_STATUS`) accounting feeding back into per-context recovery. |
| `src/phxbringup/v2/PhxBringupService.cpp:641-731, 1606-1620` | `watchdogTick`, `pmTick`, `surfaceTick`, `schedKillWaves`, `schedSoftReset` | `surfaceTick()` invalidates `SurfaceShare` epoch on `sched_.generation` change while keeping last `Presented` frame alive. `GfxoffGuard` wakes GFX for kills/resets. | `pmTick()` does not enforce a fail-closed override on `gfxoff_.setEnabled(false)` when a soft-reset storm occurs. |
| `src/phxbringup/v2/PhxNativeClient.cpp:424-609` | `doCtx()`, `doSubmit()`, `doWaitSeq()` | `doCtx()` tracks `ctx_[1..64]` booleans; `QUERY_STATE2` returns all zeros. `doSubmit()` checks `powerAwake`, `ibCovered`, `pmGate`, `GfxoffGuard`, then calls `sched().submit()`. `doWaitSeq()` sleeps up to `PHXN_WAIT_CAP_NS` (2 s). | `doSubmit()` performs zero context-ban or fail-closed checks; `doCtx(QUERY_STATE2)` never reports guilty/innocent reset counters; `doWaitSeq()` does not surface `Status::Faulted` distinctly from timeout. |
| `src/phxbringup/v2/PhxV2Tables.h:26, 48-64, 70-173` | `kKextBuild`, `statusToIor()`, `kSysctls[]` | `kKextBuild = 36` (hard invariant!). `Status::Faulted -> kIorError (0xE00002BC)`, `Status::Timeout -> kIorTimeout (0xE00002D6)`. 66 pinned sysctls. | New recovery telemetry sysctls MUST be additive outside the pinned 61-name live parity array (exactly like `phx_gfxoff_*` and `phx_vcn_*` in `PhxBringupService.cpp:1955-2065`), keeping `kKextBuild = 36`. |

### 2.2 `NVMTLDriver` Userspace Fault, Timeout & Device-Loss Paths

| File & Lines | Component | Observed Behavior | Gap vs. Resilient Per-Context Isolation |
|---|---|---|---|
| `src/nmplugin/nvmtl_completion.h:35-65, 243-253` | `nvmtl_cb_state` & error mapping | First-fault-wins spinlocked state machine; exactly-once finalization and callback dispatch. Maps `NVMTL_CB_FAULT_LOST -> NVMTL_CB_METAL_DEVICE_REMOVED (11)` and all other faults to `NVMTL_CB_METAL_INTERNAL (1)`. | Missing `NVMTL_CB_METAL_TIMEOUT (2)` (`MTLCommandBufferErrorTimeout`) and `NVMTL_CB_METAL_PAGE_FAULT (7)` (`MTLCommandBufferErrorPageFault`) mappings, so apps cannot distinguish transient timeout/page-fault from permanent device loss. |
| `src/nmplugin/nvmtl_vk.c:187-196, 8870-9098` | `nvmtl_gpu_wait_budget_ms()`, `nvmtl_vk_submit_begin_at()`, `nvmtl_vk_submit_finish()` | WindowServer wait budget is 5000 ms (give-up 50 s); other apps 60000 ms (give-up 600 s). On `vkQueueSubmit != VK_SUCCESS` or `vkWaitForFences != VK_SUCCESS`, sets `g_state = -1` permanently. | Once `g_state = -1`, `nvmtl_vk_cmd_begin()` (`nvmtl_vk.c:7842-7845`) fails every future command buffer with `NVMTL_REFUSE_BACKEND_DOWN`, causing `-[MTLCommandQueue commandBuffer]` to return `nil` — fatal for `WindowServer` (`CoreDisplay` abort). |
| `src/nmplugin/nvmtl_cmd_refusal.h:11-41` | `nvmtl_refusal` | Documents explicitly that `WindowServer` aborts the session if `-[MTLCommandQueue commandBuffer]` returns `nil`. | Needs a degraded/re-init or synthetic error-returning CB fallback for `WindowServer` when an innocent reset occurs, rather than returning `nil`. |
| `src/nmplugin/NVMTLObjects.m:5582-5613, 6493-6512` | `NVMTLCommandBuffer` & `nvmtlFinishNative:` | RADV path propagates retained `nvmtl_cb_cause()` and `nvmtl_cb_metal_code()`. Native Stage 2D path (`nvmtlFinishNative:`) hardcodes `MTLCommandBufferErrorInternal` on any `!ok` without recording into `nvmtl_cb_note_fault()` or distinguishing timeout vs. banned/lost. | Native compute/render timeouts (`NVMTL_PM4_ERR_TRANSPORT`) do not map to `MTLCommandBufferErrorTimeout` or `DeviceRemoved`, and do not trip a per-process native opt-in fail-closed fallback back to RADV. |
| `src/nmplugin/nvmtl_native_runtime.c:596-607` & `nvmtl_native_async.c:983-1060` | Native submit & async retirement | `wait_seq` timeout (`rt->timeout_ns`, default 2 s) sets `NVMTL_PM4_ERR_TRANSPORT` and fails the slot. | Does not distinguish kernel `kIOReturnError` (context banned / `Status::Faulted`) vs. `kIOReturnTimeout` / `retired == 0`, and does not disable native opt-in on repeated transport failures. |
| `src/nmplugin/nvmtl_wave_size.h:103-141` & `nvmtl_app_profile.h:98-115` | Wave32 interlock & app profiles | Enforces `NVMTL_COMPUTE_WAVE_SIZE=32` + `RADV_PERFTEST=cswave32` + bounded `NVMTL_ALLOW_NN` list. | Must remain strictly preserved! Hang isolation is a **second layer of defense** and must never weaken or bypass the Wave32 compute interlock. |

### 2.3 Comparison Against Linux `amdgpu` GFX11 (`gfx_v11_0.c`, `mes_v11_0.c`, `amdgpu_job.c`, `amdgpu_device.c`)

| Mechanism | Linux `amdgpu` GFX11 (RDNA 3 / Phoenix `gfx1103`) | NullArc `PhxBringup` Today | Target NullArc Design (Item 127) |
|---|---|---|---|
| **1. Soft wave kill** | `gfx_v11_0_ring_soft_recovery()`: RLC safe mode -> `SQ_CMD` kill for offending VMID (`VM_ID` field bits 31:28, `MODE=1`, `CMD=3`). | Implemented in `gfxKillWaves()` (`src/phxbringup/core/ip/gfx11.cpp:17-24`), triggered at Watchdog Stage 1. | Keep as fast Stage 1a (`PHX_RECOVERY_QUEUE_RESET`); track per-context success/failure in `phx_ctx_recovery_t`. |
| **2. Per-queue hardware reset** | `gfx_v11_0_reset_queue()` -> `mes_v11_0_reset_legacy_queue()` (`MES_SCH_API_RESET` with `reset_queue_only = 1` + `legacy_gfx = 1` or `hqd_id` for compute KCQ) resets only the wedged queue/MQD without touching other queues or DCN. Requires `SET_HW_RESOURCES` without `disable_reset` or explicit MES `RESET` packet. | Not implemented; `kHwRsrcFlags` sets `disable_reset` (`mes11_bootstrap.cpp:35`). Watchdog jumps from Stage 2 kill-all to Stage 3 `softReset()`. | Stage 1b enhancement: when Stage 1a `SQ_CMD` fails to move the fence, issue MES `RESET` (queue-only) on the wedged queue before escalating to full `PHX_RECOVERY_SOFT_RESET`. |
| **3. Guilty vs. innocent job/context attribution** | `amdgpu_job_timedout()` -> `amdgpu_ctx_mark_guilty()` / `drm_sched_increase_karma()` credits only the timed-out job's context; `amdgpu_ctx_query2()` reports `AMDGPU_CTX_QUERY2_FLAGS_RESET` + `GUILTY_RESET` vs. `INNOCENT_RESET` (`INRESET`). | `Scheduler::restartQueue()` drops all in-flight entries equally; `doCtx(QUERY_STATE2)` returns zeros. | `phx_ctx_recovery_classify_batch()` identifies oldest unfinished `seq > hw_fence` as `PHX_BLAME_GUILTY` and peer submissions (especially `WindowServer`) as `PHX_BLAME_INNOCENT`. Wire `doCtx(QUERY_STATE2)` to return guilty/innocent reset flags. |
| **4. Context banning (karma limit)** | Once a context's `karma > hang_limit`, `drm_sched_entity_kill()` marks it guilty/banned and `amdgpu_cs_ioctl()` fast-rejects submits with `-ECANCELED` / `-ENODEV` (`VK_ERROR_DEVICE_LOST`). | Absent; offending process can loop submits forever. | Stage 3 `PHX_RECOVERY_CTX_BAN`: sliding-window threshold (default 3 hangs or 5 page faults in 60 s for `APP`/`COMPUTE_MEDIA`, 2x for `SYSTEM`, **immune** for `COMPOSITOR`). Fast-rejects in `doSubmit()` before ring emission. |
| **5. APU / Mode-2 reset vs. Fail-Closed valve** | `amdgpu_device_gpu_recover()` -> `amdgpu_asic_reset()` (`MODE2` reset on VanGogh/YellowCarp/Phoenix APU resets GFX/MMHUB while keeping DCN/display alive). | `ip::Device::softReset()` performs `gfxKillWavesLocked(0, true)` + ring zero/restart. Full Mode-2 SMU reset is not yet wired on macOS (risks DCN flicker without full state save/restore). | Stage 4 `PHX_RECOVERY_FAIL_CLOSED`: if a soft-reset storm occurs across `>= 2` distinct contexts (`>= 4` soft resets in 30 s), trip fail-closed valve — force `GFXOFF` off and native opt-in off, refuse non-compositor submits, and keep `WindowServer` (`PHX_SUBMIT_ALLOW_DEGRADED`) + DCN display alive. |

---

## 3. Per-Context Hang Isolation & Recovery State Machine (`src/common/phx_ctx_recovery.{h,c}`)

### 3.1 Portability & Memory Constraints
- **Language:** Strict pure C11 (`-std=c11 -Wall -Wextra -Werror -pedantic`), C++17 header-compatible (`extern "C"`).
- **Zero dependencies:** Only `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`. Compiles cleanly under `-ffreestanding -Wframe-larger-than=1024` (XNU kernel ABI budget).
- **Zero heap allocation:** Fixed static capacity (`PHX_CTX_RECOVERY_MAX_CONTEXTS = 96`, matching `phx::vm::kMaxCtx`; `PHX_CTX_RECOVERY_MAX_BATCH_ENTRIES = 64`, matching `phx::sched::kDepth`). Safe inside kernel watchdogs and under `gpuLock`.
- **Caller-serialized:** Acquires no internal locks, preserving `PhxBringup`'s strict lock rank hierarchy (`Client -> Gpu -> Telemetry / Rlc / Smu`).

### 3.2 Context Roles & Immunity Contract

| Role | Matching Processes (`phx_ctx_recovery_classify_proc`) | Ban Threshold (Default) | Fail-Closed Behavior |
|---|---|---|---|
| `PHX_CTX_ROLE_COMPOSITOR` | `WindowServer` (basename or full path) | **NEVER banned** (increments `compositor_graces`, stays `WARNED`) | `PHX_SUBMIT_ALLOW_DEGRADED` (display preserved) |
| `PHX_CTX_ROLE_SYSTEM` | `loginwindow`, `CoreDisplay`, `Dock`, `SystemUIServer`, `ControlCenter`, `NotificationCenter`, `kernel_task` | `2x` base (`6` hangs / `10` page faults in 60 s) | `PHX_SUBMIT_REJECT_FAIL_CLOSED` |
| `PHX_CTX_ROLE_COMPUTE_MEDIA` | `VTDecoderXPCService`, `VTEncoderXPCService`, `MTLCompilerService`, `python3`, `llama-cli`, `llama-server`, `ollama`, `com.apple.WebKit.GPU`, `WebContent` | `1x` base (`3` hangs / `5` page faults in 60 s) | `PHX_SUBMIT_REJECT_FAIL_CLOSED` |
| `PHX_CTX_ROLE_APP` | All other processes / default | `1x` base (`3` hangs / `5` page faults in 60 s) | `PHX_SUBMIT_REJECT_FAIL_CLOSED` |

### 3.3 4-Stage Escalation Ladder

```text
  Submission admitted via phx_ctx_recovery_check_submit()
        │
        ├── Fail-closed active?
        │     ├── COMPOSITOR  ──► PHX_SUBMIT_ALLOW_DEGRADED (display alive)
        │     └── Non-comp.   ──► PHX_SUBMIT_REJECT_FAIL_CLOSED (fast-reject)
        │
        ├── Context BANNED?
        │     ├── Cooldown expired & allow_cooldown_unban? ──► Unban -> PHX_SUBMIT_ALLOW
        │     └── Still in cooldown / sticky               ──► PHX_SUBMIT_REJECT_BANNED (EIO / DEVICE_LOST)
        │
        └── Healthy / Warned ──► PHX_SUBMIT_ALLOW ──► Ring Submit
                                                           │
                                             (Watchdog detects hang or GPUVM fault)
                                                           ▼
  [Attribution] phx_ctx_recovery_classify_batch(ring_history, hw_fence)
        ├── seq <= hw_fence                  ──► PHX_BLAME_COMPLETED
        ├── min unfinished seq (& same ctx)  ──► PHX_BLAME_GUILTY  ──► feeds on_event()
        └── other ctxs (e.g., WindowServer)  ──► PHX_BLAME_INNOCENT (credited innocent_drops, NEVER penalized)
                                                           │
                                                           ▼
  [Stage 1] PHX_HANG_EVENT_TIMEOUT / PAGE_FAULT
        ├── Window strikes < threshold (or COMPOSITOR) ──► PHX_RECOVERY_QUEUE_RESET (single-VMID kill / MES queue reset)
        │     ├── PHX_HANG_EVENT_QUEUE_RESET_OK   ──► PHX_RECOVERY_NONE (peer contexts undisturbed)
        │     └── PHX_HANG_EVENT_QUEUE_RESET_FAIL ──► Escalate to Stage 2 / Stage 4
        └── Window strikes >= threshold (non-comp.)    ──► [Stage 3] PHX_RECOVERY_CTX_BAN (+ queue reset)
                                                           │
  [Stage 2] PHX_RECOVERY_SOFT_RESET (ring wedged / Stage 1 failed)
        ├── Soft-reset storm (< limit OR < 2 distinct ctxs) ──► Execute softReset(), replay/notify innocent peers
        └── Soft-reset storm (>= 4 resets in 30 s across >= 2 distinct ctxs)
                                                           ▼
  [Stage 4] PHX_RECOVERY_FAIL_CLOSED
        └── disable_gfxoff = true, disable_native_optin = true, preserve_display = true
```

### 3.4 PID Reuse Hygiene & Overflow Hardening
- Every `phx_ctx_recovery_register()` assigns a monotonic `pid_gen`.
- On process exit / user-client close (`IOAccelPhxNativeClient::clientClose()` / `free()`), calling `phx_ctx_recovery_unregister(ctx_id)` or `phx_ctx_recovery_purge_pid(pid)` zeroes the slot and decrements `active_contexts`/`banned_contexts`, so a newly spawned process reusing the same PID or GPUVM `ctx_id` never inherits prior strikes.
- All counters use saturating `uint32_t`/`uint64_t` arithmetic (`sat_inc_u32`, `sat_mul_u32`, `sat_add_u64`), and sliding-window age checks handle non-monotonic timestamps without unsigned underflow.

---

## 4. Exact Integration Blueprint (Follow-On Patch Plan)

> **Strict invariant reminder:** When implementing the integration patches in subsequent PRs, `kKextBuild` in `src/phxbringup/v2/PhxV2Tables.h:26` **MUST remain `36`**, `src/phxbringup/PhxBringup.cpp` (legacy v1) **MUST NOT be modified**, no `SYSCTL_PROC` handler may return `EAGAIN` (35) (always `EBUSY` (16)), and the Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32` + `RADV_PERFTEST=cswave32` + bounded `NVMTL_ALLOW_NN`) **MUST remain intact**.

### 4.1 `PhxBringup` Kernel Integration (`src/phxbringup/core/sched/` + `v2/`)

1. **Embed `phx_ctx_recovery_t` in `phx::sched::Scheduler`** (`src/phxbringup/core/phx_sched.h`):
   - Add `phx_ctx_recovery_t recovery{};` to `Scheduler` and initialize it in `Scheduler::init()`.
   - Add `volatile uint32_t fctx[kDepth];` to `Queue` alongside `fvmid[kDepth]` and `fpid[kDepth]` (`phx_sched.h:80-82`) and populate `c.fctx[slot] = ctx;` in `Scheduler::submit()` (`sched/submit.cpp:143-145`).
   - Size impact: `sizeof(phx_ctx_recovery_t)` is ~28 KiB static inside `Scheduler` (device singleton, allocated once on heap with `PhxBringup`, zero stack frame impact; K1 `< 1024 B` frame cap unaffected).

2. **Context Lifecycle Wiring in `IOAccelPhxNativeClient`** (`src/phxbringup/v2/PhxNativeClient.cpp`):
   - In `ensureVmid()` (`PhxNativeClient.cpp:128-133`): after `vmid_ = owner_->vmidAlloc()`, classify `procName` via `phx_ctx_recovery_classify_proc(procName)` and call `owner_->sched().registerCtx(vmid_, pid_, role, nowNs)` under `gpuLock`.
   - In `clientClose()` and `free()` (`PhxNativeClient.cpp:81-85, 107-111`): before `owner_->vmidFree(vmid_, ...)`, call `owner_->sched().unregisterCtx(vmid_)` so PID/slot reuse starts clean.

3. **Fast-Reject Admission Gate in `Scheduler::submit()` & `doSubmit()`** (`sched/submit.cpp:70`, `PhxNativeClient.cpp:505-516`):
   - Under `gpuLock` in `Scheduler::submit()`, before reserving ring space or binding VMID:
     ```c
     const phx_submit_verdict_t v = phx_ctx_recovery_check_submit(&recovery, ctx, start);
     if (v == PHX_SUBMIT_REJECT_BANNED || v == PHX_SUBMIT_REJECT_FAIL_CLOSED) {
         phx_os_mutex_unlock(gpuLock);
         return Status::Faulted; /* statusToIor -> kIOReturnError (0xE00002BC) */
     }
     ```
   - In `retireLocked()` (`sched/ring.cpp:170-187`): call `phx_ctx_recovery_note_healthy(&recovery, c.fctx[idx], nowNs)` for each cleanly retired entry.

4. **Guilty/Innocent Attribution & Escalation in `Scheduler::tick()` & `softReset()`** (`sched/watchdog.cpp`, `sched/softreset.cpp`):
   - When `tick()` detects `nowNs - c.lastProgress >= limit`, build a bounded `phx_batch_submission_t batch[kDepth]` from `c.head..c.tail` and call `phx_ctx_recovery_classify_batch(&recovery, batch, n, done, false, &cls)`.
   - Feed `cls.guilty_ctx_id` into `phx_ctx_recovery_on_event(&recovery, cls.guilty_ctx_id, cls.guilty_vmid, PHX_HANG_EVENT_TIMEOUT, nowNs, &dec)`:
     - On `PHX_RECOVERY_QUEUE_RESET` or `PHX_RECOVERY_CTX_BAN`: execute Stage 1 `ops.killWaves(guilty_vmid, false)` (or MES queue-only reset when Stage 1b is enabled). If fence moves on next tick, report `PHX_HANG_EVENT_QUEUE_RESET_OK`.
     - If Stage 1/2 fails to move fence: report `PHX_HANG_EVENT_QUEUE_RESET_FAIL`. On `PHX_RECOVERY_SOFT_RESET`, run `softReset()` (with `credit_innocent_drop = true` on `classify_batch()`).
     - On `PHX_RECOVERY_FAIL_CLOSED`: run `softReset()`, and signal `PhxBringup::pmTick()` to force `gfxoff_.setEnabled(false)` (exposing `debug.phx_ctx_fail_closed = 1` so userspace also drops native opt-in).
   - Call `phx_ctx_recovery_tick(&recovery, nowNs)` once per `watchdogTick()` to expire cooldowns cleanly.

5. **Expose Reset Status via `PHX_AMDGPU_CTX_OP_QUERY_STATE2`** (`PhxNativeClient.cpp:438-440`):
   - Map `phx_ctx_recovery_get_entry()` onto `out.flags` matching `AMDGPU_CTX_QUERY2_FLAGS_*` (bit 0: `RESET`, bit 1: `RESET_IN_PROGRESS`, bit 2: `VRAMLOST`, bit 3: `GUILTY` when `hang_count > 0 || state == BANNED`, bit 4: `RAS_CE` unused) without changing `sizeof(struct phxn_ctx) == 16`.
   - RADV's Darwin winsys then sees `GUILTY` vs. innocent reset accurately and only tears down the offending Vulkan device rather than innocent peers.

6. **Additive Read-Only Telemetry Sysctls** (`PhxBringupService.cpp:1955-2065`, outside `kLiveSysctlNames[61]`):
   - Export `phx_ctx_recovery_stats_t` fields as `CTLFLAG_RD` `debug.phx_ctx_*` oids:
     - `debug.phx_ctx_banned` (`banned_contexts`)
     - `debug.phx_ctx_bans_total` (`ctx_bans`)
     - `debug.phx_ctx_fast_rejects` (`fast_rejected_submits`)
     - `debug.phx_ctx_innocent_saves` (`innocent_context_saves`)
     - `debug.phx_ctx_compositor_graces` (`compositor_graces`)
     - `debug.phx_ctx_fail_closed` (`fail_closed_active`)
   - None of these use `SYSCTL_PROC` with `EAGAIN`; all are plain static int/quad mirrors refreshed in `refreshSysctls()`.

### 4.2 `NVMTLDriver` Userspace Integration (`src/nmplugin/`)

1. **Extend `nvmtl_completion.h` Metal Error Mapping**:
   - Add `NVMTL_CB_METAL_TIMEOUT = 2` (`MTLCommandBufferErrorTimeout`) and `NVMTL_CB_METAL_PAGE_FAULT = 7` (`MTLCommandBufferErrorPageFault`).
   - Add `NVMTL_CB_FAULT_TIMEOUT` and `NVMTL_CB_FAULT_PAGE_FAULT` to `nvmtl_cb_fault`, mapping:
     - `NVMTL_CB_FAULT_LOST` -> `MTLCommandBufferErrorDeviceRemoved` (11) (guilty ban or fatal device loss)
     - `NVMTL_CB_FAULT_TIMEOUT` -> `MTLCommandBufferErrorTimeout` (2) (wait timeout without device ban)
     - `NVMTL_CB_FAULT_PAGE_FAULT` -> `MTLCommandBufferErrorPageFault` (7) (GPUVM page fault)
     - All other faults -> `MTLCommandBufferErrorInternal` (1)
2. **Protect `WindowServer` Against Permanent `g_state = -1` Lockout** (`nvmtl_vk.c:9035-9098`, `NVMTLEventSync.m:768-841`):
   - Mirror `phx_ctx_recovery_t` per process with `phx_ctx_recovery_classify_proc(getprogname())`.
   - For `PHX_CTX_ROLE_COMPOSITOR` (`WindowServer`): if a command buffer fails due to an **innocent** kernel soft reset (confirmed via `QUERY_STATE2` or transient `VK_ERROR_DEVICE_LOST` when `debug.phx_ctx_banned == 0`), complete the affected command buffer with `MTLCommandBufferStatusError` (`MTLCommandBufferErrorTimeout` / `DeviceRemoved`) **without** latching `g_state = -1` permanently; allow a bounded Vulkan device/queue re-init or fallback synthetic error-CB so `-[MTLCommandQueue commandBuffer]` never returns `nil` to CoreDisplay.
   - For non-compositor apps (`APP` / `COMPUTE_MEDIA`): once the kernel bans the context (`kIOReturnError` -> `VK_ERROR_DEVICE_LOST`), complete in-flight and subsequent command buffers immediately with `MTLCommandBufferStatusError` + `MTLCommandBufferErrorDeviceRemoved` without crashing (`abort()`) the host app and without starving `WindowServer`.
3. **Native Compute/Render Async Failure Propagation** (`NVMTLObjects.m:6493-6512`, `nvmtl_native_async.c:1000-1022`):
   - Record native timeout (`NVMTL_PM4_ERR_TRANSPORT`) through `nvmtl_cb_note_fault(&_fault, NVMTL_CB_FAULT_TIMEOUT, ...)` so `-[MTLCommandBuffer error]` carries `MTLCommandBufferErrorTimeout` (or `DeviceRemoved` if kernel returned `kIOReturnError` / banned).
   - If `debug.phx_ctx_fail_closed == 1` or native transport fails `>= 2` times in 30 s, automatically disable the opt-in native compute/render path for that process and route subsequent command buffers back to RADV.

---

## 5. Offline Verification Results

All builds and tests ran strictly offline on CPU with conservative concurrency (`nice -n 15 make -j2`):

| Command / Gate | Result | Notes |
|---|---|---|
| `nice -n 15 make -j2 check-ctx-recovery-compile` | **PASS** | Pure C11 `-std=c11 -Wall -Wextra -Werror -pedantic`, 0 warnings |
| `nice -n 15 make -j2 test-ctx-recovery` | **PASS** | 499 checks, 0 failures, `-fsanitize=address,undefined -fno-sanitize-recover=all` |
| `cc -std=c11 -ffreestanding -Wall -Wextra -Werror -Wframe-larger-than=1024 -pedantic -O2 -c src/common/phx_ctx_recovery.c` | **PASS** | Kernel frame-size cap compliant; zero libc/heap calls (only compiler-emitted `_memcpy` + stack guard) |
| `clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -fsyntax-only` include test | **PASS** | Clean C++17 drop-in for `src/phxbringup/core/` |

### Test Scenarios Covered in `tests/test_ctx_recovery.c`
1. **Role classification & enum string sanity:** Basename & full-path `WindowServer` -> `COMPOSITOR`, system daemons -> `SYSTEM`, compute/media workers (`python3`, `llama-cli`, `VTDecoderXPCService`, `com.apple.WebKit.GPU`) -> `COMPUTE_MEDIA`, generic apps -> `APP`.
2. **Single app hang -> Stage 1 queue reset succeeds:** 1st strike enters `WARNED` (not banned), `WindowServer` stays `HEALTHY`, healthy completion resets `consecutive_hangs`, window expiration heals `WARNED -> HEALTHY`.
3. **Repeat offending app (3 hangs in 60 s window):** 3rd strike transitions app to `BANNED` (`PHX_RECOVERY_CTX_BAN`); 5 subsequent submits fast-rejected (`PHX_SUBMIT_REJECT_BANNED`); `WindowServer` and peer compute app remain `PHX_SUBMIT_ALLOW`.
4. **Compositor immunity & system daemon multiplier:** 10 consecutive hangs + 10 page faults on `WindowServer` never ban it (`compositor_graces` incremented, submits stay `PHX_SUBMIT_ALLOW`); `PHX_CTX_ROLE_SYSTEM` enforces `2x` ban threshold (6 hangs).
5. **Guilty vs. innocent batch attribution:** Queue snapshot with `WindowServer` frames queued behind a wedged app shader blames only the oldest unfinished submission (and same-context follow-ups), credits `WindowServer` with `innocent_drops` and `compositor_innocent_count`, and handles unsorted input and all-completed batches cleanly.
6. **Cooldown expiry, sticky-ban mode & PID reuse hygiene:** Verifies exact boundary unban at `cooldown_until_ns`, lifetime counter preservation, sticky ban (`allow_cooldown_unban = false`), and `phx_ctx_recovery_purge_pid()` giving a reused PID/ctx_id a fresh `pid_gen` and clean slate.
7. **GPUVM page-fault escalation:** 5 page faults within 60 s escalate from `QUEUE_RESET` to `CTX_BAN`.
8. **Soft-reset storm -> Stage 4 `PHX_RECOVERY_FAIL_CLOSED`:** Confirms 4 soft resets from a *single* context do not trip a multi-context storm, while a 2nd independent context tripping a soft reset inside the 30 s storm window activates `PHX_RECOVERY_FAIL_CLOSED` (`disable_gfxoff = true`, `disable_native_optin = true`, `preserve_display = true`), rejects non-compositor apps (`PHX_SUBMIT_REJECT_FAIL_CLOSED`), allows `WindowServer` in degraded mode (`PHX_SUBMIT_ALLOW_DEGRADED`), and cleanly recovers on `phx_ctx_recovery_clear_fail_closed()`.
9. **Table exhaustion, NULL/invalid inputs & overflow/ring-wrap safety:** Fills all 96 slots, rejects duplicates and 97th slot (`PHX_CTX_REC_ERR_FULL`), verifies `UINT64_MAX - 10` saturating cooldown arithmetic, backwards timestamps without unsigned underflow, and 40-event ring buffer wraparound.

---

## 6. Future Hardware Acceptance Test Plan (Owner-Approved Only)

> **DO NOT EXECUTE WITHOUT EXPLICIT OWNER APPROVAL.** Keep Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST=cswave32`, bounded `NVMTL_ALLOW_NN`), `kKextBuild = 36`, and `phxdebug=1` intact during all future hardware validation.

1. **Wave32 / MPS Compute Isolation Trial:**
   - Run a bounded synthetic infinite-loop Wave32 compute shader in a dedicated test process (`test_hang_probe`) while `WindowServer` renders a 120 Hz desktop animation.
   - Verify: Stage 1 `SQ_CMD` single-VMID kill frees the compute queue within `1 * phx_hang_ms`, `WindowServer` drops 0 frames, `debug.phx_ctx_bans_total == 0` after 1 strike, and after 3 strikes within 60 s `test_hang_probe` is banned (`debug.phx_ctx_banned == 1`) and fast-rejected (`debug.phx_ctx_fast_rejects > 0`) while `WindowServer` continues uninterrupted.
   - Confirm `NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST=cswave32` remain enforced and MPS/NN workloads on unaffected processes still complete cleanly.
2. **WebGPU / Browser Hang Isolation Trial:**
   - Trigger an adversarial WebGPU fragment/compute shader timeout inside `com.apple.WebKit.GPU` (classified as `PHX_CTX_ROLE_COMPUTE_MEDIA`) while video playback (VCN 4.0.2) and desktop composition run concurrently.
   - Verify: WebGPU receives `MTLCommandBufferStatusError` (`Timeout` -> `DeviceRemoved` after ban), browser tab loses WebGPU device gracefully without crashing macOS or restarting `WindowServer`, and exiting/reloading the GPU process cleanly purges the PID so a fresh tab gets GPU access immediately.
3. **Innocent WindowServer Attribution Under Forced Soft Reset:**
   - Queue a wedged GFX IB from `test_hang_probe` immediately followed by a `WindowServer` composite frame.
   - Verify: `PHXN_SEL_DBG_FAULT` names `test_hang_probe`, `debug.phx_ctx_innocent_saves >= 1`, `WindowServer` receives 0 hang strikes, `SurfaceShare` keeps the last `Presented` frame visible on screen during reset, and `WindowServer` resumes rendering on the next VBL.
4. **Soft-Reset Storm Fail-Closed Verification:**
   - Inject soft-reset failures across 2 independent test processes within 30 s.
   - Verify: `debug.phx_ctx_fail_closed` flips `0 -> 1`, `debug.phx_gfxoff_state` returns to `0` (GFX powered), native opt-in disables cleanly, non-compositor test apps fail closed, and `WindowServer` keeps the display interactive.
