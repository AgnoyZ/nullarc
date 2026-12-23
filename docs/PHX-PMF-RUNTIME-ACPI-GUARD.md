# PhxPMF Runtime Native ACPI Guard (Item 245 / Item 248)

Status: **offline implementation and tests only.** No kext was installed or loaded, no EFI/AuxKC/NVRAM,
sysctl or LaunchDaemon on the live host was modified, and no reboot was scheduled. The kext change is
confined to `src/phxcppc/` (`PhxCPPC.kext`, `kKextBuild=36` and `src/phxbringup/` are untouched).

**Item 248 follow-up (Wave 13B S2-1 live findings):** `PhxCPPC.kext` is now `1.0.4` and caches
`debug.phx_pmf_dytc_status` (5000 ms TTL, refreshed after every successful DYTC apply) so a slow
0.27–3.63 s `VPC0.DYTC(2)` ACPI call no longer stalls unrelated PMF sysctls; `phx-power-tune --watch`
is load-gated (`socket_mw >= PMF_LOAD_MIN_MW`, default 25 W), debounced (`PMF_ANOMALY_STREAK`),
cooldown-spaced (`PMF_HEAL_COOLDOWN_S`, default 30 s) and never reads `debug.phx_pmf_dytc_status`.

**Item 267 follow-up (CB-01 ACPI deep RCA):** `PhxPmfCore` DYTC v5 decode/query now matches
Linux `ideapad-laptop.c` (`DYTC(0)` QUERY, `DYTC(2)` GET; function `[11:8]`, mode `[15:12]`), and
`debug.phx_pmf_dytc_reassert` accepts the strict OEM-mode whitelist `{0=noop, 1=DUAP, 2=DUPF,
3=DUBT}` mapped to fixed ASL-verified DYTC SET words. CB-01's OEM power path is the 27-byte `XSMU`
packet sent by `VPC0.TCAM`/`DYTC` (tags `0x2E/0x26/0x27/0x2C/0x22`), not the 17-byte `ALIB(0x0C)`
tags `0x05/0x06/0x07` (a proven no-op for `StapmCurrentLimit`); `debug.phx_pmf_alib_mw` and its
17-byte encoder remain unchanged for backward compatibility with existing callers and tests.

## 1. Hardware evidence (ThinkBook 16 G6+ AHP, Ryzen 7 8845H / Phoenix 1, Radeon 780M)

- The owner confirmed the **original 100 W adapter**. `SMCBatteryManager` reports
  `AppleSmartBattery.AdapterDetails.Watts = 60` as a virtual/default value; it must not be used to cap AC
  power. The daemon therefore ignores `Watts` completely and uses `ExternalConnected` / `pmset -g batt`.
- `SSDT-DYTC-50W.aml` runs once from `VPC0.DINI()` at boot: `DYTC(0x000FB001)` clears any BIOS MMC
  override, `DYTC(0x00105001)` enters DUAP (50 W SPL/sPPT), and `\_SB.ALIB(0x0C, PLVL)` levels SMU13 to
  45 W (`STAPM = fPPT = sPPT`).
- After 20–30 minutes, while CPU/GPU temperatures are still safe at **38–47 °C**, the ThinkBook EC
  dynamically chops `debug.phx_pm_stapm_cur_mw` (unit **W**, despite the `_mw` name) from `50` down to
  `35 → 24 → 15 → 4 → 1`. SMU13 then asserts the SPL/STAPM limiter (`debug.phx_pm_throttler = 1`,
  `mask_seen = 0x1803`), pinning all 16 logical cores at `pst=2` (`aperf/mperf ≈ 0.1435`, ~545 MHz)
  and `memclk` to 400 MHz, with 800+ GPU wait timeouts (`vbl_late_us_max = 140.9 ms`).
- Read-only check on the running host during this item confirmed the state live:
  `debug.phx_pm_stapm_cur_mw = 13`, `debug.phx_pm_stapm_opn_mw = 54`, `debug.phx_pm_soc_temp = 3825`
  (38.25 °C), `debug.phx_smc_temp_mc = 36375` (36.375 °C).
