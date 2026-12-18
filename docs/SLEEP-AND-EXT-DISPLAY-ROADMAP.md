# NullArc Laptop Last-Mile Roadmap: Sleep/Wake (S0ix/S3/S4) & External Display (DCN 3.1.4 HDMI 2.1 + USB-C DP / USB4)

> **Scope (Item 129)**: Read-only architectural audit, host ACPI/IOReg/PCIe topology verification, and phased engineering blueprint for:
> 1. **System Sleep & Wake** (S0ix / S3 / S4) on AMD Phoenix / Hawk Point (Radeon 780M, `gfx1103`, SMU 13.0.4, DCN 3.1.4, VCN 4.0.2, MES 11.0) running macOS 26 Tahoe (`x86_64`), and
> 2. **External Display** (DCN 3.1.4 HDMI 2.1 + USB-C DisplayPort Alt-Mode / USB4 DPIA) with multi-head `IOFramebuffer` + `PhxAGDC` isolation.
>
> **Safety & Provenance**: All host observations in this document were collected with read-only probes (`tools/audit_sleep_display_topo.py`, `ioreg`, `pmset -g`, `sysctl`) with zero mutations to EFI, kexts, ACPI, NVRAM, runtime sysctls, display modes, or GPU queues. All PII (serials, SMBIOS UUIDs, MACs, usernames, private paths) is strictly excluded.

---

## 1. Host Baseline & Topology Findings (ThinkBook 16 G6+ AHP, Sanitized)

Captured via `python3 -B tools/audit_sleep_display_topo.py --format markdown` on the reference laptop:

- **CPU / APU**: `AMD Ryzen 7 8845H w/ Radeon 780M Graphics` (16 logical CPUs, 32 GiB RAM; Hawk Point / Phoenix refresh, PCI GPU `0x1002:0x1900`, 4096 MiB UMA carve-out, 256 MiB BAR0 aperture).
- **OS**: macOS `26.7.2` (`25G332`), `PhxBringup` build `36` (stage `V2`), `PhxAMDFB` single built-in eDP head (`2560x1600 @ 120 Hz`, pixel clock `552.9216 MHz`, `hTotal=2720`, `vTotal=1694`, DRR `altVTotal=3388` for 60 Hz, `DISPCLK=640 MHz`, `DPPCLK=640 MHz`), `PhxAGDC` active (`debug.phxagdc=1`), `SMCPhxSensor` active (`debug.phx_smc_enabled=1`, `debug.phx_smc_root_bound=1`).
- **Power policy (`pmset` & `IOPMrootDomain`)**:
  - `IOSleepSupported=True`, `SleepDisabled=False`, `AppleClamshellCausesSleep=True`.
  - `hibernatemode=0`, `standby=0`, `sleep=0`, `displaysleep=0` (sleep currently held by userspace/USB assertions and `hibernatemode=0`).
  - `debug.phx_gfxoff=0` (opt-in idle GFXOFF remains off by default; `debug.phx_pm_mode=1`, `debug.phx_pm_cg=1`, `debug.phx_pm_dpm_min=800`, `debug.phx_pm_dpm_max=2700`).
  - `debug.phx_pm_didwake=1`, `debug.phx_pm_didwake_duplicate=1`, `debug.phx_pm_willsleep=0` (confirming IOKit delivers an initial `setPowerState(1)` on registration that `PhxBringup` deduplicates cleanly).
- **ACPI Power & Wake Topology (`IOACPIPlane` / `AppleACPIPlatformExpert`)**:
  - macOS 26 does not expose raw `ACPI Tables` (`FACP`/`DSDT`/`SSDT`) to unprivileged `ioreg` readers (`acpi_tables_exposed_unprivileged=false`). Offline FADT/DSDT inspection (via OpenCore `SysReport` or `acpidump` on Linux) is still required to confirm `FADT.flags` bit 21 (`LOW_POWER_S0_IDLE_CAPABLE`) vs `_S3_` / `XS3_` on a given BIOS version, though Phoenix laptops universally ship S0ix-only (`XS3_` / `_S3_` disabled in firmware, as tracked in `KNOWN_ISSUES.md:68`).
  - **17 ACPI wake sources (`_PRW` / `acpi-wake-*`)** are live in `IOACPIPlane`:
    - Fixed/buttons/RTC: `_SB/PWRB` (`PNP0C0C`, `wake_type=1`), `_SB/PCI0/LPC0/RTC` (`PNP0B00`, `wake_type=4`), plus `_SB/PCI0/LPC0/LID0` (`PNP0C0D`, `_STA=15`) and `_SB/SLPB` (`PNP0C0E`, `_STA=11`).
    - PCIe / USB / USB4 GPEs: `GPP0/GPP1/GPP8` (`GPE 8`), `GPP2` (`GPE 15`), `GPP5` (`GPE 2`), `GP12/SWUS` (`GPE 26`), `GP17/XHC0` & `XHC1` (`GPE 25`), `GP19/XHC2..4` & `NHI1` (`GPE 26`), plus `LAN`/`WLAN` (`wake_type=2`).
  - **AMD GPIO & PMC/PEP**:
    - `_SB/GPIO` (`AMDI0030`, `_STA=15`) is present.
    - `_SB/PPKG` (`AMDI0052`, `_STA=15`, AMD PMF/platform package) is present.
    - **No `AMDI0005` / `AMDI0006` / `AMDI0007` (AMD PMC) or `PNP0D80` node** is visible in `IOACPIPlane` under macOS; XNU (`AppleACPIPlatform`) has no native AMD S0ix PMC/LPS0 `_DSM` driver.
- **GPU, Display & USB4 PCIe Topology**:

| Root Bridge | Node | PCI ID | Class | Attached macOS Drivers | Role |
|---|---|---|---|---|---|
| `GP17` (`0x1022:0x14eb`) | `VGA` | `0x1002:0x1900` | `0x030000` (VGA) | `PhxBringup`, `AMDSupport`, `PhxAMDFB`, `NMXAccel`, `PhxDeviceControl` | Radeon 780M iGPU + DCN 3.1.4 |
| `GP17` | `HDAU` | `0x1002:0x1640` | `0x040300` (HDA) | *(none)* | HDMI / DP audio endpoint |
| `GP17` | `PSP` | `0x1022:0x15c7` | `0x108000` (Crypto) | *(none)* | Platform Security Processor |
| `GP17` | `XHC0` / `XHC1` | `0x1022:0x15b9` / `0x15ba` | `0x0c0330` (xHCI) | `AppleUSBXHCIPCI` | USB3 controllers |
| `GP17` | `HDEF` (`AZAL`) | `0x1022:0x15e3` | `0x040300` (HDA) | `AppleHDAController` | Analog audio |
| `GP19` (`0x1022:0x14eb`) | `XHC3` / `XHC4` | `0x1022:0x15c0` / `0x15c1` | `0x0c0330` (xHCI) | `AppleUSBXHCIPCI` | USB4 tunnelled USB3 hosts |
| `GP19` | `NHI1` | `0x1022:0x1669` | `0x0c0340` (USB4 NHI) | *(none)* | **USB4 / DP-Alt-Mode / DPIA router** |
| `_SB/UBTC` | `UBTC` | `USBC000` / `PNP0CA0` | ACPI UCSI | *(no UCSI driver)* | 2 Type-C connectors (`CR01`, `CR02`) |
| `GP17/VGA` | `LCD` | ACPI `_ADR=0x110` | ACPI Display | *(eDP only in ACPI)* | Internal eDP panel |

