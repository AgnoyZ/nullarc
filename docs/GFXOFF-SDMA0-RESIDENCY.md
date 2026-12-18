# SDMA0 Unhalt & GFXOFF Idle Power Residency Audit (Item #123)

Offline audit, kernel/shell hardening, and staged live-acceptance plan for
opt-in GFXOFF idle power residency on the Wave 3 in-kernel boot stack
(`PhxBringup` v2, `kKextBuild = 36`, no `phxdebug=1`).

> **Scope & Safety:** All changes in this branch are **100% offline** and
> **default fail-closed (`0`)**. No live EFI, AuxKC, NVRAM, SIP, LaunchDaemon,
> or `debug.phx_gfxoff` sysctl was mutated on the host, and no live GPU
> workload was dispatched.

---

## 1. Live Host Read-Only Baseline (Wave 3 In-Kernel Boot)

Captured read-only on `2026-12-18` against the running Wave 3 stack:

- `kern.bootargs`: `phx780m=1 phx_uma_vram=2` (**no `phxdebug=1`**)
- `ioreg -r -c PhxBringup -d 1`: `phx-build = 36`, `phx-boot-state = 2`
  (selector 128 in-kernel bootstrap complete), `phx-vcn-gpuvm-faults = 0`
- PM / clock gating: `debug.phx_pm_mode = 1`, `debug.phx_pm_cg = 1`,
  `debug.phx_pm_state = 1`, `debug.phx_pm_dpm_min = 800`,
  `debug.phx_pm_dpm_max = 2700`, `debug.phx_pm_gfxclk = 800`
- GFXOFF: `debug.phx_gfxoff = 0`, `debug.phx_gfxoff_ms = 500`,
  `debug.phx_gfxoff_state = 0`, `debug.phx_gfxoff_entries = 0`,
  `debug.phx_gfxoff_errors = 0`, `debug.phx_gfxoff_sdma_ok = -1` (unsampled)
- Fault counters: `phx_pm_errors = 0`, `phx_hang_kills = 0`,
  `phx_soft_resets = 0`, `phx_uma_vram_faults = 0`, `phxfb_zc_faults = 0`

---

## 2. Wave 3 SDMA0 Halt-State Audit

1. **Where SDMA0 stays halted:**
   - `src/phxbringup/core/ip/sdma6.cpp` is an intentionally inert stub (no
     copy queues, doorbells, IH, or teardown).
   - `src/phxbringup/core/ip/mes11_bootstrap.cpp` (`MesBootstrap::sdmaUnhalt()`,
     lines 349–366) implements the exact 3-register unhalt sequence with
     readback verification and fail-closed re-halt, gated strictly behind
     `kBootFlagUnhaltSdma` (`PHXN_BOOT_F_UNHALT_SDMA = 0x1`).
   - `tools/phxctl/phx_boot_bringup.c` exposes `boot --sdma`, but the default
     Wave 3 startup path (`tools/phx_v2_startup.py`) does **not** pass
     `--sdma`, so SDMA0 remains halted (`SDMA0_F32_CNTL.HALT = 1`) after boot.
2. **Why `phx-power-tune.sh` could not unhalt SDMA0 on Wave 3 without `phxdebug=1`:**
   - Previously, `run_gfxoff_optin()` called `phxctl wreg` (selector 108,
     `doDbgWriteReg`), which is gated behind `phxdebug=1`.
   - On Wave 3 in-kernel boot (`phxdebug=1` removed from `boot-args`),
     `phxctl wreg` is unavailable.