- Open-source alignment: Linux `ideapad-laptop` queries `VPC0.DYTC` and reasserts the performance mode;
  Linux `amd-pmf` sends power limits through firmware-native ACPI calls. The CB-01 ALIB packet shape
  (`0x11, 0x00, 0x05, mw_le32, 0x06, mw_le32, 0x07, mw_le32`) was already validated in
  `SSDT-DYTC-50W.dsl`.

### Hard red line

Nothing in this item writes the GPU BAR5 MP1 mailbox. `0x14/0x15/0x16` are documented in
`docs/SMU13-POWER-LEVELING.md` as `SetSoftMinFclk` / `SetSoftMinVcn` / `EnableGfxImu`, not power-limit
setters. `src/phxbringup/` has **zero changes**; `kKextBuild` stays **36**.

## 2. Kernel module: `PhxCPPC.kext` + `PhxPmfCore`

- `src/phxcppc/PhxPmfCore.h/.cpp`: pure C++17, no IOKit/libkern/libc dependency, host-tested under
  ASan/UBSan. Owns the state machine, packet encoder, decode, cooldown and failure latch.
- `src/phxcppc/PhxCPPC.cpp`: thin bridge. At `late()` (20 s after boot, same thread call as the existing
  CPPC sysctls) it locates the `_SB` ACPI device, searches its children for `VPC0` by ACPI name, and
  verifies `_SB.ALIB` with `validateObject("ALIB") == kIOReturnSuccess`; support requires all three.
  It then performs a **read-only** `DYTC(1)` + `DYTC(2)` probe. No write occurs on load. `ALIB(0x0C)`
  passes `result = nullptr`, so IOACPIPlatformDevice discards any return object internally (no retained
  `OSObject` to leak) and a BIOS method without a return value is tolerated.
- All ACPI evaluations run on a dedicated `IOLock` (`gPmfLock`), separate from the CPU MSR lock, and the
  PMF path adds no `wrmsr`/`rdmsr`. The kext still only starts on MSR-CPPC-capable AMD CPUs; on other
  hosts the existing `start()` refusal is unchanged.
- **Item 248 `dytc_status` cache and lock discipline:** `PhxPmfCore` caches the DYTC v5 status
  (`kStatusCacheTtlMs = 5000 ms`), populated by the startup probe, refreshed best-effort after every
  successful DUAP apply, and TTL-refreshed on read. `handlePmfDytcStatus` serves a fresh cache with no
  ACPI call. On a cache miss it takes a separate `gPmfStatusLock` with `IOLockTryLock` and evaluates
  `VPC0.DYTC(2)` **without holding `gPmfLock`**, then commits the result/counters under `gPmfLock`.
  Concurrent stale readers return the cached value immediately instead of blocking, and fast PMF
  sysctls (`supported`, `dytc_ver`, `dytc_mode`, `applies`, `errors`, `rejected`, `disarmed`) are never
  stalled by a slow DYTC(2) evaluation. A failed post-apply status refresh does not fail the completed
  apply; it invalidates the cache so the next read retries after the TTL. Failed refresh attempts are
  also TTL-throttled (`statusRefreshDue`), so repeated reads cannot hammer a slow/failing ACPI call.
  The kext version is `1.0.4`.

### ACPI contract

| call | direction | purpose |
|---|---|---|
| `VPC0.DYTC(0x00000000)` | read-only | DYTC v5 QUERY (version/caps; `debug.phx_pmf_dytc_ver`) |
| `VPC0.DYTC(0x00000002)` | read-only | DYTC v5 GET status (`debug.phx_pmf_dytc_status`, decoded in `..._dytc_mode`) |
| `VPC0.DYTC(0x000FB001)` then `DYTC(0x00105001)` | whitelisted write | DUAP (`debug.phx_pmf_dytc_reassert=1`): clear MMC, then enter DUAP (50 W OEM table) |
| `VPC0.DYTC(0x0012B001)` | whitelisted write | DUPF (`debug.phx_pmf_dytc_reassert=2`): MMC mode 2, 65 W OEM table |
| `VPC0.DYTC(0x0013B001)` | whitelisted write | DUBT (`debug.phx_pmf_dytc_reassert=3`): MMC mode 3, 22 W OEM table |
| `\_SB.ALIB(0x0C, Buffer(17))` | opt-in write | legacy equalized STAPM = fPPT = sPPT limit in mW (`debug.phx_pmf_alib_mw`); no-op for CB-01 STAPM |