---

## 2. Part A — Sleep & Wake Audit (S0ix / S3 / S4)

### 2.1 Current Codebase Inventory (`file:line`)

A substantial portion of the **software PM scaffolding** is already implemented and offline-tested in `PhxBringup` v2 and `PhxAccel`, while the **hardware suspend/resume silicon paths** in the IP blocks remain largely stubs:

1. **Admission Gate & Power State Machine (`PhxBringup` v2)**:
   - `src/phxbringup/core/pm_gate.h:34-174` — Counted admission gate (`PmGate::enter()`, `try_enter()`, `suspend_begin(timeout_ns)`, `resume_complete()`). Prevents timers/watchdog from blocking sleep while draining in-flight user-client submissions.
   - `src/phxbringup/core/power_transition.h:35-119` — Pure 5-way classifier (`AcceptSleep`, `DrainTimeout`, `ResumeDevice`, `DuplicateSleep`, `DuplicateWake`) and 3-stage state machine (`Awake`, `Asleep`, `ResumeFailed`).
   - `src/phxbringup/core/power_notify.h:49-124` — Always-on monotonic counter/tick recorder (`mach_continuous_time` + `mach_absolute_time`) for `WillSleep` / `DidWake` delivery verification.
   - `src/phxbringup/v2/PhxBringupService.cpp:510-638` — Production `setPowerState(ordinal, whichDevice)`:
     - On `AcceptSleep` (`:532-563`): drains `pmGate_` (2 s budget), wakes GFXOFF (`gfxoff_.shutdown()`, `:542`), updates `smu13SetGfxParked`, fails in-flight surfaces while keeping `Presented` (`surfaces_.deviceSlept(&fenced)`, `:546`), powers down VCN (`vcn_.suspendAll()`, `:549`), walks the 7-block IP DAG in reverse (`ipDev_.suspendAll()`, `:550`), mirrors high-UMA slots to wired system memory (`s4_.save()`, `:551`), and latches `sleeping_ = true`.
     - On `ResumeDevice` (`:577-620`): restores high-UMA (`s4_.restore()`, `:581`), calls `ipDev_.resumeAll()` (`:586`), calls `surfaces_.deviceWoke()` (`:595`), clears `vcn_.resumeAll()` (`:598`, leaving pre-sleep contexts faulted so next create re-runs DPG boot), and reopens `pmGate_` **only** if `suspendOk && saveOk && restoreOk && resumeOk`.
   - Legacy `src/phxbringup/PhxBringup.cpp:429-438` only toggles `isSleeping` and logs (v1 shell; superseded by v2 build 36).

2. **High-UMA Carve-Out Save/Restore (`S4SaveRestore`)**:
   - `src/phxbringup/core/mm/s4_save_restore.h:28-93`, `src/phxbringup/core/mm/s4_save_restore.cpp:192-338` — Copies live high-UMA carve-out slots (up to `2048 MiB` cap) in 2 MiB WC chunks into `PHX_OS_MEM_SYS_PAGES` on `save()`, writes them back with cache flush on `restore()`, and fails closed (`pool_->tripFault()` + `Space::revokePhys()` in `src/phxbringup/core/vm/gpuvm.cpp:265-284`) on any error.

3. **IP Block DAG (`src/phxbringup/core/ip/`) — Current Hardware Gaps**:
   - `ip_table.cpp:16-28,147-161` defines the 7-block Kahn topological order:
     - **Suspend (reverse)**: `gfx11` → `sdma6` → `mes11` → `vcn4` → `dcn314` → `psp13` → `smu13`.
     - **Resume (forward)**: `smu13` → `psp13` → `dcn314` → `vcn4` → `mes11` → `sdma6` → `gfx11`.
   - **Critical finding — 5 of 7 IP blocks have no-op hardware `suspend`/`resume`**:
     - `gfx11.cpp:36-37`: `suspend()` and `resume()` return `Status::Ok` immediately — no ring drain/unmap, no CP halt, no RLC/GART/VMID teardown or restore.
     - `mes11.cpp:27-28`: only flips `ready = false/true` — no `MES_REMOVE_QUEUE`, no `MES_SUSPEND`, no `mes11_bootstrap` replay on resume.
     - `sdma6.cpp:19-20`: no-op stub (SDMA0 remains halted by default).
     - `dcn314.cpp:19-20`: life-cycle boolean wrapper only (`on = false/true`).
     - `psp13.cpp:33-34`: `suspend()` clears `tosUp`, `resume()` only polls `C2PMSG_64` — does **not** reload PSP TOC/TMR or the 17 IP firmware blobs (`fw_stage_bootstrap.cpp:11-29`), nor does it allow re-running `FwStageBootstrap` / `MesBootstrap` because both are **strictly boot-latched one-shot** (`fw_stage_bootstrap.h:134`, `mes11_bootstrap.h:26-27,161`).
     - `vcn4.cpp:36-49` & `core/vcn/vcn_device.cpp:1527-1555`: **Real hardware teardown exists** — `vcn_.suspendAll()` fails all live contexts, calls `backend_->powerDown()` (DPG stop + `PowerDownVcn` SMU msg `0x06`), and marks VCN unprogrammed; `resumeAll()` re-enables lazy re-boot on next context create.
     - `smu13.cpp:400-414`: restores PMFW clock range (`dpmMin..dpmMax`) and clears CG overrides on `suspend()`, sets `s.resync = true` on `resume()` so the driver table DRAM address (`0x0D`/`0x0E`) is re-sent — **missing** `PrepareMp1ForUnload` / `Mode2Reset` / S0ix notification (`SetGfxOff` / `NotifyS0ix`).
   - **GPUVM Hardware VMIDs (`core/vm/gpuvm.cpp:339-391`, `core/vm/tlb.cpp:28-40`)**:
     - Page-table chunks live in contiguous wired system RAM (`PHX_OS_MEM_CONTIG`), so they survive S3/S0ix RAM self-refresh and S4 hibernation images.
     - **Gap**: `VmidLender` caches `hw[0..7]` and `Space::hw` across sleep, assuming `GCVM_CONTEXT8..15_PAGE_TABLE_BASE_ADDR` registers retain their values. After any GFX power-down or S3/S4 cold wake, those MMIO registers reset to `0`, so `VmidLender` **must** invalidate all cached `hw` bindings on suspend/resume (`vmidProgram()` + `tlbFlush()` before next submit).

