# Item 251 — Native macOS telemetry interfaces in `PhxAccel.kext` and `SMCPhxSensor.kext`

Status: **offline implementation, offline kext builds, host tests and staging bundle only**
(no live kext, AuxKC, EFI, NVRAM or `/Library/Extensions` mutation; no hardware acceptance claim).

Goal: unmodified upstream monitoring apps (official `Stats.app`, macOS Activity Monitor,
iStat Menus) work on ThinkBook 16 G6+ AHP (Ryzen 7 8845H + Radeon 780M) without patching them.

## Schemas verified against `exelban/stats` v3.1.5

* `Modules/GPU/reader.swift`:
  * reads `PerformanceStatistics["In use system memory"]` as `Int` bytes;
  * reads `sysctlbyname("iogpu.wired_limit_mb")` as the MiB limit;
  * `ProcessReader.readClients()` iterates `kIOServicePlane` children of every `IOAccelerator`
    and `parseClient()` requires `IOUserClientCreator` (`"pid <pid>, <name>"`) and `AppUsage`
    (`[[String: Any]]`, each dict carrying `accumulatedGPUTime` as `NSNumber` uint64 ns). Times are
    summed and `queues` is `times.count`.
* `Modules/Sensors/values.swift`: `TG0D` (GPU diode), `TG0P` (GPU proximity), `PCPG`
  (GPU power), `PG0R` (GPU power), all `Platform.all`.
* `SMC/smc.swift` `getValue()`: decodes AppleSMC keys by the advertised key type
  (`sp78`, `sp96`, `flt `, ...).

## Implementation

### `PhxAccel.kext` (`src/phxaccel/accel/nvrm-accel.cpp`)

* `NVStatistics::writeTelemetryDict()` now adds `"In use system memory"` = active VRAM bytes
  (`snap.vramUsedBytes`, the same quantity bounded by the 4096 MiB VRAM ceiling; GART/host system
  memory stays in `inUseSysMemoryBytes`). All existing `PerformanceStatistics` /
  `PerformanceStatisticsAccum` keys are preserved.
* Top-level read-only sysctl `iogpu.wired_limit_mb` (`SYSCTL_NODE(, OID_AUTO, iogpu, ...)` +
  `SYSCTL_PROC(_iogpu, OID_AUTO, wired_limit_mb, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, ...)`),
  derived from the PhxBringup VRAM total in MiB (`4096` fallback when telemetry is not up yet).
  Registered in `nvaccelInstallSysctl()`; unregistered child-then-node in `NVAccel::stop()` and
  `_stop()`. The live host has no `iogpu` sysctl (`sysctl iogpu` -> unknown oid).
* `NMXTelemetrySubmitter` (an `IOAccelSubmitter2` -> `IOUserClient` child of the accelerator) now
  publishes `AppUsage` as an `OSArray` of one `OSDictionary` with `"accumulatedGPUTime"`
  (`OSNumber`, 64-bit ns) in addition to the existing flat properties. The array is materialized
  only on the existing 500 ms telemetry tick and only when the value changed; the submit/retire
  path in `PhxBringup` performs no allocation. The published value is clamped monotonic
  (`monotonicAccumulatedGpuNs`) so a tracker slot reset / PID reuse can never move Stats' delta
  backwards. `IOUserClientCreator` is formatted by `formatUserClientCreator()`.
* Pure schema helpers live in `src/phxaccel/accel/phx_telemetry_compat.h` and are host-tested.

### `SMCPhxSensor.kext` (`src/smcphx/`)

The Item 147 baseline already exported the 11 AppleSMC keys; Item 251 preserves them and tightens
the GPU contract:

* `TG0D` / `TG0P`: `sp78`, GPU temperature sanitized to `[0, 120] °C` (0/negative sentinels
  rejected; over-range clamped to 120 °C).
* `PCPG` / `PG0R`: `flt ` (little-endian IEEE-754 Watts), clamped to `[0, 200] W`.
* CPU keys unchanged (`PCPC`/`PCPT`/`PSTR` `sp96`; `TC0D`/`TC0E`/`TC0F`/`TC0P` `sp78`).
* Strict **0 `wrmsr`**, 0 SMU mailbox, single `configWrite32` (SMN index latch) contract enforced
  by `src/smcphx/build.sh` and `tests/test_item251_native_telemetry.py`.
* Version bumped to `1.1.0`.

### `PhxBringup.kext`

**Untouched** — `kKextBuild` remains `36`. The existing telemetry snapshot ABI v1 and the 1 Hz
`phx-pm-*` IOReg mirror already supply every value needed.

## Verification (offline)

* Host tests: `test_phx_telemetry` (ASan/UBSan), `test_smcphx` (ASan/UBSan),
  `tests/test_item251_native_telemetry.py`.
* Offline kext builds: `src/phxaccel/build.sh` and `src/smcphx/build.sh --sdk <MacKernelSDK>`
  under `nice -n 15`; `codesign --verify --deep --strict`; 0 unresolved kernel symbols; 0 `wrmsr`
  in the `SMCPhxSensor` disassembly.
* Full `tools/nullarc_offline_ci.py` and `.github/scripts/privacy_audit.py` (0 violations).
* Offline staging bundle: `/Users/Shared/nullarc-telemetry-stage-20261222/` with
  `install-telemetry-stage.sh` / `rollback-telemetry-stage.sh` (`--dry-run` verified, `rc=0`).
  `PhxAccel.kext` belongs in `/Library/Extensions` (AuxKC rebuild); `SMCPhxSensor.kext` belongs in
  `EFI/OC/Kexts` (VirtualSMC plugin). `NMTrustList.kext` is unchanged because no userland dylib
  changed.