DYTC v5 status decode (raw DWORD always available in `dytc_status`):

| bits | field |
|---|---|
| `[11:8]` | function (`0` STD, `1` CQL, `6` PSC, `11` MMC; CB-01 DUAP = `5`) |
| `[15:12]` | mode (`2` PERFORM, `3` LOW_POWER, `0xF` BALANCE) |
| `[31:16]` | vendor ITSV status; bit 11 (`0x800`, raw bit 27) is the MMC override set by DUPF/DUBT |

CB-01 ASL vectors: DUAP GET `0x0021F501` (function 5, mode 0xF), DUPF GET `0x08212B01`
(function 0xB, mode 2, ITSV bit 11 set), DUBT GET `0x08213B01` (function 0xB, mode 3, ITSV bit 11
set). Because `ITSV & 0x800` outranks DUAP's `ITSV & 0x20` in `VPC0.DYTC`, reverting DUPF/DUBT to
DUAP always sends `0x000FB001` before `0x00105001`.

`debug.phx_pmf_dytc_reassert` accepts only `{0=noop, 1=DUAP, 2=DUPF, 3=DUBT}`. Out-of-range values
(`4+`, negatives, raw DYTC words such as `0x0012B001`, `0x01FF`) return `EINVAL`, increment
`rejected`, and never reach ACPI/firmware. No raw 32-bit word is accepted as a mode; mode `0` is
write-noop and reads back as the last stored counter state.

`ALIB(0x0C)` packet (exactly 17 bytes, little-endian, kept backward-compatible):

```
11 00  05 <mw:4>  06 <mw:4>  07 <mw:4>
```

`0` disables the limit without any ACPI call. Any nonzero value outside `[15000, 50000]` mW returns
`EINVAL`, increments `rejected`, and never reaches firmware. The 50 W ceiling matches the DUAP wall.

### Sysctls (`debug.phx_pmf_*`)

| sysctl | access | meaning |
|---|---|---|
| `phx_pmf_supported` | RO | 1 when `_SB`, `VPC0` and the `\_SB.ALIB` method (`validateObject`) were found |
| `phx_pmf_dytc_ver` | RO | raw `DYTC(0)` QUERY result |
| `phx_pmf_dytc_status` | RO | raw `DYTC(2)` status DWORD; cached, refreshed at most once per 5000 ms TTL (and after every successful DYTC apply) |
| `phx_pmf_dytc_mode` | RO | packed decoded status (`function[11:8] mode[15:12]`) |
| `phx_pmf_dytc_reassert` | RW | 0 noop; 1 DUAP (`0x000FB001` then `0x00105001`); 2 DUPF (`0x0012B001`); 3 DUBT (`0x0013B001`); other `EINVAL` |
| `phx_pmf_alib_mw` | RW | 0 disabled; `[15000, 50000]` mW: legacy 17-byte ALIB(0x0C) write (CB-01 OEM power is DYTC XSMU); reads last applied value |
| `phx_pmf_applies` | RO | completed write actions |
| `phx_pmf_errors` | RO | failed ACPI evaluations |
| `phx_pmf_rejected` | RO | requests refused by value/whitelist validation |
| `phx_pmf_last_err` | RO | last errno (`0` after success) |
| `phx_pmf_disarmed` | RO | 1 after 3 consecutive ACPI failures |

### Kernel safety rails

- **Opt-in:** default `phx_pmf_alib_mw = 0`; probe only reads.
- **Cooldown:** two write actions must be at least 1000 ms apart; faster requests return `EBUSY` (16)
  without an ACPI call. Reassert and ALIB share the cooldown.
- **Circuit breaker:** 3 consecutive ACPI failures latch `disarmed = 1`; further writes return `EBUSY`
  until reset/reboot.