4. **Display / Backlight (`PhxAMDFB` in `src/phxaccel/`)**:
   - `src/phxaccel/accel/phxfb.cpp:4236-4273` (`setPowerState`) & `:3086-3119` (`displayPower`):
     - Properly holds & drains the async zero-copy worker (`phxAccelIopAsyncHoldAll/DrainAll`), marks `fDisplayAsleep`, disables HW cursor (`curDisableOwned()`), returns HUBP0 to boot `HOME` (`zcHomeLocked(true, kHomeReasonSleep)`), and blanks backlight via `phx::backlight::PowerState` (`phx_backlight_power.h:152-171`) without overwriting `userBrightness`.
     - **Gap**: Neither `displayPower(false)` nor `setPowerState(0)` powers down the eDP link (`DIG0`/`PHY A`/TCON VDD via DMCUB or `PWRSEQ0` `PANEL_PWRSEQ_CNTL`) or reprograms DCN OTG0/HUBP0/DMCUB on wake. If firmware does not re-POST the eDP panel on S3/S4 resume (or if S0ix power-gates DCN), the panel stays black after `setPowerState(1)`.
   - `src/smcphx/SMCPhxSensor.cpp:175-293`:
     - Read-only SMN (`0x60`/`0x64` on `0:0:0`) + RAPL `rdmsr_carefully()` timer on `IOWorkLoop`. **Gap**: `SMCPhxSensor` does **not** register with IOKit PM (`PMinit`/`registerPowerDriver`), so its 1 s `IOTimerEventSource` can race PCI root-complex suspend/resume and read `0xFFFFFFFF` during transition; adding a simple PM gate to pause `timer_` across sleep eliminates noisy SMN error increments and PCI config-space races.

---

### 2.2 Platform Reality: S0ix vs S3 vs S4 on Phoenix + macOS 26

| Sleep Mode | Firmware Support on Phoenix Laptops | XNU / macOS 26 Support | Primary Technical Blocker | Viability |
|---|---|---|---|---|
| **Display Sleep + GPU Idle (`GFXOFF`)** | Native (`PWRSEQ0` PWM + `AllowGfxOff` SMU `0x05`) | Native (`IODisplayWrangler` / `kIOPowerAttribute`) | Default boot keeps `debug.phx_gfxoff=0` & SDMA0 halted (`KI-03`); eDP DPMS/TCON power-off needs DMCUB or link-off sequence | **Immediate (Milestone M1)** |
| **DarkWake / Shallow Idle (S0ix-lite)** | BIOS exposes `LowPowerS0IdleCapable` (S0ix) and disables `_S3_` (`XS3_`) | **XNU has NO AMD S0ix PMC (`AMDI0005/06/07`) or ACPI LPS0 `_DSM` driver.** Without PMC `OS_HINT`, SoC stays in S0 active (never enters deep hardware `S0i3`). | Even if macOS enters pseudo-DarkWake, CPU/FCH power stays ~4–8 W unless an AMD PMC kext sends `SMU_MSG_OS_HINT` (`0x1`) + LPS0 `_DSM` transitions | **Medium-term (Milestone M2 — requires dedicated PMC/LPS0 research)** |
| **Legacy ACPI S3 (`_S3_`)** | Disabled on almost all Phoenix laptops (`XS3_` in DSDT); BIOS UEFI SMM may lack S3 resume path | Native in `AppleACPIPlatform` (if `_S3_` exists) | Re-enabling `_S3_` via ACPI rename on an S0ix-only Phoenix BIOS typically hangs/reboots on resume because AGESA SMM/PSP lacks S3 context restore | **Hardware-dependent / Unsupported on ThinkBook 16 G6+ AHP** |
| **ACPI S4 Hibernation (`hibernatemode=25`)** | Standard ACPI S4 (`_S4_` present in BIOS; cold boot + XNU `boot.efi` image restore) | Native in XNU (`IOHibernateSystemSleep`), requires `OpenCore` NVRAM/RTC quirks + `hibernatemode=25` | Full cold GPU/DCN/PSP/MES/VCN/VMID re-initialization on wake (`PhxBringup` build-36 in-kernel re-init + `S4SaveRestore` + DCN eDP re-adopt) | **Highest-probability true low-power sleep (Milestone M3)** |

---

### 2.3 Linux `amdgpu` Phoenix Suspend/Resume Comparison Matrix

Reference: Linux 6.12–6.17 `amdgpu_device_suspend()` / `amdgpu_device_resume()`, `soc21.c`, `smu_v13_0_4_ppt.c`, `dcn314_hwseq.c`, `vcn_v4_0.c`, `mes_v11_0.c`, `gmc_v11_0.c`.