3. **Fix (Item #123):**
   - Added `Gfxoff::unhaltSdma()` in `src/phxbringup/core/ip/gfxoff.{h,cpp}`,
     exposed as opt-in sysctl `debug.phx_gfxoff_sdma_unhalt` (default `0`).
   - On a `0 -> 1` transition when the GPU is ready:
     1. Wakes GFX if currently parked (`powerUpLocked()`).
     2. Verifies `GRBM_STATUS` (`0x2004`) is neither `0` nor `0xFFFFFFFF`.
     3. Reads `SDMA0_F32_CNTL` (`0xF89A`), `SDMA0_CNTL` (`0x127C`), and
        `SDMA0_RLC_CGCG_CTRL` (`0x12BC`); refuses `0xFFFFFFFF`.
     4. If not already unhalted + CGCG-ready, clears `HALT` (bit 0), sets
        `SDMA0_CNTL` bit 28, sets `CGCG_INT_ENABLE` (bit 1), and reads all
        three back.
     5. On any readback mismatch, restores `HALT` and original `CNTL`/`CGCG`
        registers, latches `Faulted`, resets `debug.phx_gfxoff_sdma_unhalt = 0`,
        and records the refusal (`SdmaHalted` or `SdmaCgcgNotReady`).
   - If selector 128 (`boot --sdma`) already unhalted and verified SDMA0 at
     boot, `PhxBringup::bootBringup()` immediately reflects `sdma_ok = 1`.
   - `tools/phx-power-tune/phx-power-tune.sh` (and
     `tools/launchd/phx-power-tune.sh`) now uses `debug.phx_gfxoff_sdma_unhalt`
     when present (and `phxctl` is absent), falling back to `phxctl` on legacy
     builds.

---

## 3. GFXOFF MMIO-Safety Audit Matrix

Every MMIO / doorbell path in `src/phxbringup/{core,v2}` was audited against
the **no GC MMIO while GFXOFF is parked** invariant:

| Path | Register Domain | Guard Before Item #123 | Status / Action |
|---|---|---|---|
| `doSubmit` (selector 7) | GC ring / VMID bind / HDP / doorbell | `GfxoffGuard` | Verified OK |
| `doReadRegs` (selector 2) | BAR0/BAR5 MMIO | `GfxoffGuard` | Verified OK |
| `doDbgWriteReg` / `doDbgSmu` / `doDbgDoorbell` | BAR0/BAR5 / SMU / BAR2 | `GfxoffGuard` | Verified OK |
| `doBootBringup` (selector 128) | GC / MES / GART / doorbell | `GfxoffGuard` | Verified OK |
| `FwStageHw::smuSend` (selector 129) | MP1 SMU mailbox | `GfxoffGuard` | Verified OK |
| `adoptQueue` / `vmidFree` / `revokeWindow` | GC / GCVM TLB (`0x291C`/`0x292E`) | `GfxoffGuard` | Verified OK |
| VCN power up / power down | SMU + VCN DPG | `GfxoffGuard` + `vcn_.powerRef()` | Verified OK |
| `pmTick` -> `smu13Tick` -> `cgPolicy` | GC `kCgRegs[6]` (`0xEC48`..`0x12BC`) | `smu13SetGfxParked(parked())` | Verified OK |
| `pmTick` -> `smu13Tick` telemetry (`TransferTableSmu2Dram`) | MP1 mailbox + VRAM page | Non-GC (MP1 stays active) | Verified OK |
| `SMCPhxSensor` reads | SMN / MP1 | Non-GC | Verified OK |
| DCN zero-copy flip (`PhxAccel` / `PhxSurfaceShare`) | DCN HUBP / MMHUB ENG16 | Separate power domain; registry-only in v2 | Verified OK |
| `watchdogTick` (`Scheduler::tick`) | VRAM fence poll only; GC only on hang | No GC MMIO while idle | Verified OK |
| **`doGemVa` (MAP / UNMAP)** | **GCVM TLB flush (`0x291C`/`0x292E`)** | **MISSING!** (`mapSys`/`mapUma`/`mapSharedRange`/`unmapRange`) | **FIXED:** `GfxoffGuard` taken before `BoTable::lock()` |
| **`doBoFree` (selector 4)** | **GCVM TLB flush on mapped BO unmap** | **MISSING!** | **FIXED:** `GfxoffGuard` taken before `BoTable::lock()` |
| **`doSurfShare` `PHXN_SS_OP_RELEASE`** | **GCVM TLB flush on mapped shared BO** | **MISSING!** | **FIXED:** `GfxoffGuard` taken before `BoTable::lock()` |
| **`schedKillWaves` / `schedSoftReset`** | **GC RLC safe mode + `SQ_CMD`** | `GfxoffGuard` only (re-allowed GFXOFF after return!) | **FIXED:** immediately latches `debug.phx_gfxoff=0` and calls `Gfxoff::faultDisable()` |

> **Lock-rank note:** `Gfxoff::lock_` and `BoTable::lock_` are both
> `PHX_OS_RANK_CLIENT`. Because `PhxBringup::mapSys`/`mapUma`/`mapSharedRange`/
> `unmapRange` are invoked *while holding* `BoTable::lock_`, `GfxoffGuard` is
> acquired **outside** `BoTable::lock_` at the client-selector boundaries
> (`doGemVa`, `doBoFree`, `PHXN_SS_OP_RELEASE`). Note `BoTable::closeAll()` in
> `clientClose()`/`free()` is safe without an extra guard because `vmidFree()`
> and `table_.setVmid(0)` run immediately beforehand.

---

## 4. Telemetry & Fail-Closed Guarantees

- **IORegistry properties** (published on `PhxBringup` only when values change):
  - `phx-gfxoff-enabled` (bool)
  - `phx-gfxoff-entries` (uint32)
  - `phx-sdma0-halted` (int32: `-1` unsampled, `0` unhalted, `1` halted)
- **Sysctls:** Existing 15 `debug.phx_gfxoff*` rows preserved unchanged;
  1 additive row `debug.phx_gfxoff_sdma_unhalt` (RW, default `0`).
  - `debug.phx_gfxoff_reason = 7` (`Refusal::FaultDisabled`) is preserved after
    a fault-triggered disable until the operator explicitly re-enables
    `debug.phx_gfxoff = 1`.
  - No `SYSCTL_PROC` handlers were added (variable-backed only; zero `EAGAIN`
    spin risk).
  - `kKextBuild` remains `36` (`src/phxbringup/v2/PhxV2Tables.h`).
- **SMU 13.0.4 hardware residency counters:** The repository has no verified
  `smu_v13_0_4_ppsmc.h` opcode citation for `GetGfxOffResidency` /
  `GetGfxOffCount` (following the strict rule established in `smu13.cpp` for
  unverified opcodes, no guessed mailbox ID is sent). Residency is tracked via
  controller `entries`/`wakes`/`state` (`State::Allowed = 2`) and measured as
  percentage of `state == 2` samples in `tools/verify-gfxoff-soak.sh`.
- **Persistent opt-in (`phx-power-tune.sh`):**
  - Default `PHX_GFXOFF=0` and `PHX_SDMA_UNHALT=0`.
  - Accepts `PM_GFXOFF` as an alias for `PHX_GFXOFF` in
    `/Library/Preferences/local.nullarc.phx-power-tune.conf`.
  - Independent kill switches: `/Users/Shared/gpu/phxpm-off`,
    `/Users/Shared/gpu/phxsdma-off`, `/Users/Shared/gpu/phxgfxoff-off`.
  - Crash-loop guard: `/var/db/phxgfxoff.pending` written before any
    SDMA0/GFXOFF write and removed only after 60 s healthy settle with 0 faults
    and stable WindowServer PID.

---

## 5. Staged Live Acceptance Procedure (Owner Approval Required)

1. **Offline verification (completed):**
   ```sh
   nice -n 15 make -j2 test-gfxoff-sdma0
   nice -n 15 make -j2 test-core
   nice -n 15 make -j2 kext-v2-compile KERNEL_SDK=/path/to/MacKernelSDK
   nice -n 15 make -j2 kext-v2-bundle KERNEL_SDK=/path/to/MacKernelSDK
   nice -n 15 python3 -B tests/test_sip_and_gfxoff_soak.py -v
   ```
2. **Stage & deploy `PhxBringup.kext` (build 36)** using the standard AuxKC
   rebuild and rollback workflow (keep USB EFI + previous AuxKC backup).
3. **Read-only post-boot check:** confirm `phx-build = 36`,
   `phx-boot-state = 2`, `phx-gfxoff-enabled = No`, `phx-sdma0-halted = -1`
   (or `0` if booted with `--sdma`), and all 5 fault counters = `0`.
4. **Dry-run the soak script:**
   ```sh
   tools/verify-gfxoff-soak.sh --dry-run --with-mix --unhalt-sdma
   ```
5. **Short live soak (owner-approved window):**
   ```sh
   sudo tools/verify-gfxoff-soak.sh --live \
     --baseline-sec 20 --idle-sec 60 --with-mix --mix-sec 60 \
     --unhalt-sdma
   ```
   Confirm `summary.json` shows `"pass": true`, `entries_delta > 0`,
   `idle_residency_pct > 0`, `faults_zero: true`, `windowserver_pid_stable: true`,
   and inspect `delta_idle_minus_off` for `socket_mw`, `apu_mw`, `gfx_temp_cc`.
6. **Optional persistent opt-in** (only after passing soak & 30-min
   `tools/power/phx_gfxoff_soak.sh --live --duration 1800 --with-mix`):
   Set `PHX_SDMA_UNHALT=1` and `PHX_GFXOFF=1` in
   `/Library/Preferences/local.nullarc.phx-power-tune.conf`.
7. **Immediate rollback:**
   ```sh
   sudo sh -c 'touch /Users/Shared/gpu/phxgfxoff-off /Users/Shared/gpu/phxsdma-off; sysctl -w debug.phx_gfxoff=0; sysctl -w debug.phx_gfxoff_sdma_unhalt=0'
   ```