- **No `EAGAIN`:** refusals return `EINVAL` (22), `EBUSY` (16), `ENOTSUP` (45) or `EIO` (5). XNU
  `sysctl_root()` spins forever on `EAGAIN` (35).
- **Serialization:** write evaluations hold `gPmfLock`; the TTL-cached `dytc_status` refresh holds
  `gPmfStatusLock` and evaluates ACPI with `gPmfLock` released (lock order `gPmfStatusLock` →
  `gPmfLock`); `sysctl_handle_int` runs outside the lock.

## 3. Resident daemon: `phx-power-tune.sh --watch`

The LaunchDaemon template now passes `--watch`. Existing one-shot behavior (no `--watch`) is unchanged,
including the v2 startup gate, `phxpm-off` kill switch, safe-boot check and `PHX_SDMA_UNHALT` /
`PHX_GFXOFF` opt-ins.

New config keys (all validated, out-of-range values warn and keep defaults):

| key | default | meaning |
|---|---|---|
| `PM_GFX_MIN` | `0` | `debug.phx_pm_gfx_min` MHz floor; `0` leaves it untouched (fixes the old `unknown config key` warning) |
| `PMF_WATCH` | `1` | 1 = stay resident under `--watch`; 0 = one-shot only |
| `PMF_POLL_S` | `3` | poll interval (1..60 s) |
| `PMF_STAPM_FLOOR_W` | `35` | AC STAPM floor in W |
| `PMF_LOAD_MIN_MW` | `25000` | `debug.phx_pm_socket_mw` load gate in mW; below it (idle) anomalies never heal (`0` = legacy always-on) |
| `PMF_THERM_CEIL_C` | `78` | hard thermal ceiling in °C |
| `PMF_AC_LIMIT_MW` | `45000` | AC ALIB wall in mW (override e.g. `32000` for a real 60 W adapter) |
| `PMF_BATT_LIMIT_MW` | `25000` | battery ALIB wall in mW |
| `CPPC_BATT_MAX` | `135` | battery `debug.phx_cppc_max` |
| `PMF_BACKOFF_CPPC_MAX` | `130` | backoff `debug.phx_cppc_max` |
| `PMF_HEAL_COOLDOWN_S` | `30` | minimum seconds between loaded heal attempts |
| `PMF_BACKOFF_S` | `60` | extended heal interval in backoff and idle recovery window |
| `PMF_WRITE_GAP_S` | `2` | gap between reassert and ALIB writes (kernel cooldown is 1 s) |
| `PMF_RECOVER_W` | `40` | `stapm_cur >= 40 W` restores AC CPPC ceiling and leaves backoff |
| `PMF_BACKOFF_W` | `25` | after 3 heals with `stapm_cur < 25 W` enter backoff |
| `PMF_ANOMALY_STREAK` | `2` | consecutive loaded anomaly samples required before a heal |
| `DYTC_BOOT_MODE` | `keep` | Item 267 opt-in one-shot boot DYTC mode: `keep`/`off`/`0`/unset = no write, `duap`/`1` → `debug.phx_pmf_dytc_reassert=1`, `dupf`/`2` → `=2`, `dubt`/`3` → `=3`; invalid values warn and skip |

Legacy Item 245 keys are accepted silently: `PMF_CONFIRM_SAMPLES` → `PMF_ANOMALY_STREAK`,
`PMF_FALLBACK_CPPC_MAX` → `PMF_BACKOFF_CPPC_MAX`, and `PMF_HEAL_INTERVAL_S` only when longer than
`PMF_HEAL_COOLDOWN_S` (the old 10 s default cannot lower the 30 s floor).

Watch behavior:

- **Healthy AC is strictly zero-write:** with `stapm_cur >= PMF_STAPM_FLOOR_W` and
  `(throttler & 0x3) == 0`, no sysctl is written. `EDC_GFX` bit 12 (`0x1000`/`4096`) is ignored.