| Phase | Subsystem | Linux `amdgpu` Phoenix Sequence | NullArc Current State | Gap / Required Engineering Work |
|---|---|---|---|---|
| **Suspend 1** | Admission & Surfaces | `drm_atomic_helper_suspend()`, freeze user queues & scheduler | `PmGate::suspend_begin(2s)` + `surfaces_.deviceSlept()` (`PhxBringupService.cpp:524,546`) | **Done**; add `SMCPhxSensor` timer pause + `PhxAMDFB` PM ordering check |
| **Suspend 2** | GFXOFF Exit | `amdgpu_gfx_off_ctrl(adev, false)` before touching GC/RLC/SMU | `gfxoff_.shutdown()` (`PhxBringupService.cpp:542`) | **Done**; note `shutdown()` clears `enabled_`, so re-arming GFXOFF after wake requires saving/restoring the sysctl enable state (`gfxoff.cpp:157` currently disables it permanently until toggled!) |
| **Suspend 3** | DCN 3.1.4 Scanout & Panel | `dm_suspend()` → blank pipes, `dc_set_power_state(DC_ACPI_CM_POWER_STATE_D3)` → DMCUB `SET_POWER_STATE`, eDP DPMS off + panel VDD off, save OTG/HUBP state | `PhxAMDFB::setPowerState(0)` hides cursor, returns HUBP0 to `HOME`, dims PWM to 0 (`phxfb.cpp:4258-4265`) | **Gap**: Does not power off eDP transmitter/TCON or notify DMCUB; add `phx_dcn314_dpms` / DMCUB power-off & state snapshot |
| **Suspend 4** | VCN 4.0.2 | `vcn_v4_0_suspend()` → stop DPG mode, `PowerDownVcn` (`0x06`) | `vcn_.suspendAll()` (`vcn_device.cpp:1527-1547`) | **Done** (DPG stop + `PowerDownVcn`, contexts faulted cleanly) |
| **Suspend 5** | GFX / Compute / MES / SDMA | `mes_v11_0_suspend()` (unmap legacy KQs via `REMOVE_QUEUE` + `MES_SUSPEND`), `gfx_v11_0_hw_fini()` (deactivate KIQ/sched HQDs, halt MEC/CP), `sdma_v6_0_hw_fini()` | `gfx11.cpp:36`, `mes11.cpp:27`, `sdma6.cpp:19` are **no-ops** | **Major Gap**: Must drain rings, issue MES `REMOVE_QUEUE` for GFX+Compute, deactivate KIQ/MES HQDs, halt CP/MEC (`CP_MEC_CNTL`), and mark scheduler queues unadopted |
| **Suspend 6** | GPUVM & VRAM / UMA | `amdgpu_bo_evict_vram()` (on APU: GTT/sysmem persists in DRAM for S0ix/S3; for S4, VRAM carve-out is evicted/saved to sysmem) | `s4_.save()` saves high-UMA slots (`s4_save_restore.cpp:192-268`); GPUVM page tables stay in wired `PHX_OS_MEM_CONTIG` | **Gap**: Also preserve or re-populate low-VRAM fixed allocations (GART PT `0x2400000`, MQDs, rings, SMU table `0x1200000`, cursor VRAM `0x00FC0000`) and clear `VmidLender` cached `hw[]` slots |
| **Suspend 7** | PSP 13 & SMU 13.0.4 | `psp_suspend()` (destroy TMR/ring on S4; keep on S0ix), `smu_v13_0_4_system_features_control(false)` + `PrepareMp1ForUnload` / `Mode2Reset` (on S3/S4) or `NotifyS0ix` (on S0ix) | `smu13.cpp:400-407` resets DPM range & CG; `psp13.cpp:33` clears `tosUp` | **Gap**: Add `PrepareMp1ForUnload` (for S4/cold-suspend) or S0ix SMU handshake; do **not** send `Mode2Reset` while DCN is still live without full re-POST |
| **Resume 1** | PCI & SMU 13.0.4 | `pci_restore_state()`, `smu_resume()` (DriverIf `0x03`, `SetDriverDramAddr` `0x0D`/`0x0E`, `EnableGfxImu` `0x16`) | `smu13.cpp:409-414` sets `s.resync = true` | **Gap**: Synchronously verify SMU mailbox + re-send `EnableGfxImu` (`0x16`) before PSP/GFX resume (not lazily on next timer tick) |
| **Resume 2** | PSP 13 Firmware Reload | Warm (S0ix): verify `C2PMSG_64` TOS ready & TMR intact. Cold (S3/S4): reload TOC + TMR + 17 IP firmwares + `AUTOLOAD_RLC` (`fw_stage_bootstrap.cpp`) | `psp13.cpp:34` only reads `C2PMSG_64`; `FwStageBootstrap` is boot-latched (`Done` refuses re-run) | **Major Gap**: Keep verified firmware payload (or hashed kernel-wired staging buffer from initial `stage-fw`) and add a **kernel-internal, PM-only** `reinitFromSleep()` bypass for `FwStageBootstrap` + `MesBootstrap` |
| **Resume 3** | GART, MES, KIQ, Rings | Re-write GART PTEs, `mes_start()`, KIQ + sched HQDs, `SET_HW_RESOURCES`, `ADD_QUEUE` (compute + gfx), re-adopt queues | `MesBootstrap` is boot-latched; `mes11.cpp:28` & `gfx11.cpp:37` are no-ops | **Major Gap**: Replay `MesBootstrap` phases (`prelude` → `gart` → `mesStart` → `kiqInit` → `linuxCpInit` → `schedInit` → `setHwResources` → `addComputeQueue` → `addGfxQueue`) and re-adopt into `Scheduler` |
| **Resume 4** | MMHUB / GFXHUB VMIDs | Re-program `GCVM_CONTEXT0` (GART) & force rebind of all active `VMID 8..15` (`vmidProgram()` + `tlbFlush()`) | `VmidLender` retains stale `hw[]` bindings | **Gap**: Add `VmidLender::invalidateAllHw()` on suspend/resume so the first post-wake submit re-programs all 7 `GCVM_CONTEXT*` regs + flushes ENG17 TLB |
| **Resume 5** | High-UMA & Cursor Restore | `ttm_bo_swapin()` / restore evicted VRAM buffers | `s4_.restore()` (`PhxBringupService.cpp:581`) runs **before** `ipDev_.resumeAll()` | **Ordering check**: On S4 cold wake, BAR0/MMHUB must be mapped and PCI memory space enabled before `s4_.restore()` writes back carve-out; restore `kCursorVramOffset` (`0x00FC0000`) from `fCurScratch` on wake |
| **Resume 6** | DCN 3.1.4 & Backlight | `dm_resume()` → reload DMCUB if cold, power on eDP panel, restore OTG0/HUBP0/DSCL/DML timing & cursor, restore backlight PWM | `PhxAMDFB::setPowerState(1)` clears `fDisplayAsleep`, resumes async worker; `displayPower(true)` restores PWM (`phx_backlight_power.h:165`) | **Gap**: Re-verify OTG0 `OTG_MASTER_EN` + `HUBP0` HOME address; on cold wake, re-run DMCUB + eDP link/OTG restore before releasing `PhxAMDFB` |
| **Resume 7** | VCN 4.0.2 & GFXOFF | VCN stays gated until next decode/encode; re-arm GFXOFF if enabled | `vcn_.resumeAll()` (`vcn_device.cpp:1549`); `gfxoff_` stays disabled because `shutdown()` cleared `enabled_` | **Gap**: Add `gfxoff_.suspend()` / `gfxoff_.resume()` distinct from permanent `shutdown()` so idle GFXOFF re-arms cleanly after wake |

---

### 2.4 Sleep/Wake Risk Matrix & Incremental Milestones

| Risk | Severity | Failure Mode | Mitigation / Fail-Closed Guard |
|---|---|---|---|
| **GFXOFF left enabled during suspend** | High | GC MMIO reads return `0x0` or hang bus while parking IP blocks | Keep `gfxoff_.suspend()` (wake + hold, preserve `enabled_`) before any GC register access |
| **Stale `VmidLender` HW bindings post-wake** | High | First Metal submit faults GFXHUB (`VM_L2_PROTECTION_FAULT`) because `GCVM_CONTEXT8..15` reset to 0 | `VmidLender::invalidateAllHw()` unconditionally on `AcceptSleep` |
| **S4 cold wake without PSP/MES firmware replay** | Critical | `ipDev_.resumeAll()` reports `Ok` on stub blocks while CP/MES are halted → system hang on first WindowServer frame | Never report `Awake` unless `psp13` + `mes11` + `gfx11` pass a post-wake **fence round-trip self-test** (submit NOP + wait fence ≤ 200 ms); otherwise stay in `PowerStage::ResumeFailed` (`power_transition.h:52`) |
| **S0ix attempted without AMD PMC driver** | High | Laptop "sleeps" at 6–10 W in bag → thermal runaway & battery drain | Explicitly gate S0ix behind measured power-draw acceptance (`< 1.5 W` average) or direct users to S4 (`hibernatemode=25`) |
| **BIOS lacking S3 resume path** | Critical | Instant power-off or black-screen reboot on wake if `_S3_` is injected on S0ix-only BIOS | Never patch `XS3_`→`_S3_` in production; target M1 (display sleep + GFXOFF) and M3 (S4 hibernate/wake) |
| **Backlight PWM / zero-copy lock inversion** | Medium | Non-recursive `fZcLock` deadlock during `setPowerState(0)` + `kIOPowerAttribute` | Already guarded (`phxfb.cpp:4241-4266`, `curDisableOwned()`); preserve lock rank invariant (`asyncHold/Drain` → `fZcLock` → `fBlLock`) |

