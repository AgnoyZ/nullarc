# NullArc Power, Sensors & Backlight UX (Item 135)

> **Validation & Safety Scope:** 100% offline implementation, mocked unit tests (`tests/test_nullarc_power_profile.py`), read-only host inspection (`pmset -g batt`, `ioreg`, `sysctl`, `system_profiler`), and read-only source-tree audit. Zero live system files, `/Library/Preferences/local.nullarc.phx-power-tune.conf`, kexts, EFI, AuxKC, NVRAM, SIP, AMFI, sysctls, or display refresh rates were mutated. Offline validation and blueprint audits do **not** constitute hardware acceptance.

---

## 1. Executive Summary

This document covers three user-experience pillars for NullArc on AMD Phoenix / Hawk Point APUs (Radeon 780M `gfx1103`, Ryzen 7 8845H) and generic RDNA 3/3.5 hosts:

1. **AC / Battery Adaptive Power Profile Manager (`tools/nullarc_power_profile.py`)**: A stdlib-only Python 3 daemon and CLI (strictly `--dry-run` by default) that detects AC vs. Battery vs. Low-Battery (`<20%`), enforces all 7 NullArc fault-counter guards, thermal ceilings, kill switches, the ThinkBook 50 W EC STAPM cliff avoidance baseline, the `CPPC_EPP >= 96` safety floor, fail-closed SDMA0-gated GFXOFF opt-in, hysteresis debounce, and optional `debug.phxfb_drr=1` refresh-rate targeting.
2. **Native GPU Telemetry Patch Blueprint (`SMCPhxSensor` + `PhxBringup` + `PhxAccel`/`IOAccelerator`)**: Exact `file:line` design for publishing GPU die temperature (`TG0D`/`TG0P`), GPU power (`PG0R`/`PCPG`), GFXCLK/SOCCLK/MEMCLK, and `IOAccelerator` `PerformanceStatistics` (`GPU Core Clock`, `GPU Memory Clock`, `Temperature(C)`, `Total Power(W)`, alongside existing `Device Utilization %` and `vramUsedBytes`/`vramFreeBytes`) so Activity Monitor, Stats, iStat Menus, and `powermetrics` display native Apple-grade GPU metrics — while preserving `kKextBuild == 36` and `SMCPhxSensor`'s strict zero-WRMSR / zero-SMU-mailbox contract.
3. **Human-Eye Perceptual Logarithmic / Gamma-2.2 Backlight Curve Blueprint (`PhxAccel` `phx_backlight_power.h` + `phxfb.cpp`)**: Exact `file:line` design replacing linear PWM duty mapping with a pure integer perceptual gamma-2.2 / CIE-L\* curve, anti-flicker minimum duty floor, exact inverse adoption mapping, and optional smooth step interpolation — preserving Item #38's user-vs-transient state machine invariants.

---

## 2. AC / Battery Adaptive Power Profile Daemon (`tools/nullarc_power_profile.py`)

### 2.1 Profile Matrix

Two declarative chassis classes are shipped, aligned with `docs/SMU13-POWER-LEVELING.md` (Appendix A) and `src/common/phx_machine_quirks.c`:

| Profile | Chassis | `CPPC_BOOST` | `CPPC_MAX` | `CPPC_EPP` | `PM_CG` | `PM_MODE` | `PM_GFX_MAX` | `PM_GFXOFF` | Target Refresh |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`ac`** | `thinkbook` (50 W golden) | `1` | `160` | `160` | `1` | `1` | `0` (full DPM) | `0` | `120 Hz` |
| **`battery`** | `thinkbook` | `0` | `110` | `196` | `1` | `1` | `1400` MHz | `0` (opt-in `1`*) | `60 Hz` |
| **`low_battery` (`<20%`)** | `thinkbook` | `0` | `90` | `224` | `1` | `2` (governor) | `1000` MHz | `0` (opt-in `1`*) | `60 Hz` |
| **`ac`** | `generic` (`NULLARC_QUIRK_GENERIC`) | `1` | `-2` (own max) | `128` | `1` | `1` | `0` | `0` | `120 Hz` |
| **`battery`** | `generic` | `0` | `110` | `192` | `1` | `1` | `1400` MHz | `0` (opt-in `1`*) | `60 Hz` |
| **`low_battery` (`<20%`)** | `generic` | `0` | `90` | `220` | `1` | `2` (governor) | `1000` MHz | `0` (opt-in `1`*) | `60 Hz` |

\* **`PM_GFXOFF=1` hard gate:** never planned or applied unless **all four** conditions hold simultaneously:
1. `--allow-gfxoff` is explicitly passed on the CLI;
2. The selected profile is `battery` or `low_battery`;
3. SDMA0 is verified unhalted and CGCG-ready (`debug.phx_gfxoff_sdma_ok == 1`, and if raw register snapshots `debug.phx_gfxoff_sdma_{f32,cntl,cgcg}` are populated, `F32 & 1 == 0`, `CNTL & (1<<28) != 0`, `CGCG & 2 != 0`);
4. None of `/Users/Shared/gpu/phxgfxoff-off`, `/Users/Shared/gpu/phxsdma-off`, or `/var/db/phxgfxoff.pending` exist (and none return `EACCES`).

### 2.2 Why ThinkBook AC Uses `CPPC_MAX=160` and `CPPC_EPP=160`

- **EC STAPM cliff avoidance (`docs/SMU13-POWER-LEVELING.md:205-230`)**: With unconstrained `CPPC_MAX=-2` (5.1 GHz boost) and `EPP=128`, short single-core bursts hit `64.6 W` and trip the ThinkBook 16 G6+ AHP EC, which slashes `StapmCurrentLimit` from `50 W` down to `17–24 W` (`545 MHz` GFX / `400 MHz` memclk). Bounding `CPPC_MAX=160` (~4.18 GHz) and `CPPC_EPP=160` keeps `StapmCurrentLimit` locked at a rock-solid `50 W` (`~49.3–50.0 W` sustained, `937 MHz` memclk, `~59 °C`, zero faults).
- **Low-EPP 540 MHz lockup guard (`tools/phx-power-tune/phx-power-tune.sh:107-110`)**: `CPPC_EPP < 96` (notably `64`) trips `debug.phx_pm_throttler=1` and locks cores at ~540 MHz. `validate_profile()` refuses any `CPPC_EPP < 96` unless `--unsafe-epp` is passed.

### 2.3 Fail-Closed Safety Guards

Every evaluation runs the following checks before `--apply` can execute a single write:

1. **Kill Switches**:
   - `/Users/Shared/gpu/phxpowerprofile-off` (primary kill switch for this daemon);
   - `/Users/Shared/gpu/phxpm-off` (legacy global power-tune kill switch);
   - Fail-closed on `PermissionError`: if the kill-switch directory cannot be `stat()`ed (for example when running unprivileged against a root-only `/Users/Shared/gpu`), `--status` / `--dry-run` still report full telemetry, while `can_apply` stays `False` so `--apply` refuses to mutate.