- **Load gate:** an anomaly (`stapm_cur < PMF_STAPM_FLOOR_W` or `throttler & 0x3`) is actionable only
  when `debug.phx_pm_socket_mw >= PMF_LOAD_MIN_MW` (25 W default; idle is 4–15 W, 8-core load is
  44–50 W). At idle the anomaly counter resets and the watch never heals, never increments the strike
  counter and never enters backoff; the idle suppression is logged once per episode.
- **Thermal hard guard:** if the maximum of `debug.phx_smc_temp_mc` (milli-°C),
  `debug.phx_pm_soc_temp` / `debug.phx_pm_gfx_temp` (centi-°C × 10) is `>= PMF_THERM_CEIL_C`, or if no
  sensor is readable, **all** watch writes are suppressed (fail-closed).
- **Debounce & cooldown:** `PMF_ANOMALY_STREAK` consecutive loaded anomalous samples (2) confirm a
  heal; `PMF_HEAL_COOLDOWN_S` (30 s) spaces attempts so the watch does not fight the EC mid-load.
- **Heal:** log `stapm_cur`, `throttler`, `socket_mw`, `temp`, `pmf_supported`, then write
  `debug.phx_pmf_dytc_reassert=1`, wait `PMF_WRITE_GAP_S`, write `debug.phx_pmf_alib_mw=$PMF_AC_LIMIT_MW`.
  The watch loop never reads `debug.phx_pmf_dytc_status`.
- **Backoff:** after 3 loaded heal attempts with `stapm_cur < PMF_BACKOFF_W`, enter backoff and set
  `debug.phx_cppc_max=130`; recover at `stapm_cur >= PMF_RECOVER_W`, or after `PMF_BACKOFF_S` idle,
  back to the AC ceiling.
- **Power source:** `ioreg -r -c AppleSmartBattery` `ExternalConnected` first, then `pmset -g batt`
  fallback; `AdapterDetails.Watts` is never parsed. AC ceiling is `CPPC_MAX` when it is `1..255`
  (else `160`), battery is `CPPC_BATT_MAX=135` + `PMF_BATT_LIMIT_MW=25000`. Transitions apply/restore
  the profiles; battery STAPM values never trigger AC self-heal.
- **Graceful degradation:** if `debug.phx_pmf_supported` is missing or 0 (older kernel), the daemon logs
  the diagnostic once, skips ACPI writes and still applies the CPPC backoff protection; it never exits
  with an error for that reason.
- **Kill switch:** `/Users/Shared/gpu/phxpm-off` (checked every poll) exits cleanly; `PMF_WATCH=0`
  disables the watch loop entirely. `--dry-run` never enters the loop.
- **Boot DYTC mode (Item 267):** `DYTC_BOOT_MODE` is applied once in the boot one-shot path, after
  the v2 gate and fault checks and only when `debug.phx_pmf_supported=1` and
  `debug.phx_pmf_disarmed=0`. It writes only `debug.phx_pmf_dytc_reassert` (`1`/`2`/`3`), logs one
  post-apply `dytc_status`/`dytc_mode` read, and never writes `debug.phx_pmf_alib_mw`. The `--watch`
  loop never issues this write while `PMF_WATCH_WRITE=0` (default) and never reads
  `debug.phx_pmf_dytc_status`.

## 4. Rollback switches

1. `PMF_WATCH=0` in `/Library/Preferences/local.nullarc.phx-power-tune.conf` and
   `sudo launchctl kickstart -k system/local.nullarc.phx-power-tune` (or touch `/Users/Shared/gpu/phxpm-off`).
2. Runtime ACPI writes are off by default; `sysctl -w debug.phx_pmf_alib_mw=0` clears the stored limit
   (no ACPI call), and `debug.phx_pmf_dytc_reassert=0` is a noop.
3. Kext rollback: restore the backed-up `PhxCPPC.kext` in EFI/OC/Kexts (staged atomically per the live
   plugin replacement policy; never edit a live bundle in place) and reboot. `src/phxbringup/` and
   `kKextBuild=36` were not changed.

## 5. Offline validation