#### Phased Sleep/Wake Milestones

- **M1 — Display-Off + Deep GPU Idle Power-Down (Lowest Risk, Immediate Value)**:
  1. Split `Gfxoff::suspend()`/`resume()` from `shutdown()` (`src/phxbringup/core/ip/gfxoff.cpp`) and promote controlled SDMA0 unhalt + `debug.phx_gfxoff=1` after soak validation (builds on `KI-03`).
  2. Add IOKit PM pause/resume to `SMCPhxSensor` (`src/smcphx/SMCPhxSensor.cpp`) so SMN reads pause during display/system sleep.
  3. Wire DCN eDP DPMS off/on (`DIG0` + panel VDD/backlight off via `phx_dcn314_dpms.h` / `PWRSEQ0`) into `PhxAMDFB::displayPower()` behind a kill-switch sysctl (`debug.phxfb_edp_dpms=0` default).
  - **Verification Gate**: `pmset displaysleepnow` (owner-approved live test) → panel goes dark, backlight off, `debug.phx_gfxoff_entries` increments, socket power drops ≥ 3 W, wake restores exact `userBrightness` and zero-copy 120 Hz desktop with 0 faults.
  - **Rollback**: `debug.phxfb_edp_dpms=0` and `debug.phx_gfxoff=0`.

- **M2 — Real IP-Block Quiesce/Replay & DarkWake Dry-Run (No Power Cut Yet)**:
  1. Implement real `gfx11`/`mes11` suspend (drain scheduler, MES `REMOVE_QUEUE`, deactivate KIQ/MES HQDs, halt CP/MEC) and `VmidLender::invalidateAllHw()`.
  2. Retain the 17 validated firmware blobs (staged once via selector 129 `PHXN_SEL_BOOT_FW_STAGE` — ~1.5 MiB total) in a read-only kernel-wired buffer so `PhxBringup` can execute a **PM-only cold re-init** (`FwStageBootstrap` + `MesBootstrap` + queue re-adopt + NOP fence verification) without userspace or `phxdebug=1`.
  3. Add offline ASan/UBSan + fake-MMIO round-trip tests in `tests/core/` proving `AcceptSleep` → cold zeroed MMIO → `ResumeDevice` → `Awake` with NOP fence confirmation, plus `ResumeFailed` fallback if fence times out.
  - **Verification Gate**: Software suspend/resume loopback drill (quiesce → `ResumeDevice` → verify `debug.phx_pm_didwake_resume == 1`, 0 VM faults, WindowServer + Metal + VCN decode continue cleanly).
  - **Rollback**: Existing `PowerStage::ResumeFailed` fail-closed latch keeps GPU fenced cleanly; kext rollback via `nullarc-ctl`.

- **M3 — Full Lid-Close Sleep / Wake (S4 Hibernation First, S0ix Research Track)**:
  1. **Primary path (S4 `hibernatemode=25`)**: Verify OpenCore RTC/NVRAM hibernation resume on ThinkBook 16 G6+ AHP (`pmset -a hibernatemode 25 standby 0 autopoweroff 0`), ensure `boot.efi` hands GOP framebuffer back cleanly, and let M2's `ResumeDevice` run full cold PSP + MES + `s4_.restore()` + DCN eDP re-adopt + cursor VRAM restore.
  2. **Secondary research track (S0ix)**: Dump FADT/DSDT offline via OpenCore `SysReport` to confirm `LOW_POWER_S0_IDLE_CAPABLE=1` and `_SB.PEP`/`AMDI0005` methods; evaluate a standalone read-only-first `PhxPMC.kext` implementing ACPI LPS0 `_DSM` UUID `c4eb40a0-6cd2-11e2-bcfd-0800200c9a66` (or AMD UUID `e3f32452-febc-43ce-9039-932122d37721`) + SMU `OS_HINT`. Do **not** ship S0ix until measured battery drain is verified < 1.5 W/hr over an overnight lid-closed soak.
  - **Verification Gate**: 5 consecutive lid-close → sleep → lid-open cycles with active Metal app + 1080p VCN decode + 120 Hz eDP; 0 panics, 0 VRAM leaks, 0 black-screen wakes.

---

## 3. Part B — External Display Audit (DCN 3.1.4 HDMI 2.1 + USB-C DP Alt-Mode / USB4)

### 3.1 Current Single-Head Architecture & Hard-Coded Assumptions (`file:line`)

Today `PhxAccel` binds **strictly one** head (`HEAD0` = internal eDP `HUBP0`/`OTG0`/`DIG0`/`PHY A`), inherited from UEFI GOP:

