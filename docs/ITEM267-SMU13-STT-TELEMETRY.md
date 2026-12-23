# Item 267 — Read-Only SMU13 STT / Power Telemetry in `PhxBringup`

Date: 2026-12-23. Branch: `AgnoyZ/item267-smu13-stt-telemetry` (base `origin/main`
`bc8a786d627c0bfba3fb96dd265fbee74244bb41`). Scope: offline `PhxBringup` v2 core + shell
telemetry only. `kKextBuild` stays **36**; legacy `src/phxbringup/PhxBringup.cpp` is untouched;
`phxdebug=1` boot-arg contract and the pinned 71-row base sysctl table are unchanged.

**Offline only:** no kext/bundle/AuxKC/NVRAM/EFI change, no reboot, no live sysctl write, no
GPU/Metal probe.

---

## 1. Why

Item 267's live A/B matrix excluded watch writes, CPU boost ceilings and GPU clock caps as the
trigger of the 540 MHz / 400 MHz SPL cliff. The remaining hypothesis is a PMFW STAPM/STT
closed-loop limit cycle driven by fields of `SmuMetrics_t` that the kernel read but never
published: `SkinTemp`, `CurTemp`, `DeviceState`, `FilterAlphaValue`, `AverageSocketPower`,
and the VDD/SOC TDC/EDC values. This PR exposes those nine fields as strictly read-only
cached sysctls.

## 2. `SmuMetrics_t` offsets (DriverIf 8, SMU 13.0.4)

`SmuMetrics_t` in `smu13.cpp` is the byte-for-byte layout of AMD's
`smu13_driver_if_v13_0_4.h` (`SMU13_0_4_DRIVER_IF_VERSION = 8`, 160 bytes). The layout was
cross-checked against the header in `docs/WAVE8-K2-SMU13-EDC-GFX-DIAGNOSIS.md`
(`ThrottlerStatus` +84, `CurrentSocketPower` +86, `StapmOpnLimit` +88,
`StapmCurrentLimit` +90, `ApuPower` +92, `AverageGfxclkFrequency` +120,
`AverageCoreC0Residency` +140, `MetricsCounter` +156). Every newly read field is pinned with
`static_assert(__builtin_offsetof(Metrics, field) == offset)` in
`src/phxbringup/core/ip/smu13.cpp` and independently in `tests/core/test_smu13_dpm.cpp`.

| sysctl (`debug.` prefix) | `SmuMetrics_t` field | offset | type | unit / scaling |
|---|---|---:|---|---|
| `phx_pm_vdd_tdc` | `VddTdcValue` | +100 | `uint16_t` | raw, unscaled; header unit mA |
| `phx_pm_soc_tdc` | `SocTdcValue` | +102 | `uint16_t` | raw, unscaled; header unit mA |
| `phx_pm_vdd_edc` | `VddEdcValue` | +104 | `uint16_t` | raw, unscaled; header unit mA |
| `phx_pm_soc_edc` | `SocEdcValue` | +106 | `uint16_t` | raw, unscaled; header unit mA |
| `phx_pm_skin_temp` | `SkinTemp` | +112 | `uint16_t` | centi-°C (0.01 °C), raw |
| `phx_pm_device_state` | `DeviceState` | +114 | `uint16_t` | raw PMFW device state |
| `phx_pm_cur_temp` | `CurTemp` | +116 | `uint16_t` | centi-°C (0.01 °C), raw |
| `phx_pm_filter_alpha` | `FilterAlphaValue` | +118 | `uint16_t` | raw filter alpha value |
| `phx_pm_avg_socket_mw` | `AverageSocketPower` | +136 | `uint16_t` | mW (raw), filtered socket power |

Notes:

- The earlier STUTTER-RCA report listed provisional offsets (+96..+102, +104..+110, +144
  presumably). Those were guesses from a header snippet; the pinned DriverIf 8 layout above
  supersedes them. `AverageGfxclkFrequency` is at +120 and `MetricsCounter` at +156, which
  fixes the four fields at +112..+118 and `AverageSocketPower` at +136.