2. **Safe Boot Guard**: `kern.safeboot == 1` blocks all mutations.
3. **7-Counter Fault-Drift Guard**:
   - `debug.phx_pm_errors`
   - `debug.phx_hang_kills`
   - `debug.phx_soft_resets`
   - `debug.phx_uma_vram_faults`
   - `debug.phxfb_zc_faults`
   - `debug.phx_gfxoff_errors`
   - `debug.phx_vcn_gpuvm_faults`
   Any non-zero counter — or any upward drift over the daemon's startup baseline — blocks all writes immediately.
4. **Thermal Guard**: Reads `debug.phx_pm_gfx_temp` (centi-°C), `debug.phx_pm_soc_temp` (centi-°C), and `debug.phx_smc_temp_mc` (milli-°C). If `max_temp_c >= --thermal-limit-c` (default `90.0 °C`), switching up to the `ac` performance profile is blocked, while stepping down to `battery` / `low_battery` remains permitted.
5. **Hysteresis Debounce (`HysteresisTracker`)**: In `--daemon` mode, requires `--debounce` (default `3`) consecutive identical power-source polls AND `--cooldown` (default `15.0 s`) since the last committed switch before transitioning, eliminating rapid AC plug/unplug thrashing.
6. **Display Refresh Gating**: Refresh-rate toggling is advisory by default. Even with `--manage-refresh`, it only plans a switch when `debug.phxfb_drr == 1` (confirming Item #81 DCN 3.1.4 OTG0 DRR is explicitly armed).
7. **Root Requirement**: `--apply` refuses if `os.geteuid() != 0`.

### 2.4 CLI Usage & Read-Only Live Host Verification

```bash
# Read-only status (human-readable or JSON)
python3 tools/nullarc_power_profile.py --status
python3 tools/nullarc_power_profile.py --status --json

# Plan once without mutating anything (strict --dry-run default)
python3 tools/nullarc_power_profile.py --once --dry-run

# Simulate Battery profile diff offline (zero writes)
python3 tools/nullarc_power_profile.py --once --dry-run --profile battery --allow-gfxoff --manage-refresh

# Bounded dry-run daemon trial (3 polls, 2s interval)
python3 tools/nullarc_power_profile.py --daemon --interval 2 --debounce 3 --max-iterations 3 --dry-run

# Emit a LaunchDaemon XML plist for review (default: --dry-run embedded; add --apply only after approval)
python3 tools/nullarc_power_profile.py --emit-plist
```

**Observed read-only output on the reference ThinkBook 16 G6+ AHP host (zero mutations):**
- Power detection (`pmset+ioreg`): `AC` (`battery=100%`, `adapter=60W`, `battery_temp_c=29.31 °C`).
- Display: `120 Hz` (`debug.phxfb_drr=0`).
- Thermal: `gpu=35.4–37.1 °C`, `soc=36.6–38.3 °C`, `cpu=37.9–38.8 °C`.
- Fault guards: `7/7` fault sysctls at `0` (`HEALTHY`), `debug.phx_gfxoff_sdma_ok=-1` (fail-closed `sdma0_unhalted=False`).
- Active ThinkBook AC sysctls already matched the golden baseline (`CPPC_BOOST=1`, `CPPC_MIN=-2`, `CPPC_MAX=160`, `CPPC_EPP=160`, `PM_CG=1`, `PM_MODE=1`, `PM_GFX_MAX=0`) → `0 planned changes`, `0 writes executed`.

---

## 3. Deep Read-Only Audit & Patch Blueprint: Native GPU Sensors & `IOAccelerator` Telemetry

### 3.1 Current State Audit (`file:line`)

| Component | File & Lines | What Already Exists | Exact Gap for Apple-Grade Native UX |
|---|---|---|---|
| **SMU 13.0.4 Metrics** | `src/phxbringup/core/ip/smu13.cpp:244-273, 348-373` | Reads `SmuMetrics_t` (160 B, DriverIf 8) every PM tick (`250 ms` default): `GfxclkFrequency`, `AverageGfxclkFrequency`, `SocclkFrequency`, `MemclkFrequency`, `GfxActivity` (centi-%), `GfxTemperature` (centi-°C), `SocTemperature` (centi-°C), `CurrentSocketPower` (mW), `AverageSocketPower` (mW), `AverageCorePower` (mW), `ApuPower` (mW), `Power[0]` (`VDDCR_VDD` mW), `Power[1]` (`VDDCR_SOC` mW), `ThrottlerStatus`, `StapmOpnLimit` (W), `StapmCurrentLimit` (W). | Exposed **only** via `debug.phx_pm_*` sysctls (`PhxBringupService.cpp:1692-1725`). Never mirrored to IORegistry properties and never passed over `phxGpuTelemetry` to `PhxAccel`. |
| **PhxBringup Sysctl & IORegistry Tables** | `src/phxbringup/v2/PhxV2Tables.h:26, 70-173, 199-245` | Pins `kKextBuild = 36`, 66 sysctls (`kSysctls[]`), and 28 IORegistry keys (`kProps[]`). | `kSysctls[]` and `kProps[]` are parity-pinned by Gate G2 (`test_v2_abi_parity.cpp`). Any new IORegistry telemetry mirror MUST be published cleanly outside/additive to `kProps[]` (just like `publishVcnProps()` in `PhxBringupService.cpp:1792`), leaving `kKextBuild == 36` untouched. |
| **Cross-Kext Telemetry ABI** | `src/phxbringup/PhxTelemetry.h:8-37, 193-221` | `PhxGpuTelemetrySnapshot` (`version = 1`, `PHX_TELEMETRY_FN = "phxGpuTelemetry"`) carries `vramTotalBytes`, `vramUsedBytes`, `gttTotalBytes`, `gttUsedBytes`, `hostUsedBytes`, `totalGpuBusyNs`, `gpuUtilPct`, and per-PID `pids[128]`. | Missing SMU13 clock, temperature, and power fields (`gfxclkMhz`, `socclkMhz`, `memclkMhz`, `gfxTempCentiC`, `socTempCentiC`, `gpuPowerMw`, `socketPowerMw`, `smuBusyPct`). |
| **PhxBringup Telemetry Snapshot** | `src/phxbringup/v2/PhxBringupService.cpp:2158-2164, 2184-2189` | `telemetrySnapshot()` fills `PhxGpuTelemetrySnapshot` from `telemetry_` under `telemetryLock_` (no SMU lock needed). | Does not copy the already-cached `ip::smu13State()` scalars into the snapshot or publish read-only IORegistry mirror properties for `SMCPhxSensor`. |
| **IOAccelerator Statistics** | `src/phxaccel/accel/nvrm-accel.cpp:271-323` | `NVStatistics::writeTelemetryDict()` already publishes `Device Utilization %`, `GPU Activity(%)`, `vramUsedBytes`, `vramFreeBytes`, `inUseVidMemoryBytes`, `inUseSysMemoryBytes`, `gartUsedBytes`, `gartFreeBytes`, `gartSizeBytes` into both `PerformanceStatistics` and `PerformanceStatisticsAccum`! | Missing `GPU Core Clock` (MHz), `GPU Memory Clock` (MHz), `Temperature(C)`, `Total Power(W)` / `GPU Power(mW)` that iStat Menus, Stats, `ioreg`, and GPU monitors read from `IOAccelerator::PerformanceStatistics`. Also relies on submit-timestamp `gpuUtilPct` rather than blending/falling back to SMU `GfxActivity` when HW timestamps are idle. |
| **VirtualSMC Plugin (`SMCPhxSensor`)** | `src/smcphx/SMCPhxSensor.cpp:71, 83-84, 153-236, 296-409` & `src/smcphx/phx_smc_math.h:193-244` | Publishes 7 CPU SMC keys (`PCPC`, `PCPT`, `PSTR` as `sp96`; `TC0D`, `TC0E`, `TC0F`, `TC0P` as `sp78`). Already implements and unit-tests `encodeSp78()`, `encodeSp96()`, and `encodeFlt()`. Already reserves `debug.phx_smc_gpu_temp_mc` (currently `-1`). Strict zero-`wrmsr`, zero-SMU-mailbox, zero-`PhxBringup`-dependency contract. | Registers no GPU temperature (`TG0D`/`TG0P`) or GPU power (`PG0R`/`PCPG`) SMC keys because `PhxBringup` does not publish SMU metrics as IORegistry properties yet (`docs/SMCPHX-SENSOR.md:124-134`). |

### 3.2 Architecture Diagram: Lock-Free Cross-Kext GPU Telemetry Flow

```text
  PhxBringup (v2, kKextBuild=36, owns SMU13 MP1 mailbox exclusively)
    ├── pmTick() [250ms] -> smu13Tick() -> PmState (gfxTemp, socTemp, gfxclk, memclk, vddMw, socMw, socketMw, busy)
    │
    ├──► Path A (IORegistry read-only mirror, throttled 1 Hz, no OSBundleLibraries coupling):
    │      setProperty("phx-pm-gfx-temp-mc",  pm.gfxTemp * 10, 32)   // milli-°C
    │      setProperty("phx-pm-soc-temp-mc",  pm.socTemp * 10, 32)   // milli-°C
    │      setProperty("phx-pm-gpu-mw",       gpuMw,           32)   // mW (vddMw or apuMw - coreMwAvg)
    │      setProperty("phx-pm-socket-mw",    pm.socketMw,     32)   // mW
    │      setProperty("phx-pm-gfxclk-mhz",   pm.gfxclk,       32)   // MHz
    │      setProperty("phx-pm-memclk-mhz",   pm.memclk,       32)   // MHz
    │      setProperty("phx-pm-updates",      pm.updates,      32)   // freshness counter
    │            │
    │            ▼ (1 Hz workloop poll, read-only getProperty() — NO SMU mailbox, NO WRMSR)
    │      SMCPhxSensor.kext (VirtualSMC plugin)
    │        └── Atomics -> VirtualSMC KeyStorage (sorted ascending!):
    │              PCPG (sp96) | PG0R (flt ) | TG0D (sp78) | TG0P (sp78)
    │              └──► Stats, iStat Menus, smc, macOS thermal monitors
    │
    └──► Path B (in-kernel callPlatformFunction "phxGpuTelemetry", additive ABI v2):
           PhxBringup::telemetrySnapshot() -> PhxGpuTelemetrySnapshotV2
             (vramUsed/Free + gpuUtilPct + gfxclkMhz + memclkMhz + gfxTempC + gpuPowerMw)
                 │
                 ▼
           PhxAccel (NMXAccel::NVStatistics::writeTelemetryDict)
             └── IOAccelerator::PerformanceStatistics:
                   "Device Utilization %"   (existing)
                   "GPU Activity(%)"        (existing)
                   "vramUsedBytes"          (existing)
                   "vramFreeBytes"          (existing)
                   "GPU Core Clock"         (NEW: MHz, U32)
                   "GPU Memory Clock"       (NEW: MHz, U32)
                   "Temperature(C)"         (NEW: °C, U32)
                   "Total Power(W)"         (NEW: W, U32, or mW as documented)
                   └──► Activity Monitor (GPU History), Stats, iStat Menus, powermetrics
```

### 3.3 Exact Patch Blueprint 1A — `PhxBringup` Read-Only IORegistry Telemetry Mirror

**Files touched (Stage 2 implementation):** `src/phxbringup/v2/PhxBringupService.h`, `src/phxbringup/v2/PhxBringupService.cpp`.
**Invariants preserved:** `kKextBuild == 36` (`PhxV2Tables.h:26`), `kProps[]` 28-entry Gate G2 parity table untouched, `kSysctls[]` 66-entry live parity table untouched.

1. **Add 1 Hz throttled IORegistry publisher in `PhxBringup` (`PhxBringupService.cpp:1792`, right after `publishVcnProps()`):**
   - Add member `uint32_t lastPmPropTick_ = 0;` and `uint64_t lastPmPropNs_ = 0;` in `PhxBringupService.h`.
   - Add `PhxBringup::publishPmTelemetryProps(const phx::ip::PmState &pm)` called from `refreshSysctls()` (`PhxBringupService.cpp:1792`) at most once per `1000 ms` (so `setProperty()` allocates OSNumber objects at 1 Hz instead of 4 Hz, keeping PM tick overhead negligible and avoiding registry churn).
   - Gate publication on `pm.state == 1 && pm.updates > 0`:
     - `phx-pm-gfx-temp-mc`: `static_cast<uint32_t>(pm.gfxTemp) * 10u` (converts SMU centi-°C `4087` → `40870` milli-°C, matching `debug.phx_smc_temp_mc` units).
     - `phx-pm-soc-temp-mc`: `static_cast<uint32_t>(pm.socTemp) * 10u`.
     - `phx-pm-gpu-mw`: derived GPU rail power in mW — `pm.vddMw` when `pm.vddMw > 0`, or clamped `max(0, pm.apuMw - pm.coreMwAvg)` as fallback (documenting APU shared-rail attribution clearly; on Phoenix `Power[0]` is `VDDCR_VDD` and `Power[1]` is `VDDCR_SOC`).
     - `phx-pm-socket-mw`: `pm.socketMw` (mW).
     - `phx-pm-gfxclk-mhz`: `pm.gfxclk` (MHz).
     - `phx-pm-memclk-mhz`: `pm.memclk` (MHz).
     - `phx-pm-updates`: `pm.updates` (monotonic freshness counter so `SMCPhxSensor` detects stale readings across sleep/wake).
   - Never call `setProperty()` while holding `stateLock_`, `gpuLock_`, `telemetryLock_`, or `smuLock`. `refreshSysctls()` runs on the PM timer thread with no locks held at line 1792 (safe for `setProperty()` allocation).

### 3.4 Exact Patch Blueprint 1B — `SMCPhxSensor` Native GPU Keys (`PG0R`, `PCPG`, `TG0D`, `TG0P`)

**Files touched (Stage 2 implementation):** `src/smcphx/phx_smc_math.h`, `src/smcphx/SMCPhxSensor.cpp`, `tests/test_smcphx.cpp`.
**Invariants preserved:** Zero `wrmsr` instructions, zero SMU/MP1 mailbox accesses, zero `OSBundleLibraries` dependency on `PhxBringup` (plugin still loads and reports CPU sensors if `PhxBringup` is unloaded or `-phxoff`), `readAccess()` remains strictly lock-free (`__atomic_load_n` only).

1. **Pure Validation Helpers (`src/smcphx/phx_smc_math.h` after line 244):**
   - Add `decodeGpuTempMilliC(int32_t milliC)` validating `milliC` within `[kMinSaneMilliC, kMaxSaneMilliC]` (`[-40000, 125000]`), rejecting `0` or `< -40000` as invalid (`SmcNotFound`).
   - Add `decodeGpuPowerMilliW(uint32_t milliW)` clamping to `[0, kMaxSaneMilliW]` (`200 W`).
   - Add `encodeGpuPowerFlt(uint32_t milliW, uint8_t out[4])` calling existing `encodeFlt(static_cast<float>(milliW) / 1000.0f, out)` (IEEE-754 little-endian watts, matching Apple's `PG0R` `flt ` format).
2. **Lazy, Uncoupled `PhxBringup` Lookup (`src/smcphx/SMCPhxSensor.cpp:175-220, 296-352`):**
   - Add `IOService *phxBringup_ {nullptr};` and lock-free atomics:
     - `int32_t gpuTempMilliC {0};`
     - `int32_t gpuTempValid_ {0};`
     - `uint32_t gpuMilliW {0};`
     - `int32_t gpuPowerValid_ {0};`
     - `uint32_t lastPhxUpdates_ {0};`
     - `uint32_t staleTicks_ {0};`
   - In `sample()` (`SMCPhxSensor.cpp:296-351`):
     - If `!phxBringup_`, call `findPhxBringup()` via `IOService::copyMatchingService(IOService::serviceMatching("PhxBringup"))` (non-blocking, zero dependency in `Info.plist`).
     - Read `phx-pm-updates`, `phx-pm-gfx-temp-mc`, and `phx-pm-gpu-mw` via `OSDynamicCast(OSNumber, phxBringup_->copyProperty(...))` (using `copyProperty()` + `release()`, safe against concurrent `setProperty()`).
     - Freshness guard: if `updates == lastPhxUpdates_` for `> 5` consecutive 1 s ticks (e.g., sleep or stalled PM), clear `gpuTempValid_ = 0` and `gpuPowerValid_ = 0` so SMC keys return `SmcNotFound` instead of frozen stale numbers; also check `phxBringup_->isInactive()` and release/re-bind if terminated.
     - Update existing diagnostic sysctl `gPhxSmcGpuTempMc` (`SMCPhxSensor.cpp:71, 83`) with `gpuTempMilliC` when valid (or `-1` when unavailable/stale), plus additive read-only `debug.phx_smc_gpu_mw`.
3. **Sorted AppleSMC Key Registration (`src/smcphx/SMCPhxSensor.cpp:363-409`):**
   - **Critical VirtualSMC invariant:** `KeyStorage` requires strictly ascending 32-bit `SMC_KEY` order (`addKey()` appends without sorting!).
   - Exact ascending order combining existing 7 CPU keys + 4 new GPU keys:
     1. `PCPC` (`0x50435043`, `sp96`, 2 B) — CPU Package Power (existing)
     2. `PCPG` (`0x50435047`, `sp96`, 2 B) — **NEW:** GPU Package Power (Stats / iStat Menus Intel-style iGPU power key)
     3. `PCPT` (`0x50435054`, `sp96`, 2 B) — CPU Package Total Power (existing)
     4. `PG0R` (`0x50473052`, `flt `, 4 B) — **NEW:** GPU Rail Power in Watts (Apple standard GPU power key read by Stats / iStat Menus)
     5. `PSTR` (`0x50535452`, `sp96`, 2 B) — System Total Power (existing)
     6. `TC0D` (`0x54433044`, `sp78`, 2 B) — CPU Die Temp (existing)
     7. `TC0E` (`0x54433045`, `sp78`, 2 B) — CPU Temp (existing)
     8. `TC0F` (`0x54433046`, `sp78`, 2 B) — CPU Temp (existing)
     9. `TC0P` (`0x54433050`, `sp78`, 2 B) — CPU Proximity Temp (existing)
     10. `TG0D` (`0x54473044`, `sp78`, 2 B) — **NEW:** GPU Die Temp (read by Stats, iStat Menus, `smctemp`)
     11. `TG0P` (`0x54473050`, `sp78`, 2 B) — **NEW:** GPU Proximity Temp (fallback key for AppleSMC clients)
   - Verify sort order at compile time with `static_assert(kPCPC < kPCPG && kPCPG < kPCPT && kPCPT < kPG0R && kPG0R < kPSTR && kPSTR < kTC0D && kTC0P < kTG0D && kTG0D < kTG0P)`.
   - Both `GpuTempValue::readAccess()` and `GpuPowerValue::readAccess()` return `SmcNotFound` whenever `gpuTempValid_ == 0` / `gpuPowerValid_ == 0` (never fabricating `0 °C` or `0 W` when `PhxBringup` is absent).

### 3.5 Exact Patch Blueprint 1C — `IOAccelerator` `PerformanceStatistics` Extension (`PhxBringup` ↔ `PhxAccel`)

**Files touched (Stage 2 implementation):** `src/phxbringup/PhxTelemetry.h`, `src/phxbringup/v2/PhxBringupService.cpp`, `src/phxaccel/accel/nvrm-accel.cpp`.

1. **Backward-Compatible Snapshot Extension (`src/phxbringup/PhxTelemetry.h:9-37`):**
   - Keep `PhxGpuTelemetrySnapshot` (`PHX_TELEMETRY_ABI_VERSION == 1`) layout **100% binary-compatible** for existing callers so mismatched kexts never corrupt memory.
   - Define an additive platform function `PHX_TELEMETRY_SMU_FN = "phxGpuSmuTelemetry"` (`PHX_TELEMETRY_SMU_ABI_VERSION = 1`) carrying a compact 64-byte fixed struct:
     ```cpp
     struct PhxGpuSmuTelemetry {
         uint32_t version;       // 1
         uint32_t valid;         // 1 when smu13State().state == 1 && updates > 0
         uint32_t gfxclkMhz;     // pm.gfxclk
         uint32_t gfxclkAvgMhz;  // pm.gfxclkAvg
         uint32_t socclkMhz;     // pm.socclk
         uint32_t memclkMhz;     // pm.memclk
         uint32_t gfxBusyPct;    // pm.busy (0..100)
         uint32_t gfxTempCentiC; // pm.gfxTemp (e.g. 4087 -> 40.87 C)
         uint32_t socTempCentiC; // pm.socTemp
         uint32_t gpuPowerMw;    // pm.vddMw (VDDCR_VDD mW)
         uint32_t socPowerMw;    // pm.socMw
         uint32_t socketPowerMw; // pm.socketMw
         uint32_t throttler;     // pm.throttler
         uint32_t stapmCurW;     // pm.stapmCurMw (Watts; see SMU13-POWER-LEVELING.md)
         uint64_t reserved;      // 0
     };
     static_assert(sizeof(PhxGpuSmuTelemetry) == 64, "PhxGpuSmuTelemetry v1 is 64 bytes");
     ```
   - Why a separate `callPlatformFunction("phxGpuSmuTelemetry")` instead of changing `PhxGpuTelemetrySnapshot`: avoids breaking `static_assert(PHX_TELEMETRY_ABI_VERSION == 1)` in `PhxV2Tables.h:311` and allows `PhxAccel` and `PhxBringup` to be upgraded independently (if `PhxBringup` is older, `callPlatformFunction` returns `kIOReturnUnsupported` and `PhxAccel` gracefully omits the SMU keys).
2. **Handler in `PhxBringup::callPlatformFunction()` (`src/phxbringup/v2/PhxBringupService.cpp:2184-2190`):**
   - Match `fn->isEqualTo(PHX_TELEMETRY_SMU_FN)`, read `ip::smu13State()` (no mailbox I/O, no lock contention), fill `PhxGpuSmuTelemetry`, and return `kIOReturnSuccess`.
3. **Publish into `PerformanceStatistics` in `NVStatistics::writeTelemetryDict()` (`src/phxaccel/accel/nvrm-accel.cpp:279-309`):**
   - After writing the existing VRAM/GART/utilization keys (lines 300–308):
     - Query `nmxQuerySmuTelemetry(fAccel, &smu)`.
     - If `smu.valid == 1`:
       - Compute effective utilization: `uint32_t effUtil = snap.gpuUtilPct > 0 ? snap.gpuUtilPct : smu.gfxBusyPct;` (keeps accurate per-submit utilization while ensuring SMU-reported busy % is visible for video/display workloads).
       - `setU32("Device Utilization %", effUtil);`
       - `setU32("GPU Activity(%)", effUtil);`
       - `setU32("GPU Core Clock", smu.gfxclkMhz);` (matches AMD/Intel Apple `IOAccelerator` key name read by Stats & iStat Menus)
       - `setU32("GPU Memory Clock", smu.memclkMhz);`
       - `setU32("Temperature(C)", smu.gfxTempCentiC / 100u);`
       - `setU32("Total Power(W)", (smu.socketPowerMw + 500u) / 1000u);`
       - `setU32("GPU Power(mW)", smu.gpuPowerMw);`
   - **Existing Activity Monitor compatibility (`nvrm-accel.cpp:231-265, 295-309, 400-414`):** `NMXTelemetrySubmitter` (`accumulatedGPUTime`, `vramUsedBytes`) and `describeDriverAllocations()` (`PhxVRAM`/`PhxGTT`) already wire per-process GPU time and memory into Activity Monitor; adding `GPU Core Clock`, `GPU Memory Clock`, `Temperature(C)`, and `Total Power(W)` completes the native `IOAccelerator::PerformanceStatistics` dictionary without touching `IOReportLegend` or `IOGraphicsAccelerator2` ABI.

---

## 4. Deep Read-Only Audit & Patch Blueprint: Logarithmic / Gamma-2.2 PWM Backlight Curve (`PhxAccel`)

### 4.1 Current State Audit (`file:line`)

| File & Lines | Current Implementation | UX Problem |
|---|---|---|
| `src/phxaccel/accel/phxfb.cpp:342-355` | DCN 3.1.4 `PWRSEQ0` (`0x34c0 + 0x2f19/2f1b/2f1c`) + `PWRSEQ1` (`+0x6c`). Logical slider range `0..kBlMax` (`kBlMax = 1024`), `kBlMinUser = 1`, `kBlDefaultUser = 512`. | Firmware configures 12-bit PWM period (`period = 4000`, `bits = 12`). |
| `src/phxaccel/accel/phxfb.cpp:2997-3028` | **`backlightWrite(level)`** computes linear duty fraction: `frac = (uint64_t)level * 0x10000 / kBlMax; if (level && frac < 0x10000 / 100) frac = 0x10000 / 100;`. **`backlightRead(&level)`** computes linear inverse: `l = (cntl & 0xffff) * kBlMax / full;`. | Human brightness perception follows Stevens' power law / Weber–Fechner (`L ~ x^2.2`). With linear PWM, slider step `10%` (`level = 102`) produces `10%` optical luminance (~`40%` perceived brightness!), so the bottom 30% of macOS brightness keys jump harshly from blindingly bright to dark while the top 50% (50% → 100%) looks nearly identical. |
| `src/phxaccel/accel/phx_backlight_power.h:46-240` | Pure freestanding `phx::backlight::PowerState` separating `userBrightness_` from transient `0` (sleep/blank) and hardware adoption. | Stores and emits logical `level` (`0..1024`). Has no perceptual curve mapper, no inverse adoption mapper, and no smooth transition stepper. |
| `src/phxaccel/accel/phxfb.cpp:4635-4671` | `PhxBacklight::setDisplay()` advertises `gIODisplayBrightnessKey`, `gIODisplayLinearBrightnessKey`, and `gIODisplayUsableLinearBrightnessKey` all with range `0..1024`; `doIntegerSet()` treats all three identically via `fFB->backlightSet(value)`. | Note: macOS `CoreBrightness` prefers `gIODisplayLinearBrightnessKey` when exposed and applies its own perceptual curve *only* if `IODisplayLinearBrightness` is a true linear-luminance domain, OR maps slider steps roughly linearly when `brightness` is used. Therefore, the curve MUST be **selectable and testable** (gamma-2.2 default for `brightness`, with optional bypass or runtime knob `debug.phxfb_bl_curve`) and must distinguish `gIODisplayBrightnessKey` vs. `gIODisplayLinearBrightnessKey` carefully! |

### 4.2 Mathematical Specification: Pure Integer Gamma-2.2 Perceptual Curve + Anti-Flicker Floor

Because `src/phxaccel/accel/phx_backlight_power.h` is compiled into `-nostdinc` XNU kernel code with **no floating-point (`-mno-sse` / kernel FPU discipline) and no `libm`**, the curve MUST use pure 64-bit integer arithmetic with zero FPU instructions.

#### Forward Mapping: Logical `level ∈ [0, 1024]` → 16.16 Duty Fraction `frac ∈ [0, 0x10000]`

1. **Blank / Sleep (`level == 0`)**:
   - Returns `frac = 0` strictly (preserves AppleBacklightDisplay sleep-to-black behavior).
2. **Minimum Anti-Flicker Floor (`minDutyFrac`)**:
   - Many laptop eDP LED drivers flicker or drop out below ~0.8–1.5% PWM duty cycle (`period = 4000` → `1.0%` is `40` ticks; `1.2%` is `48` ticks).
   - Define configurable `kDefaultMinDutyFrac = 0x10000 / 100` (`655`, i.e., `1.0%`, matching existing `phxfb.cpp:3013`) with safe clamp `[0x10000 / 200, 0x10000 / 20]` (`0.5%..5.0%`).
3. **Perceptual Gamma-2.2 Curve via 33-Entry Piece-Wise Linear LUT (`2^5` segments, `step = 32`)**:
   - Normalized input $u = \text{level} / 1024 \in [0, 1]$.
   - Exact perceptual curve with non-zero floor $f_{\min}$:
     $$f(u) = f_{\min} + (1 - f_{\min}) \cdot u^{2.2}$$
   - Precomputed 33-entry `uint16_t kGamma22Lut[33]` for $i \in \{0..32\}$ where $y_i = \text{round}(65536 \cdot (i/32)^{2.2})$ (capped at `65536` in `uint32_t`):
     - `i=0 (0%)`: `0` → with floor: `655` (`1.0%` duty)
     - `i=4 (12.5%)`: `676` (`1.03%`) → with floor: `1324` (`2.02%` duty)
     - `i=8 (25.0%)`: `3104` (`4.74%`) → with floor: `3728` (`5.69%` duty)
     - `i=16 (50.0%)`: `14264` (`21.76%`) → with floor: `14776` (`22.55%` duty)
     - `i=24 (75.0%)`: `34818` (`53.13%`) → with floor: `35125` (`53.60%` duty)
     - `i=32 (100.0%)`: `65536` (`100.00%`) → `65536` (`100.00%` duty)
   - Linear interpolation between `kGamma22Lut[idx]` and `kGamma22Lut[idx + 1]` where `idx = level >> 5`, `rem = level & 31`:
     ```cpp
     const uint32_t y0 = kGamma22Lut[idx];
     const uint32_t y1 = kGamma22Lut[idx + 1];
     const uint32_t curve = y0 + (((y1 - y0) * rem + 16u) >> 5);
     const uint32_t span = 0x10000u - minDutyFrac;
     uint32_t frac = minDutyFrac + static_cast<uint32_t>((static_cast<uint64_t>(span) * curve + 0x8000u) >> 16);
     ```
   - **Mathematical Guarantees (host-testable under ASan+UBSan):**
     - **Zero FPU instructions** (pure integer shifts/multiplies).
     - **Strict monotonicity**: `level1 < level2` ⇒ `frac(level1) <= frac(level2)` across all `1..1024`, with max interpolation error `< 0.04%` vs. true `pow(u, 2.2)`.
     - **Exact endpoints**: `level == 0 -> 0`, `level == 1 -> >= minDutyFrac`, `level == 1024 -> 0x10000`.
     - **Fine low-end resolution**: On a 12-bit PWM (`period = 4000`), slider `1..16` (first brightness key press, ~6.25%) maps to `~1.2%` duty (`49` PWM counts) instead of `6.25%` (`250` PWM counts) — giving macOS-like gentle low-brightness steps in dark rooms.

#### Inverse Mapping (for Boot Hardware Adoption): 16.16 Duty Fraction → Logical `level ∈ [0, 1024]`

When `PhxAMDFB::start()` (`phxfb.cpp:4834-4844`) calls `backlightRead(&bl)` and passes it to `fBlPower.adopt(bl, blReadable)`, the raw firmware PWM duty must be mapped through the **exact inverse** of `levelToDutyFrac()` (binary search over `1..1024`, 10 iterations, zero FPU, O(log N)):
- If firmware left PWM at 100% (`0x10000`), inverse yields `1024`.
- If firmware left PWM at 22.5% (`14776`), inverse yields `512` (50% slider) instead of `230` (22%), preventing a visible brightness jump on first touch of the brightness slider or after display wake.

#### Smooth Step Transitions (Optional Anti-Jump Ramp)

To eliminate harsh single-frame luminance jumps on wake or large slider clicks (while never blocking `fBlLock` for long):
- Add a pure freestanding `RampPlanner` helper in `phx_backlight_power.h` that splits a large delta `|targetFrac - currentFrac|` into `N <= 16` bounded perceptual steps (e.g., `16` steps × `4 ms` = `64 ms` total, or `1` immediate step when `target == 0` for instant sleep blanking or when `|delta| <= 1` key step).
- Crucially, **`PhxAMDFB` must perform timed ramp steps on a workloop timer (`IOTimerEventSource`) rather than calling `IOSleep()` under `fBlLock`**, and any newer `userSet()` or `power(false)` cancels the in-flight ramp immediately.

### 4.3 Exact `file:line` Patch Map for `PhxAccel` Backlight Curve

| File & Lines | Change | Notes & Safety Gate |
|---|---|---|
| `src/phxaccel/accel/phx_backlight_power.h:46-84` | Add `enum class CurveMode : uint8_t { kLinear = 0, kGamma22 = 1 };`, `kGamma22Lut[33]`, `levelToDutyFrac(level, maxLevel, curve, minDutyFrac)`, `dutyFracToLevel(frac, maxLevel, curve, minDutyFrac)`, and `RampState` (pure integer, zero FPU, zero libc). | Compiles identically in `-nostdinc` kext and host ASan+UBSan `tests/test_phx_backlight_power.cpp`. |
| `src/phxaccel/accel/phx_backlight_power.h:270-297` | Append ` curve=<0\|1> floor=<minDutyFrac>` to `formatDiag()` (at the end of `PhxFBBacklightDiag` so all existing field names stay stable for Stage 2 acceptance scripts). | Preserves existing `user=... active=... pwr=...` contract. |
| `src/phxaccel/accel/phxfb.cpp:350-356, 358-420` | Add `SYSCTL_INT(_debug, OID_AUTO, phxfb_bl_curve, CTLFLAG_RW \| CTLFLAG_LOCKED, &gBlCurveMode, 0, ...)` (default `1` = Gamma-2.2, `0` = legacy linear rollback) and boot-arg `-phxbllinear` to force linear at boot if needed. | Instant runtime rollback via `sysctl -w debug.phxfb_bl_curve=0` without reboot or kext rebuild. |
| `src/phxaccel/accel/phxfb.cpp:2997-3028` | Update `backlightRead()` to return logical level via `dutyFracToLevel()` using the active curve; update `backlightWrite()` to replace line `3012-3013` linear `frac = level * 0x10000 / kBlMax` with `levelToDutyFrac(level, kBlMax, activeCurve, kDefaultMinDutyFrac)`. | Preserves PWRSEQ0 + PWRSEQ1 lock/write/unlock/REG_UPDATE_PENDING sequence (`phxfb.cpp:3015-3026`) untouched. |
| `src/phxaccel/accel/phxfb.cpp:4645-4671` | In `PhxBacklight::doIntegerSet()`, distinguish whether CoreBrightness sent `gIODisplayLinearBrightnessKey` (already gamma-encoded by CoreBrightness on some macOS builds) vs. `gIODisplayBrightnessKey` (perceptual slider) — log the active key via `PhxLastParam` (already tracked at line 4662!) during Stage 2 validation to confirm macOS does not double-apply gamma when `gIODisplayLinearBrightnessKey` is written. | **Important Stage 2 verification item:** if live macOS `CoreBrightness` sends already-gamma-curved values on `gIODisplayLinearBrightnessKey`, apply `kGamma22` only to `gIODisplayBrightnessKey` and keep `gIODisplayLinearBrightnessKey` linear (or use `debug.phxfb_bl_curve=2` for auto-per-key mode). |
| `tests/test_phx_backlight_power.cpp` | Add ASan+UBSan unit tests proving: zero-level → 0 duty, anti-flicker floor clamping, strict monotonicity across all `0..1024`, round-trip `dutyFracToLevel(levelToDutyFrac(x)) == x` (±1 LSB), gamma-2.2 midpoint ≈ 22.5% duty, linear compatibility mode, and sleep/wake ramp cancellation. | 100% offline host-verified before any kext build. |

---

## 5. Verification & Stage 2 Hardware Acceptance Checklist

### 5.1 Completed Offline Verification (This Deliverable)

| Check | Command | Result |
|---|---|---|
| Unit test suite | `nice -n 15 python3 -m unittest -v tests/test_nullarc_power_profile.py` | **29/29 PASS** (parsers, ThinkBook/generic profiles, EPP `< 96` rejection, all 7 fault sysctls, fault drift, kill-switch, unreadable kill-switch fail-closed, safe boot, thermal guard, SDMA0/GFXOFF gating, DRR refresh gating, hysteresis debounce, LaunchDaemon plist XML) |
| Live read-only status | `python3 tools/nullarc_power_profile.py --status --json` | PASS (`AC`, `100%`, `120 Hz`, 7/7 faults zero, `0` writes) |
| Live read-only dry-run | `python3 tools/nullarc_power_profile.py --once --dry-run` | PASS (`0` planned changes vs. ThinkBook 50 W baseline, `0` writes) |
| Battery profile dry-run simulation | `python3 tools/nullarc_power_profile.py --once --dry-run --profile battery --allow-gfxoff --manage-refresh` | PASS (plans exact CPU/GPU battery downclock; suppresses GFXOFF & DRR cleanly; `0` writes) |

### 5.2 Stage 2 Live Acceptance Gate (Requires Explicit Owner Approval — NOT Executed Here)

1. **Adaptive Profile Daemon**:
   - Stage `tools/nullarc_power_profile.py` to `/Library/Application Support/Nullarc/` and review `--emit-plist` output with `--dry-run` first.
   - Verify plug/unplug detection and 3-sample debounce over 60 s in `--dry-run` logs before ever enabling `--apply`.
   - Rollback: `sudo touch /Users/Shared/gpu/phxpowerprofile-off` (instant fail-closed disable, also stops `KeepAlive.PathState` LaunchDaemon).
2. **Native GPU Sensors (`SMCPhxSensor` + `PhxBringup` + `PhxAccel`)**:
   - Confirm `kKextBuild == 36` unchanged, Gate G2 `test_v2_abi_parity` PASS, `test-smcphx` PASS, and `src/smcphx/build.sh` zero-`wrmsr` gate PASS.
   - Verify `smc -k TG0D -r`, `smc -k PG0R -r`, `ioreg -rc NMXAccel | grep "GPU Core Clock"`, Activity Monitor GPU History, and Stats/iStat Menus match `sysctl debug.phx_pm_*`.
3. **Logarithmic Backlight Curve (`PhxAccel`)**:
   - Verify `PhxLastParam` under macOS brightness keys (`brightness` vs. `linear-brightness`) to confirm no double-gamma occurs.
   - Sweep brightness from step 1 to step 16 in a dark room: confirm smooth perceptual steps, zero panel flicker at minimum step, clean sleep-to-black (`0`) and wake-to-user-level restore.
   - Rollback: `sudo sysctl -w debug.phxfb_bl_gamma=0` (runtime) or `-phxbllinear` boot-arg.

---

## 6. Appendix: Stage 2 Implementation & Offline Verification (Item 147)

> **Validation Scope:** 100% offline code implementation, ASan+UBSan unit tests, and full x86_64 kext compile + K1–K5 / symbol / disassembly audits. Zero live system files, kexts, EFI, AuxKC, NVRAM, or GPU workloads were touched.

### 6.1 Implemented Components

1. **1 Hz Read-Only GPU Telemetry Mirror (`PhxBringup` v2, `kKextBuild == 36` preserved)**:
   - `src/phxbringup/v2/PhxBringupService.h`, `src/phxbringup/v2/PhxBringupService.cpp`:
     - Added `publishPmTelemetryProps(const phx::ip::PmState &pm)` called unlocked from `refreshSysctls()` at most once per `1000 ms` (gated on `pm.state == 1 && pm.updates > 0` and advancing `pm.updates`, zero extra SMU mailbox traffic).
     - Publishes additive IORegistry mirror properties outside the 28-entry Gate G2 parity table (`kProps[]` and 66-entry `kSysctls[]` untouched): `phx-pm-gfx-temp-mc`, `phx-pm-soc-temp-mc`, `phx-pm-gpu-mw`, `phx-pm-socket-mw`, `phx-pm-gfxclk-mhz`, `phx-pm-memclk-mhz`, `phx-pm-updates`.
     - Added additive `callPlatformFunction("phxGpuSmuTelemetry")` (`PhxGpuSmuTelemetry`, 64 B, ABI v1) in `src/phxbringup/PhxTelemetry.h` and `PhxBringup::smuTelemetrySnapshot()` while keeping `PhxGpuTelemetrySnapshot` (`PHX_TELEMETRY_ABI_VERSION == 1`) 100% binary-compatible.
2. **Native GPU AppleSMC Keys (`SMCPhxSensor.kext`, 0 `wrmsr`, 0 SMU lock coupling)**:
   - `src/smcphx/phx_smc_math.h`, `src/smcphx/SMCPhxSensor.cpp`:
     - Lazily locates `PhxBringup` via `IOService::copyMatchingService()` (zero `OSBundleLibraries` dependency; plugin still loads and serves CPU keys if `PhxBringup` is unloaded or `-phxoff`).
     - Reads `phx-pm-updates`, `phx-pm-gfx-temp-mc`, and `phx-pm-gpu-mw` via `copyProperty()` + `release()` with a 5-tick freshness watchdog (`GpuMirrorFreshness`) so stale readings across sleep/stall answer `SmcNotFound` instead of frozen values.
     - Exposes 4 new GPU AppleSMC keys in strictly ascending VirtualSMC `KeyStorage` order (`OSSwapInt32` compile-time `static_assert` verified) alongside the existing 7 CPU keys (`PCPC`, `PCPT`, `PSTR`, `TC0D`, `TC0E`, `TC0F`, `TC0P`):
       - `PCPG` (`sp96`, 2 B): GPU package/rail power (W)
       - `PG0R` (`flt `, 4 B): GPU rail power (IEEE-754 little-endian W, pure-integer encoder, 0 FPU/SSE instructions)
       - `TG0D` (`sp78`, 2 B): GPU die temperature (°C)
       - `TG0P` (`sp78`, 2 B): GPU proximity temperature (°C)
     - Populates read-only diagnostic sysctls `debug.phx_smc_gpu_temp_mc` and `debug.phx_smc_gpu_mw` (`-1` when unavailable/stale).
3. **`IOAccelerator` `PerformanceStatistics` GPU Telemetry (`PhxAccel`)**:
   - `src/phxaccel/accel/nvrm-accel.cpp`:
     - `NVAccel::queryPhxSmuTelemetry()` queries `phxGpuSmuTelemetry` and `NVStatistics::writeTelemetryDict()` publishes `GPU Core Clock`, `GPU Core Clock(MHz)`, `GPU Memory Clock`, `Temperature(C)`, `Total Power(W)`, and `GPU Power(mW)` alongside existing VRAM/GART/utilization keys, blending SMU `GfxActivity` fallback when submit timestamps are idle.
4. **Pure-Integer Perceptual Gamma-2.2 Backlight Curve (`PhxAccel`)**:
   - `src/phxaccel/accel/phx_backlight_power.h`, `src/phxaccel/accel/phxfb.cpp`:
     - Added pure 64-bit integer (zero FPU/SSE) 33-entry piece-wise linear LUT `kGamma22Lut[33]`, `levelToDutyFrac()`, and O(log N) binary-search inverse `dutyFracToLevel()`, preserving `0 -> 0` blank/sleep invariance, `1 -> >= 1.0%` anti-flicker floor (`655 / 65536`), strict monotonicity across `0..1024`, exact `1024 -> 65536` endpoint, and Item #38 user-vs-transient `fBlLock` separation.
     - Added runtime toggle `debug.phxfb_bl_gamma` (`1` = Gamma-2.2 default, `0` = legacy linear rollback) and boot-arg `-phxbllinear`, plus `curve=<0|1> floor=<minDutyFrac>` suffix in `PhxFBBacklightDiag`.

### 6.2 Gamma-2.2 Verification Table (12-bit PWM, `period = 4000`, `floor = 655 = 1.00%`)

| Logical Level | Slider % | Linear Duty (16.16 / %) | Gamma-2.2 Duty (16.16 / %) | 12-bit PWM Count | Inverse Adoption |
|---:|---:|---:|---:|---:|---:|
| `0` | 0.0% | `0` (0.00%) | `0` (0.00%) | `0` | `0` |
| `1` | 0.1% | `655` (1.00%) | `656` (1.00%) | `40` | `1` |
| `64` | 6.2% | `4096` (6.25%) | `801` (1.22%) | `49` | `64` |
| `128` | 12.5% | `8192` (12.50%) | `1324` (2.02%) | `81` | `128` |
| `256` | 25.0% | `16384` (25.00%) | `3728` (5.69%) | `228` | `256` |
| `512` | 50.0% | `32768` (50.00%) | `14775` (22.54%) | `902` | `512` |
| `768` | 75.0% | `49152` (75.00%) | `35110` (53.57%) | `2143` | `768` |
| `896` | 87.5% | `57344` (87.50%) | `49021` (74.80%) | `2992` | `896` |
| `1024` | 100.0% | `65536` (100.00%) | `65536` (100.00%) | `4000` | `1024` |

### 6.3 Offline Test & Kext Audit Matrix

| Gate | Command | Result |
|---|---|---|
| SMCPhxSensor math & GPU mirror | `nice -n 15 make -j2 test-smcphx` | **PASS** (ASan+UBSan; CPUID, k10temp, RAPL, sp78/sp96/flt, pure-int PG0R bit-exactness, freshness expiry, 11-key ascending order) |
| Display & backlight suite | `nice -n 15 make -j2 test-display build/tests/test_phx_backlight_power && ./build/tests/test_phx_backlight_power` | **PASS** (ASan+UBSan; 6,477 backlight checks: Gamma-2.2 monotonicity, `<0.05%` error, floor, `0->0`, inverse round-trip, Item #38 state machine & `phxfb.cpp` wiring) |
| Telemetry ABI & helpers | `nice -n 15 make -j2 build/tests/test_phx_telemetry && ./build/tests/test_phx_telemetry` | **PASS** (ASan+UBSan; `PhxGpuSmuTelemetry` 64 B ABI v1, power fallback, utilization blending) |
| PhxBringup core + Gate G2 | `nice -n 15 make -j2 test-core` | **PASS** (40/40 ASan+UBSan tests; `kKextBuild == 36`, 66 sysctls & 28 `kProps[]` intact) |
| PhxBringup v2 kext K1–K5 audit | `nice -n 15 make -j2 kext-v2-compile kext-v2-bundle KERNEL_SDK=...` | **PASS** (`kKextBuild=36`, max frame `904 B <= 1024 B`, `0` C++/STL imports, 395/395 live KC exports, codesign `--deep --strict` PASS) |
| PhxAccel.kext offline build | `nice -n 15 sh src/phxaccel/build.sh ...` | **PASS** (0 FP/SSE in `backlightRead`/`backlightWrite`, 0 C++/STL imports, codesign `--deep --strict` PASS) |
| SMCPhxSensor.kext offline build | `nice -n 15 sh src/smcphx/build.sh --sdk ...` | **PASS** (`0` `wrmsr` instructions, `0` FP/SSE in `GpuPowerFltValue`, `0` `PhxBringup` imports, max frame `104 B <= 1024 B`, codesign `--deep --strict` PASS) |
| Privacy audit | `python3 .github/scripts/privacy_audit.py --diff origin/main` | **0 violations** |