1. **Single `PhxAMDFB` Singleton & IOKit Matching**:
   - `src/phxaccel/Info.plist:27-38`: Matches `PhxAMDFB` directly against the single GPU `IOPCIDevice` (`0x19001002`, `IOMatchCategory=IOFramebuffer`). Because IOKit allows only **one** `IOService` per `IOMatchCategory` on a given provider, a second `PhxAMDFB` cannot match directly onto `VGA@0` without a **controller nub / multi-head spawner** (the exact pattern Apple's `AMDFramebuffer` + `AMDRadeonX6000Framebuffer` and OpenCore `WhateverGreen` use: one `PhxDisplayController` on `VGA@0` publishing `N` child nubs `PhxFBHead0..3`, each matched by `PhxAMDFB`).
   - `src/phxaccel/accel/phxfb.cpp:200,204`: Global singletons `gPhxFbInstance` and `gHiDpiFb`; `:4200` `getConnectionCount()` returns `1`; `:4828-4829` hardcodes `IOFBDependentID = 'PHXF'|1` and `IOFBDependentIndex = 0`; `:4924` unconditionally sets `built-in = true`.
   - `src/phxaccel/accel/phxfb.cpp:3134-3141`: `getAppleSense()` returns `kPanelTFTConnect` (`2`) only when `idx == 0 && fBacklight`. External monitors need `kDisplayDigital` / EDID-driven sense (`IODisplayConnect` + `AppleDisplay`, **not** `AppleBacklightDisplay`).

2. **Single-Head `PhxAGDC` (`AppleGraphicsDeviceControl`)**:
   - `src/phxaccel/accel/phxagdc.cpp:37`: Single `static IOService *gFB = nullptr`.
   - `src/phxaccel/accel/phxagdc.cpp:128-136`: Command `0x980` (`PhxAGDCGPUCapability`) hardcodes `portMask = 1ull << 1`, `countA..D = 1`, `maxFramebuffers = 1`, `framebuffer[0] = gFB`. Note that `PhxAGDCGPUCapability::framebuffer[20]` (`:31`) and `nvrm-agdc-k5.h:272-303` (`nvk5_answer_heads(cmd, ..., h, nh, ...)`) **already support multi-head arrays** (`port = 1u + idx`)!

3. **Hard-Coded `HUBP0` / `OTG0` / `VMID 1..3` / Cursor VRAM Offsets**:
   - `src/phxaccel/accel/phx_dcn_zerocopy.h:19-39,50-55`: All HUBP (`0x03aa5..0x03b2c`), CNVC (`0x0418f`), and OTG (`0x05001..0x05051`) register offsets are **pipe-0 literals**, even though `:72-73` already define `kOtgStride = 0x80u` and `kHubpStride = 0xdcu`!
   - `src/phxaccel/accel/phx_dcn_zerocopy.h:298-331`: `hubpPeersIdle()` **explicitly requires pipes 1..3 (`OTG1..3`) to be disabled/idle** before enabling zero-copy on pipe 0! That guard must be converted from "all peers idle" to "per-pipe VMID isolation + per-pipe lock" once pipe 1+ is active.
   - `src/phxaccel/accel/phx_dcn_cursor.h:11-39`: Cursor registers (`0x03b1c..0x03b40`, `CNVC 0x041b1`) are pipe-0 literals, and `kCursorVramOffset = 0x00FC0000` is a single 128 KiB double-buffered VRAM slice (`[0x00FC0000, 0x00FE0000)`).
   - `src/phxaccel/accel/phx_dcn_zerocopy.h:105-114`: Zero-copy allocates `kSlotCount = 4` (`VMID 1..4` — wait: `kFirstVmid=1`, 4 slots = VMIDs `1..4`) out of DCN's **15 non-zero VMIDs** (`VMID 1..15`, shared across all 4 DCN pipes, while `VMID 0` is firmware HOME).

4. **Existing Reusable DCN 3.1.4 / DMUB Building Blocks in `src/amd/`**:
   This repository **already contains** verified, freestanding, host-tested DCN 3.1.4 display headers (ported from Linux v6.17 for Phoenix 1/2):
   - `src/amd/phx_dmub_layout.h` & `src/amd/phx_dmub_inbox.h`: Complete `dcn_3_1_4_dmcub.bin` firmware region planner (`GFX_FW_TYPE_DMUB = 51`, CW0..CW6 windows) and 64-byte Inbox1 command ring driver.
   - `src/amd/phx_dmub_vbios_cmd.h`: `DMUB_CMD__VBIOS` builders for `DIGX_ENCODER_CONTROL` (`STREAM_SETUP`), `DIG1_TRANSMITTER_CONTROL` v1.7 (enable/disable PHY), and `SET_PIXEL_CLOCK` v1.7 (`COMBO_PHY_PLL0..4`).
   - `src/amd/phx_dcn_i2c.h`: DCN 3.1.4 hardware DDC/I2C engine (100 kHz EDID 128-byte + extension block reader at `0x50` and HDMI 2.0 SCDC at `0x54`, `num_ddc = 5`).
   - `src/amd/phx_dcn314_clk.h`, `phx_dcn314_otg.h`, `phx_dcn314_dpms.h`, `phx_dcn314_hdmi.h`, `phx_hdmi_avi.h`, `phx_dcn314_modeset.h`, `phx_dcn_timing.h`, `phx_dml314_plans.h`: Complete pipe-0 HDMI/DVI modeset, AVI InfoFrame, SCDC (>340 MHz scrambling), DISPCLK/DPPCLK SMU (`VBIOSSMC` `C2PMSG_67/_83/_91`) and OTG timing sequence — **currently parameterized for pipe 0 / UNIPHY A / DDC1**, ready to be generalized across `pipe ∈ {0..3}`, `dig ∈ {0..4}`, `phy ∈ {A..E}`, `ddc ∈ {1..5}`.

---

### 3.2 DCN 3.1.4 Hardware Topology vs Linux `amdgpu` (`dcn314` + `dc_link` + `dmub`)

Phoenix / Hawk Point DCN 3.1.4 (`dcn314_resource.c`) provides:
- **4 independent display pipes**: `HUBP0..3` → `DPP0..3` → `MPC` → `OPP0..3` → `OPTC/OTG0..3`.
  - Recommended allocation:
    - **`Pipe 0` (`HUBP0`/`OTG0`)**: Reserved exclusively for internal eDP (`DIG0` / `PHY A` / `HPD0`), **never torn down or re-clocked** when an external monitor plugs or unplugs.
    - **`Pipe 1` (`HUBP1`/`OTG1`)**: Dedicated HDMI 2.1 port (typically `UNIPHY B` or `UNIPHY C`, mapped from VBIOS `displayobjectinfo` table, hardware DDC + HPD pin).
    - **`Pipe 2` & `Pipe 3` (`HUBP2..3`/`OTG2..3`)**: USB-C DP Alt-Mode / USB4 tunneled DisplayPort (`DPIA0..3` logical encoders routed through `NHI1` `0x1022:0x1669` + DMCUB).
- **VBIOS ATOM Connector Discovery (Missing Today)**:
  - On Phoenix, the physical mapping `(Connector Type -> Encoder/UNIPHY or DPIA -> DDC line -> HPD pin)` is **board-specific** and lives in the GPU VBIOS **ATOM `displayobjectinfo` v2.2** table (`atomfirmware.h` → `bios_parser2.c` → `display_path[]`, `gpio_pin_lut`).
  - Note from host `IOACPIPlane`: `_SB/PCI0/GP17/VGA` exposes only `LCD` (`_ADR=0x110`) in ACPI; external connectors are **not** enumerated by ACPI and **must** be parsed from VBIOS ROM (fetched via PCI ROM / `VFCT` ACPI table / PSP VBIOS image in VRAM).
- **HDMI 2.0 / 2.1 vs USB-C DP Alt-Mode / USB4 DPIA**:

| Capability | Native HDMI Port (TMDS ≤ 600 MHz / HDMI 2.0, FRL for HDMI 2.1) | USB-C DP Alt-Mode (Native PHY) | USB4 Tunneled DP (DPIA via `NHI1` `0x1022:0x1669`) |
|---|---|---|---|
| **Connector Discovery** | VBIOS `displayobjectinfo` (`CONNECTOR_OBJECT_ID_HDMI_TYPE_A = 0x0C`), `UNIPHY B/C` | VBIOS `displayobjectinfo` (`USBC`), `UNIPHY C/D/E` + PD controller | VBIOS `DPIA` endpoints (`ENGINE_ID_DPIA_0..3`) + USB4 Connection Manager |
| **Hotplug Detection (HPD)** | DCN `DC_HPDx_INT_STATUS` (`DC_HPDx_SENSE`) — direct MMIO poll or MSI/IH | DCN `DC_HPDx_SENSE` (after PD controller enters DP Alt-Mode via EC/UCSI) | **DMCUB Outbox1** (`DMUB_OUT_CMD__DP_HPD_NOTIFY` / `DMUB_OUT_CMD__DP_AUX_REPLY`) + USB4 CM tunnel allocation |
| **EDID & Sideband** | Hardware I2C (`phx_dcn_i2c.h` generalized to `DDC2..5`), `0x50` EDID + `0x54` SCDC | **DP AUX** (`AUX_CONTROL` / `AUX_SW_DATA` on DCN DIO) for I2C-over-AUX EDID + DPCD | **DMCUB Inbox1** (`DMUB_CMD__DP_AUX_ACCESS`) routed to DPIA DP-IN adapter |
| **Clocking** | `COMBO_PHY_PLL1..4` via DMUB `SET_PIXEL_CLOCK` (TMDS up to 600 MHz / 4K60 8bpc); FRL requires `HPO_HDMI` + `DTBCLK` | `COMBO_PHY_PLL` + `SYMCLK` (HBR/HBR2/HBR3) or `HPO_DP` + `DTBCLK` (UHBR) | `DTBCLK` (`VBIOSSMC_MSG_SetDtbClk`) + `HPO_DP_STREAM_ENCODER` + DMCUB `DPIA_SET_CONFIG` |
| **Link Training** | None (TMDS clock+data; SCDC scrambling bit above 340 MHz already in `phx_dcn314_hdmi.h:39-54`) | DPCD CR + EQ sequence over AUX (or DMCUB `DP_LINK_TRAINING`) | **USB4 CM (`NHI1`)** must first allocate DP-IN ↔ DP-OUT bandwidth path; then DMCUB runs DPIA link training |
| **macOS Driver Readiness** | **High** — no USB4 CM needed; 80% of register/DMUB code already exists in `src/amd/phx_dcn314_*.h` | **Medium** — EC/BIOS PD often negotiates DP Alt-Mode autonomously when passive USB-C→DP cable is plugged; needs DP AUX + DP link training | **Hard** — `NHI1` (`0x1022:0x1669`) has **no attached macOS driver** today (`ioreg` confirmed `drivers=[]`); requires USB4 CM or ACPI/BIOS firmware CM (`USB4` pre-OS mode) |

> **Key Architectural Insight**: **HDMI 2.0 (TMDS up to 4K@60 Hz 8bpc / 1440p@144 Hz)** on the ThinkBook's dedicated HDMI port has **zero dependency on USB4 `NHI1` or DP AUX** and can reuse nearly all of `src/amd/phx_dcn314_{clk,otg,dpms,hdmi,modeset}.h`, `phx_dcn_i2c.h`, and `phx_dmub_{layout,inbox,vbios_cmd}.h` once generalized from pipe 0 to pipe 1! USB-C DP Alt-Mode (native PHY) is the natural Phase 2, and USB4 tunneled DP (`DPIA` + `NHI1`) is Phase 3.

---

### 3.3 Multi-Head Isolation Design (Zero Glitch on 120 Hz Internal eDP)

To guarantee that plugging, modesetting, or unplugging an external monitor **never** blanks, drops frames, or corrupts the internal `2560x1600@120 Hz` eDP display:

1. **Per-Pipe `PhxDisplayController` + Child `PhxAMDFB` Nubs**:
   - Replace the direct `VGA@0 -> PhxAMDFB` binding with `VGA@0 -> PhxDisplayController` (one service owning BAR5 MMIO, DMCUB Inbox1 lock, and shared DCN clock/bandwidth arbiter) spawning child nubs:
     - `PhxFBHead0` (`IOFBDependentIndex = 0`, `built-in = true`, bound to `HUBP0`/`OTG0`, `kPanelTFTConnect`, owns `PhxBacklight`).
     - `PhxFBHead1` (`IOFBDependentIndex = 1`, `built-in = false`, bound to `HUBP1`/`OTG1`, HDMI connector).
     - `PhxFBHead2` (`IOFBDependentIndex = 2`, `built-in = false`, bound to `HUBP2`/`OTG2`, USB-C DP).
   - Remove static singletons `gPhxFbInstance`, `gHiDpiFb` (`phxfb.cpp:200,204`) and replace with per-instance state + fixed `PhxAMDFB *gHeads[4]` table.
   - Update `PhxAGDC` (`phxagdc.cpp:128-177`) to report `maxFramebuffers = N`, `portMask = ((1ull << N) - 1) << 1`, `framebuffer[0..N-1]`, and pass the full `nvk5_head[N]` array into `nvk5_answer_heads()` (which already routes by `id`/`fbIndex` in `nvrm-agdc-k5.h:285-296`).

2. **Strict Per-Pipe Resource Partitioning**:

| Resource | Pipe 0 (Internal eDP) | Pipe 1 (HDMI) | Pipe 2 (USB-C DP) | Pipe 3 (USB-C DP #2) | Isolation Mechanism |
|---|---|---|---|---|---|
| **HUBP / OTG / OPP / DPP** | `HUBP0` / `OTG0` (stride `0`) | `HUBP1` / `OTG1` (`+1*0xdc` / `+1*0x80`) | `HUBP2` / `OTG2` | `HUBP3` / `OTG3` | Per-head `fZcLock`, separate OTG master lock (`kRegOtgMasterLock + pipe * 0x80`) |
| **DCN Zero-Copy VMIDs** | `VMID 1..3` (3 slots) | `VMID 4..6` (3 slots) | `VMID 7..9` (3 slots) | `VMID 10..12` (3 slots) | Disjoint VMID slices (out of `VMID 1..15`; `VMID 0` = HOME). Eliminates cross-pipe TLB/slot collisions; retire `hubpPeersIdle()` (`phx_dcn_zerocopy.h:298`) in favor of per-pipe readiness. |
| **HW Cursor VRAM (128 KiB/head)** | `0x00FC0000` (existing) | `0x00FE0000` (128 KiB) | `0x01000000` (128 KiB) | `0x01020000` (128 KiB) | Verify non-overlap with console FB (`[0, 0xFA0000)`), PSP ring (`0x1100000`), and scaled aperture (`phx_hidpi_modes.h`). Each head double-buffers its own 2×64 KiB cursor in physical VRAM inside `DCN_VM_FB_LOCATION`. |
| **Global Clocks (`DISPCLK`/`DPPCLK`/`DCFCLK`)** | Floor ≥ `640 MHz` (120 Hz eDP) | Monotonic max across active heads | Monotonic max across active heads | Monotonic max across active heads | Central `DcnClockArbiter` under `clkLock`: **raise before** enabling a new pipe (`phx_dcn314_clk.h:79`), **lower only after** external pipe is disabled, and **never** drop below Pipe 0's live 120 Hz requirement. |
| **VBL Interrupt / Timer** | Independent `fVblWorkLoop` @ 120 Hz | Independent `fVblWorkLoop` @ ext refresh (60/120/144 Hz) | Independent `fVblWorkLoop` | Independent `fVblWorkLoop` | Per-instance `fVblTimer` & `gPhxVblSeq[head]`; `PhxAMDFB` hotplug fires `kIOFBConnectInterruptType` (`phxfb.cpp:4212`) **only** on the affected head (`Head 1/2`), never touching `Head 0`. |

3. **DMCUB Firmware Lifecycle**:
   - `dcn_3_1_4_dmcub.bin` (`GFX_FW_TYPE_DMUB = 51`, `phx_dmub_layout.h:26`) is **not** currently in `FwStageBootstrap::kEntries[17]` (`src/phxbringup/core/ip/fw_stage_bootstrap.cpp:11-29`).
   - Adding DMCUB as entry 18 (or a dedicated opt-in stage) with a 2 MiB VRAM window (verified clear of GART `0x2400000`, TMR `0x8000000`, and high-UMA) activates `DMCUB_SCRATCH0.dal_fw = 1` + `mailbox_rdy = 1` without disturbing UEFI GOP's live Pipe 0 scanout (`dmub_dcn31_setup_windows` + `dmub_srv_hw_init` preserve active OTG0).

---

### 3.4 Phased External Display Implementation Plan

- **Phase E1 — VBIOS Connector Discovery + Read-Only HPD/EDID Probe (Zero Display Writes)**:
  1. Add a read-only VBIOS `displayobjectinfo` v2.2 parser (`src/amd/phx_atom_connectors.h`) + offline unit tests against synthetic ATOM connector tables.
  2. Generalize `src/amd/phx_dcn_i2c.h` from `DDC1` to `DDC1..5` and add read-only `DC_HPDx_INT_STATUS` sense inspection.
  3. Add an opt-in read-only probe tool to report on live hardware: which `UNIPHY`/`DDC`/`HPD` maps to the physical HDMI port and USB-C ports, and confirm live 128/256-byte EDID readout over DDC when an HDMI monitor is plugged in.
  - **Verification Gate**: Plugging/unplugging an external HDMI monitor toggles `HPD` sense bit and returns a valid checksummed EDID block while internal eDP stays 100% untouched (0 frame drops, 0 register writes to `HUBP0`/`OTG0`).

- **Phase E2 — DMCUB Bring-Up + Pipe-1 HDMI 2.0 Modeset (TMDS ≤ 600 MHz)**:
  1. Stage `dcn_3_1_4_dmcub.bin` via `PhxBringup` (`phx_dmub_layout.h` + `phx_dmub_inbox.h`) and verify `dal_fw == 1 && mailbox_rdy == 1`.
  2. Parameterize `phx_dcn314_{otg,dpms,hdmi,modeset,clk}.h` by `(pipe_idx, dig_idx, phy_id, hpd_sel, pll_id)` and test every register offset against `dcn_3_1_4_offset.h` in host unit tests.
  3. Introduce `PhxDisplayController` + multi-head `PhxAMDFB` (`Head 0` = eDP, `Head 1` = HDMI) + multi-head `PhxAGDC` (`0x980`/`0x921`/`0x711`), with disjoint VMID slices (`1..3` vs `4..6`) and separate cursor VRAM (`0x00FC0000` vs `0x00FE0000`).
  4. Wire 1 Hz HPD polling (later interrupt-driven via IH) on `Head 1` → EDID fetch → `kIOFBConnectInterruptType` → macOS WindowServer extended/mirrored desktop!
  - **Verification Gate**: Plug 1080p@60 and 4K@60 HDMI monitor → extended desktop appears alongside 2560×1600@120 Hz eDP; zero-copy + HW cursor work independently on both heads; hot-unplug leaves eDP completely glitch-free.
  - **Rollback**: Boot-arg `-phxextoff` (or default-off gate `debug.phxfb_ext_heads=0`) keeps single-head `Head 0` behavior byte-identical to today.

- **Phase E3 — USB-C DP Alt-Mode (Native PHY) + Audio (`HDAU` `0x1002:0x1640`)**:
  1. Implement DCN 3.1.4 native DP AUX engine (`AUX_CONTROL` / `AUX_SW_DATA` / `AUX_INTERRUPT_CONTROL`) for DPCD read/write and I2C-over-AUX EDID.
  2. Implement DP 1.4 link training (Clock Recovery + Channel Equalization, HBR/HBR2/HBR3) and `DP_VID_STREAM` / MSA programming on `DIG2/3` (`Pipe 2`), reusing `PhxAMDFB` `Head 2`.
  3. Enable HDMI/DP audio by matching `HDAU` (`0x1002:0x1640`, already visible under `GP17`) with `AppleGFXHDA` / `AppleALC` or `PhxHDA` plus DCN `AZALIA` ELD / audio packet enable (`enc314_stream_encoder_hdmi_set_stream_attribute` with `enable_audio=true`).
  - **Verification Gate**: Passive USB-C→DP cable drives 4K@60/120 Hz external monitor on `Head 2` alongside eDP + HDMI (3-display simultaneous test).

- **Phase E4 — USB4 Tunneled DP (`DPIA` + `NHI1` `0x1022:0x1669`) & HDMI 2.1 FRL**:
  1. Evaluate USB4 Connection Manager support for AMD `NHI1` (`0x1022:0x1669`): either firmware-managed USB4 pre-OS/EC CM handoff or a minimal macOS USB4 DP-tunneling driver paired with DMCUB `DMUB_CMD__DPIA_*` + `DMUB_OUT_CMD__DP_HPD_NOTIFY` outbox handling.
  2. Add `HPO_HDMI` / `DTBCLK` support for HDMI 2.1 FRL (>18 Gbps, e.g. 4K@120 Hz over HDMI).
  - **Verification Gate**: Thunderbolt 4 / USB4 dock drives external DP monitor + USB3 peripherals simultaneously without stalling `XHC3`/`XHC4` or eDP.

---

## 4. Verification Tooling & Offline Test Gate

This audit ships a read-only, stdlib-only host topology inspector and offline unit test suite:

- **Inspector**: `tools/audit_sleep_display_topo.py`
  - Usage: `python3 -B tools/audit_sleep_display_topo.py --format markdown` (or `--format json`)
  - Strictly read-only (`pmset -g`, `pmset -g cap`, `pmset -g assertions`, `sysctl -i`, `ioreg -a`).
  - Automatic PII scrubbing: drops sensitive keys (`serial`, `uuid`, `guid`, `mac-address`, `mlb`, `bootsessionuuid`, etc.) and redacts `/Users/<name>`, UUIDs, MACs, labeled serials, and hostnames/usernames before emitting output.
- **Offline Unit Tests**: `tests/test_audit_sleep_display_topo.py`
  - Run via: `nice -n 15 make -j2 test-sleep-display-audit`
  - Covers FADT flag decoding, `pmset` parsers, `AppleACPIPlatformExpert` / `IOACPIPlane` / PCIe `GP17`–`GP19` parsers, `PhxAMDFB`/`PhxBringup` parsing, readiness classification, Markdown/JSON formatting, and zero-leak PII scrubbing using 100% synthetic fixtures.