- `make test-phx-pmf-core` — ASan/UBSan host suite for `PhxPmfCore` (packet bytes, DYTC v5
  decode for DUAP/DUPF/DUBT, strict reassert whitelist `{0,1,2,3}` and out-of-range refusals,
  DUPF/DUBT -> DUAP clear-MMC-before-DUAP revert sequence, `[15000, 50000]` ALIB bounds, cooldown
  `EBUSY`, 3-failure `disarmed`, never `EAGAIN`, DYTC status 5000 ms TTL cache and post-apply
  refresh).
- `make test-phx-pmf` — core + `tests/test_phx_power_tune_pmf.py` (25 end-to-end watch state-machine
  tests with fake sysctl/ioreg/pmset/sleep/date, including idle load gating, debounce, cooldown,
  backoff/recovery, legacy config parsing and zero `dytc_status` reads) + existing
  `tests/test_phx_power_tune.py` and `tests/test_phxcppc.py`.
- `make -j2` / `sh src/phxcppc/build.sh <MacKernelSDK>` — builds `PhxCPPC.kext` with zero warnings and
  verifies `codesign --verify --deep --strict`; every undefined symbol is exported by
  `BootKernelExtensions.kc`.
- `nice -n 15 python3 tools/nullarc_offline_ci.py --jobs 2` (suite
  `security-phx-pmf-acpi-guard`) and `python3 -B .github/scripts/privacy_audit.py`.

## 6. Staging and reboot acceptance plan (not executed; owner approval required)

1. Back up the current EFI and record the live `PhxCPPC.kext` CDHash/UUID; stage the newly built
   `PhxCPPC.kext` into EFI/OC/Kexts via atomic swap and verify its signature/imports offline.
2. Stage the updated `phx-power-tune.sh`, `local.nullarc.phx-power-tune.conf` (`PMF_WATCH=1`, existing
   `CPPC_MAX=160`) and plist (`--watch`). Reboot with owner approval.
3. After boot verify: `sysctl debug.phx_pmf_supported debug.phx_pmf_dytc_ver
   debug.phx_pmf_dytc_status debug.phx_pmf_dytc_mode debug.phx_pmf_disarmed debug.phx_pmf_errors`
   and `kextstat | grep PhxCPPC`; confirm no `phx_pmf_*` write counters moved while healthy.
4. With owner approval, test `sysctl -w debug.phx_pmf_alib_mw=45000` (expect `applies=1`, no errors) and
   confirm `debug.phx_pm_stapm_cur_mw` stays at 45–50 W; verify a second write within 1 s returns
   `EBUSY`; verify out-of-range returns `EINVAL` and increments `rejected`.
5. Reproduce the EC runtime drop: wait for the 20–30 minute cliff, confirm
   `/var/log/phx-power-tune.log` shows the anomaly line, `dytc_reassert`, `alib_mw=45000`, recovery of
   `stapm_cur` and `debug.phx_pm_throttler & 0x3 == 0` with `pst=0`; confirm no `disarmed`.
6. If the EFI carries the Firebat `SSDT-ALIB` shim (which returns `Zero` for `ALIB(0x0C)` under Darwin),
   remove it for this machine or accept that ALIB evaluation is a no-op; DYTC reassert still runs.
   Roll back per §4 on any fault, thermal anomaly or regression.

## 7. Files

- `src/phxcppc/PhxPmfCore.h`, `src/phxcppc/PhxPmfCore.cpp`, `src/phxcppc/PhxCPPC.cpp`,
  `src/phxcppc/Info.plist` (1.0.4, `com.apple.iokit.IOACPIFamily`), `src/phxcppc/kmod_info.c`,
  `src/phxcppc/build.sh` (compiles core, ad-hoc signs, verifies `--deep --strict`).
- `tools/phx-power-tune/phx-power-tune.sh`, `local.nullarc.phx-power-tune.conf`,
  `local.nullarc.phx-power-tune.plist`, `README.md`.
- `tests/test_phx_pmf_core.cpp`, `tests/test_phx_power_tune_pmf.py`, updated `tests/test_phx_power_tune.py`
  and `tests/test_phxcppc.py`.
- `Makefile` (`test-phx-pmf-core`, `test-phx-pmf`), `tools/nullarc_offline_ci.py`
  (`security-phx-pmf-acpi-guard`).