- `debug.phx_pm_avg_socket_mw` is the same `AverageSocketPower` field already exposed as
  `debug.phx_pm_socket_mw_avg` in the pinned base table (`PmState::socketMwAvg`). The
  Item 267 telemetry row is a read-only alias added so the STT diagnostic set is complete
  under one naming scheme; both read the same +136 `uint16_t`.
- No scaling is applied anywhere. `SkinTemp` / `CurTemp` use the same centi-°C convention
  as the existing `GfxTemperature` / `SocTemperature` rows. TDC/EDC are published raw; the
  DriverIf 8 header comment gives them in mA (not independently settled on live hardware yet).

## 3. Read-only, zero-overhead implementation

- `src/phxbringup/core/phx_ip.h`: nine `int` fields on `PmState` (`skinTemp`, `deviceState`,
  `curTemp`, `filterAlpha`, `avgSocketMw`, `vddTdc`, `socTdc`, `vddEdc`, `socEdc`).
- `src/phxbringup/core/ip/smu13.cpp`: `step()` copies them from the **same** `Metrics`
  transfer it already performs every PM tick. No new SMU mailbox message, no new timer, no
  extra polling. `smu13Tick()` message sequence is unchanged: one `TransferTableSmu2Dram(7)`
  per tick (`test_smu13_dpm` section 14 asserts the exact message count).
- `src/phxbringup/v2/PhxBringupService.cpp`: a new free function
  `registerPmSttTelemetrySysctls(phx_os_ctx *)` registers `st[9]`, all
  `PHX_OS_SYSCTL_RD` (CTLFLAG_RD), from file-scope `volatile int32_t` storage so the pinned
  `PhxBringupService.h` and the pinned 71-row table stay byte-identical. `refreshSysctls()`
  stores the cached `PmState` fields with `__atomic_store_n(..., __ATOMIC_RELAXED)`.
- OID accounting: 172 → **181 / 256** rows (headroom 75, still well above the 64-slot
  reserve). `kKextBuild` remains 36. No new KPI imports; `-Wframe-larger-than=1024` is
  respected because the 9-row table lives in its own small free function.

## 4. Offline verification

Run under `nice -n 15`:

- `nice -n 15 make test-core` — includes `test_smu13_dpm` (the `-O2 -fstrict-aliasing` gate),
  `test_smu13_dpm_san`, `test_smu13_power_limit`, `test_smu13_throttler_diag` and
  `test_sysctl_oid_capacity`.
- `nice -n 15 make test-core-tsan`.
- `nice -n 15 python3 -B .github/scripts/privacy_audit.py`.

Test coverage added:

- `tests/core/test_smu13_dpm.cpp`: independent `offsetof` `static_assert`s for all nine new
  fields; section 2 asserts each new `PmState` field equals the distinct fixture value
  (strict-aliasing regression extended to the new fields); section 14 asserts the mailbox
  sequence is unchanged (5 messages on the first tick, exactly one
  `TransferTableSmu2Dram(7)` per later tick).
- `tests/core/test_sysctl_oid_capacity.cpp`: mirrors the 9 new OID names and the
  `st[9]` / `register(os_, st, 9)` / `registerPmSttTelemetrySysctls(os_)` source anchors,
  counts 13 registration calls, updates totals to 181/256 (headroom 75), and still proves
  the whole-table overflow refusal at 256.

## 5. Files changed

- `src/phxbringup/core/ip/smu13.cpp`
- `src/phxbringup/core/phx_ip.h`
- `src/phxbringup/v2/PhxBringupService.cpp` (PM/SMU13 sysctl table and refresh block only)
- `tests/core/test_smu13_dpm.cpp`
- `tests/core/test_sysctl_oid_capacity.cpp`
- `docs/ITEM267-SMU13-STT-TELEMETRY.md`

## 6. Follow-up (not in this PR)

Live deployment of the kext build and the actual STT-cliff capture require owner approval and
the normal release/install path; this PR does not authorize a live kext swap or reboot.
