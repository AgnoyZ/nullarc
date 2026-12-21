# Wave 8A W8-K2 — SMU 13.0.4 `ThrottlerStatus` (`EDC_GFX`, `4096`) Root-Cause Diagnosis

Status: **offline diagnosis only.** No kext/dylib/bundle was built for live use, installed, or
swapped; no AuxKC was rebuilt; no sysctl was written (`sysctl -w` was never used); no NVRAM, SIP,
AMFI, `nvrm610.conf` or `app-profiles.conf` state was touched; no reboot was scheduled. Live
observations below are read-only sysctl queries and the Wave 7 Phase B evidence record
(`gfxoff-soak-live-attempts.md`, `gfxoff-soak-attempt3.log`). `kKextBuild` remains **36**.

Scope: `src/phxbringup/core/ip/smu13.cpp`, `src/phxbringup/core/ip/gfxoff.cpp` /
`gfxoff.h`, `src/phxbringup/core/ip/sdma6.cpp` / `sdma6.h`,
`src/phxbringup/v2/PhxBringupService.cpp`, and `tools/power/phx_gfxoff_soak.sh`.

---

## 1. Executive summary

- **Bit map confirmed.** In AMD's `smu13_driver_if_v13_0_4.h` (SMU 13.0.4, DriverIf version
  **8**), `ThrottlerStatus` bit **12** is indeed **`THROTTLER_STATUS_BIT_EDC_GFX`**
  (`0x1000` = `4096`). Bit 11 is `THROTTLER_STATUS_BIT_EDC_CPU` (`0x0800`). The earlier Wave 7
  label is correct.
- **`SmuMetrics_t` layout is exact.** Compiling the DriverIf 8 header offline gives
  `sizeof(SmuMetrics_t) == 160`, alignment 4, `ThrottlerStatus` at **+84**,
  `CurrentSocketPower` +86, `StapmOpnLimit` +88, `StapmCurrentLimit` +90, `ApuPower` +92,
  `AverageGfxclkFrequency` +120, `AverageCoreC0Residency` +140, `MetricsCounter` +156, and
  `DpmClocks_t` 304 bytes with `MinGfxClk` +296 / `MaxGfxClk` +300. Every `static_assert` in
  `smu13.cpp` matches; there is no padding, offset or endianness defect.
- **The kernel does not mis-decode the bitmask.** `smu13.cpp` copies the raw `uint16_t`
  `ThrottlerStatus` into `PmState::throttler` and the v2 shell publishes it as raw
  `debug.phx_pm_throttler`. There is no mask, shift or bit-name lookup in the kernel to be wrong.
- **Observed values are clean bit combinations**, not shifted garbage:
  - `0` = no throttler bit
  - `1` = bit 0 `THROTTLER_STATUS_BIT_SPL` (slow package limit)
  - `4096` = bit 12 `THROTTLER_STATUS_BIT_EDC_GFX` (electrical design current, GFX)
  - `4097` = bits 12 + 0 (`EDC_GFX | SPL`)
  - historical `4` = bit 2 `THROTTLER_STATUS_BIT_SPPT` (slow package power tracking)
- **No provable code bug was found** in SMU13 throttler decoding, the `SmuMetrics_t` layout, or
  the minimal SDMA0 unhalt sequence. The minimal sequence matches `mesboot.c` / Linux
  `sdma_v6_0_gfx_resume`'s engine-control and CGCG enable bits and is already readback-verified
  and fail-closed. No SMU13 / `gfxoff` / soak-gate code was changed under W8-K2.
- **The blocker is a semantic mismatch in the soak harness, not a kernel fault.**
  `debug.phx_pm_throttler` is an instantaneous PMFW limiter-status snapshot, not a kernel error
  counter. `phx_gfxoff_soak.sh` rejects **any** nonzero value in preflight. That gate is
  fail-closed and is deliberately **left unchanged** in this PR; loosening it requires the
  Wave 8B owner-approved evidence plan in §8 and PMFW proof that the asserted bit is benign for
  GFXOFF entry/exit.
- **Interaction with KI-11:** on the live `50B241DD` kext the 7 PM power-limit/STAPM rows are
  absent because of the 128-OID cap. W8-K1 (this branch) raises the cap to 256 offline; once the
  next kext revision is built/installed, `debug.phx_pm_stapm_cur_mw` and its siblings will be
  available to the soak preflight again.

---

## 2. SMU 13.0.4 `ThrottlerStatus` header evidence

From AMD `smu13_driver_if_v13_0_4.h` (`SMU13_0_4_DRIVER_IF_VERSION = 8`, the same DriverIf
version the kernel accepts in `smu13.cpp:287`):

| bit | macro | value |
|---:|---|---:|
| 0 | `THROTTLER_STATUS_BIT_SPL` | `0x0001` |
| 1 | `THROTTLER_STATUS_BIT_FPPT` | `0x0002` |
| 2 | `THROTTLER_STATUS_BIT_SPPT` | `0x0004` |
| 3 | `THROTTLER_STATUS_BIT_SPPT_APU` | `0x0008` |
| 4 | `THROTTLER_STATUS_BIT_THM_CORE` | `0x0010` |
| 5 | `THROTTLER_STATUS_BIT_THM_GFX` | `0x0020` |
| 6 | `THROTTLER_STATUS_BIT_THM_SOC` | `0x0040` |
| 7 | `THROTTLER_STATUS_BIT_TDC_VDD` | `0x0080` |
| 8 | `THROTTLER_STATUS_BIT_TDC_SOC` | `0x0100` |
| 9 | `THROTTLER_STATUS_BIT_PROCHOT_CPU` | `0x0200` |
| 10 | `THROTTLER_STATUS_BIT_PROCHOT_GFX` | `0x0400` |
| 11 | `THROTTLER_STATUS_BIT_EDC_CPU` | `0x0800` |
| 12 | `THROTTLER_STATUS_BIT_EDC_GFX` | `0x1000` |

Why bit 12 is `EDC_GFX` and not 13: the older generic SMU11-style list includes a
`THM_CCLK` bit between `THM_CORE` and `THM_GFX`; the SMU 13.0.4 DriverIf header does **not**.
Its list has 13 bits (0–12), so `EDC_GFX` lands at bit 12. Any mental bit map copied from SMU11
without checking the 13.0.4 header would be off by one; the Wave 7 report used the 13.0.4 map
correctly.

`ThrottlerStatus` is declared `uint16_t` in `SmuMetrics_t`
(`smu13_driver_if_v13_0_4.h:182`), so `4096` fits without truncation and there are no reserved
high bits in the DriverIf definition.

---

## 3. `SmuMetrics_t` and `DpmClocks_t` layout verification

The DriverIf 8 header was compiled offline with the host C compiler; the measured layout is:

| property | measured | `smu13.cpp` pin |
|---|---:|---|
| `sizeof(SmuMetrics_t)` | 160 | `static_assert(sizeof(Metrics) == 160)` |
| alignment | 4 | — |
| `ThrottlerStatus` | +84 | `static_assert(... == 84)` |
| `CurrentSocketPower` | +86 | `static_assert(... == 86)` |
| `StapmOpnLimit` | +88 | `static_assert(... == 88)` |
| `StapmCurrentLimit` | +90 | `static_assert(... == 90)` |
| `ApuPower` | +92 | `static_assert(... == 92)` |
| `AverageGfxclkFrequency` | +120 | `static_assert(... == 120)` |
| `AverageCoreC0Residency` | +140 | `static_assert(... == 140)` in tests |
| `MetricsCounter` | +156 | `static_assert(... == 156)` |
| `sizeof(DpmClocks_t)` | 304 | `kDpmClocksBytes = 304` |
| `MinGfxClk` / `MaxGfxClk` | +296 / +300 | `kDpmClocksMinGfxOff = 296` |
| `TABLE_SMU_METRICS` / `TABLE_DPMCLOCKS` | 7 / 4 | `kTableSmuMetrics = 7`, `kTableDpmClocks = 4` |

There is no implicit padding in the middle of `SmuMetrics_t`; the only 32-bit fields
(`ApuPower`, `dGpuPower`, `MetricsCounter`) sit at naturally aligned offsets after even-count
`uint16_t` runs. `transfer()` copies the 160-byte page into `Metrics m{}` in 40 dword chunks
through `__builtin_memcpy`, which is both strict-aliasing-clean and byte-exact on little-endian
x86_64. Live sanity values (`memclk=937`, `gfxclk=800`, `gfx_temp≈41 °C` in centi-°C,
`socket_mw≈10–17 W`) are consistent with the documented units and offsets.

---

## 4. Kernel code audit

### 4.1 `smu13.cpp`

- `struct Metrics` (lines 244–272) mirrors `SmuMetrics_t` field-for-field; the `static_assert`
  block pins every field the PM policy and telemetry depend on.
- `step()` (lines 328–377) transfers table 7 once per timer tick, copies fields, and stores
  `s.pm.throttler = m.ThrottlerStatus` verbatim (line 363). No decode, clamp or mask.
- `PmState::throttler` is `uint16_t` (`phx_ip.h:215`); the v2 shell assigns it to an `int32_t`
  sysctl (`PhxBringupService.cpp:1771`) and to the 32-bit telemetry snapshot field
  (`PhxBringupService.cpp:2366`). Values `4096` / `4097` fit and are reported exactly.
- The sysctl description is `"ThrottlerStatus bits"`; it does not claim a decoded severity.
- **Finding:** no SMU13 throttler-decoding bug exists.

### 4.2 SDMA0 unhalt path (`Gfxoff::unhaltSdma()`)

`src/phxbringup/core/ip/gfxoff.cpp:184-252`:

1. Takes `lock_`; if GFXOFF currently has `allowed_ == 1`, calls `powerUpLocked()` first (never
   writes GC registers while GFX may be parked).
2. Checks `io_->ready()` and reads `GRBM_STATUS` (`0x2004`) — rejects `0` and `0xFFFFFFFF`.
3. Reads `SDMA0_F32_CNTL` (`0xF89A`), `SDMA0_CNTL` (`0x127C`) and
   `SDMA0_RLC_CGCG_CTRL` (`0x12BC`); rejects `0xFFFFFFFF` on any.
4. If not already ready, writes:
   - `F32_CNTL = f32Orig & ~bit0` (clear `HALT`)
   - `CNTL = cntlOrig | bit28` (Linux `sdma_v6_0_gfx_resume` control bit)
   - `RLC_CGCG_CTRL = cgcgOrig | bit1` (`CGCG_INT_ENABLE`)
5. Reads all three back through `sampleSdmaLocked()`. If HALT is still set or either control bit
   is missing, restores the original `F32/CNTL/CGCG` values (re-halting `F32.HALT`) and returns
   `Faulted`; otherwise records `sdmaOk_ = 1`.

This is the same minimal sequence as `mesboot.c` (`sdma_unhalt`, Stage 1 readback-verified) and
the engine-control/CGCG subset of Linux `sdma_v6_0_gfx_resume`. Live evidence from the Wave 7
Phase B opt-in unhalt matches the expected resting state: `F32=0x08084000`,
`CNTL=0x10002440`, `CGCG=0x00400002`, `STATUS=0x46deed57`, `RB_CNTL=0x00040800`, with
`sdma_ok=1` and zero fault counters.

Known residual boundaries, already documented in `docs/GFXOFF-SDMA6-AUDIT.md`, are **not**
per-register programming bugs in this path: the minimal unhalt does not program rings, doorbell,
RPTR/WPTR, or IH, and the sysctl is one-way (writing `0` re-arms a retry, it does not re-halt
SDMA0 until reboot). Full Linux resume state and a re-halt path remain separate future work.
No clock/power setup defect was found in the unhalt sequence.

### 4.3 Why `EDC_GFX` appears and oscillates with memclk / activity

`ThrottlerStatus` is a 16-bit **PMFW limiter-status snapshot**, refreshed whenever the PMFW
writes `SmuMetrics_t`; it is not sticky and is not a kernel counter. The kernel samples it on
the `debug.phx_pm_ms` tick (default 250 ms), so consecutive reads show whether a bit was set at
that sample instant.

Observed post-unhalt samples (Wave 7 Phase B, reproducible in the current boot's read-only
samples) show only combinations of bit 0 and bit 12:

| throttler | decoded |
|---:|---|
| `0` | none asserted at this sample |
| `1` | `SPL` |
| `4096` | `EDC_GFX` |
| `4097` | `EDC_GFX \| SPL` |

The bit-12 duty cycle correlates with memory clock / power state (`4096` predominantly at
`memclk=937`, absent or `1`/`0` at `memclk=400`), and a longer read-only sample with steady
`memclk=937` and `gfxclk=800` still toggled `0 ↔ 4096` as APU power/activity moved. This is
consistent with `EDC_GFX` being an **electrical design current (EDC) limiter status** for the
GFX rail on a shared APU package: the PMFW can assert/deassert it as the shared
SoC/GFX/package power budget changes, including while the GFX clock remains parked at its
800 MHz floor, and without any kernel-visible fault (`phx_pm_errors=0`, `phx_hang_kills=0`,
`phx_soft_resets=0`, `phx_uma_vram_faults=0`, `phxfb_zc_faults=0`, WindowServer PID stable,
temperatures normal). Historical boot logs with SDMA0 **halted** also show nonzero throttler
values (`SPL` = 1, `SPPT` = 4), so nonzero `ThrottlerStatus` is not inherently tied to SDMA0
unhalt; the Wave 7 observation that bit 12 became prominent after unhalt is consistent with
the unhalt keeping GFX/SDMA powered and therefore keeping the GFX EDC limit status in play.

What cannot be proven from header + telemetry alone: whether PMFW's `EDC_GFX` assertion at
`4096` is only a status/cap indication or is actively limiting a requested clock during a GFXOFF
transition. That is the remaining question for Wave 8B.

---

## 5. Soak harness gate

`tools/power/phx_gfxoff_soak.sh` preflight (around lines 447–455):

- optional STAPM cliff check: `debug.phx_pm_stapm_cur_mw` in `(0, 25)` W fails closed (it is
  skipped when the OID is absent, as on live `50B241DD` due to KI-11);
- throttler check: **any** non-empty, non-zero integer `debug.phx_pm_throttler` fails closed
  (`PREFLIGHT FAIL: debug.phx_pm_throttler=<n> (must be 0 before soak)`).

The throttler check was written for the known-bad low-EPP case (`CPPC_EPP=64` tripping
`debug.phx_pm_throttler=1` and clamping CPU cores near 540 MHz). Because it tests `!= 0` rather
than decoding the mask, it also rejects the `EDC_GFX` bit (`4096`). **The gate is not loosened
here.** Doing so without proving the asserted bit is benign for GFXOFF would violate the Wave 7
safety decision; the correct next step is controlled evidence, not a gate edit.

Also note `debug.phx_pm_throttler` is a single 250 ms sample at preflight; an instantaneous
status bit can block the run even when a longer average would show mostly `0`. Any future gate
refinement should account for sampling and still fail closed on actual fault counters.

**Wave 9A follow-up (offline implementation):** the §8 proposal is now implemented as an explicit
opt-in harness policy plus read-only kernel diagnostics. See `docs/WAVE9-GFXOFF-AB-RUNBOOK.md` and
`src/phxbringup/core/ip/throttler_diag.h`: strict remains the default, `--allow-transient-edc-gfx[=N]`
tolerates only bounded `EDC_GFX` (bit 12) with safe temperatures/faults/SDMA, and thermal/TDC/VR/
PROCHOT/`EDC_CPU`/reserved bits always abort fail-closed. No live run is performed or authorized here.

---

## 6. Why W8-K2 made no kernel code change

- `Metrics` layout and offsets verified exact against DriverIf 8; no fix applicable.
- `ThrottlerStatus` is published verbatim; no decode path to fix.
- SDMA0 unhalt sequence matches the verified `mesboot.c` writes and is already readback-verified
  and fail-closed; no clock/power setup defect was demonstrated.
- Changing the soak gate or adding a permissive throttler mask without PMFW proof is explicitly
  out of bounds for this offline task.

---

## 7. Read-only live observations used

Wave 7 Phase B evidence (`gfxoff-soak-live-attempts.md`) and current read-only sysctl sampling on
the same boot (SDMA0 still unhalted; `debug.phx_gfxoff=0`; `kKextBuild=36`; 0 fault counters,
WindowServer stable):

- baseline (SDMA0 halted at boot): `debug.phx_pm_throttler=0` at the sampled boot instants;
- after opt-in unhalt: `sdma_ok=1`, `F32=0x08084000`, `CNTL=0x10002440`, `CGCG=0x00400002`;
- post-unhalt samples: `4096` at `memclk=937`; `1` at `memclk=400`; `0` at `memclk=937`;
  with longer polling `0`/`4096` toggled at steady `memclk=937`, `gfxclk=800`,
  `socket_mw` roughly 8–17 W, `gfx_temp` normal, 7/7 fault counters `0`;
- historical `/var/log/phx-power-tune.log` entries (from the Wave 7 evidence) show `throt=1`
  and `throt=4` on earlier EPP=160/128 boots, confirming the raw mask can be nonzero without
  SDMA0 unhalt.

These are read-only observations; no live state was modified by W8-K2.

---

## 8. Concrete safe verification plan for Wave 8B

All live steps require explicit owner approval and follow the hardware safety gate; none is
performed by this PR.

1. **Offline prerequisite (already in W8-K1 on this branch):** `kMaxSysctlOids=256` in
   `src/phxbringup/core/backend_iokit.cpp`, mirrored by `backend_sim.cpp`; the regression
   `test_sysctl_oid_capacity` at W8-K1 proved 134/256 rows / 122 slots of headroom and all 7 PM
   power-limit/STAPM OIDs accepted (`kKextBuild=36`); Wave 9A adds 5 read-only throttler diagnostics
   for **139/256** rows / **117** slots of headroom (see `docs/WAVE9-GFXOFF-AB-RUNBOOK.md`). Build/sign/stage the next kext
   revision as a new UUID (build identity stays 36) only under the existing owner-approved
   staging workflow.
2. **Install the new kext and verify the OID fix:** confirm all 7 formerly missing OIDs exist,
   and read `debug.phx_pm_stapm_cur_mw` / `debug.phx_pm_stapm_opn_mw` (expected ~50 W / ~54 W
   class values) plus `debug.phx_pm_power_limit_*` = 0. No GFXOFF arming yet.
3. **Read-only baseline A/B without unhalt:** on a clean boot with SDMA0 halted, sample
   `debug.phx_pm_throttler` alongside `memclk`, `gfxclk`, `busy`, `socket_mw`, `apu_mw`,
   `gfx_temp`, `soc_temp`, `phx_pm_stapm_cur_mw`, `phx_pm_errors` and all 7 fault counters every
   250 ms for at least 60 s. Record the raw mask and duty cycle of bits 0, 2, 12. This isolates
   whether `EDC_GFX` appears without SDMA0 unhalt.
4. **Controlled opt-in unhalt:** set only `debug.phx_gfxoff_sdma_unhalt=1` through the documented
   kernel path; verify `sdma_ok=1` and the three register readbacks; repeat the same 60 s
   sampling plus fault/WS/PID/temperature checks. Compare bit-12 incidence against `memclk` and
   APU/package power. A controlled reboot restores the halted baseline.
5. **Owner-reviewed gate refinement (offline implementation in Wave 9A; live evidence still pending):** only if step 3–4 prove bit 12
   is a normal PMFW EDC limit-status bit (present with SDMA0 halted too, no fault counters,
   temperatures/STAPM normal, GFX clocks/GFXOFF unaffected), consider a minimal harness change
   such as an explicit opt-in flag (for example `--allow-edc-gfx-bit`) or a documented mask
   allow-list that still fails closed on `PHX_SOAK` fault counters, `gfxoff_errors != 0`,
   STAPM collapse, thermal bits (4–6), and actual clock-lockup values. Until then the existing
   `!= 0` gate stays.
6. **Staged soak acceptance:** short 20 s arm, then 60 s, then 1800 s with abort traps and
   rollback; require `gfxoff_entries`/`wakes` deltas > 0, `gfxoff_errors=0`, all 7 fault
   counters `0`, WindowServer PID stable, expected power dip, and raw throttler mask recorded in
   the summary/CSV. Keep rollback (`debug.phx_gfxoff=0`, reboot restores halted SDMA0) intact.

---

## 9. Files audited

- `src/phxbringup/core/ip/smu13.cpp` (`Metrics`, `step()`, `setup()`, mailbox helpers)
- `src/phxbringup/core/phx_ip.h` (`PmState`, `PmConfig`)
- `src/phxbringup/core/ip/gfxoff.cpp`, `gfxoff.h` (`unhaltSdma()`, `tick()`, register/message constants)
- `src/phxbringup/core/ip/sdma6.cpp`, `sdma6.h` (stop/resume/recovery register mapping)
- `src/phxbringup/core/ip/mes11_bootstrap.cpp` (`sdma_unhalt` reference path)
- `src/phxbringup/v2/PhxBringupService.cpp` (PM tick, `refreshSysctls()`, opt-in unhalt call site, sysctl rows)
- `tools/power/phx_gfxoff_soak.sh`, `tools/verify-gfxoff-soak.sh`
- `docs/GFXOFF-SDMA6-AUDIT.md`, `docs/GFXOFF-SDMA0-RESIDENCY.md`, `docs/SMU13-POWER-LEVELING.md`
- `docs/RELEASE-v0.9.0-DRAFT.md`, `KNOWN_ISSUES.md` (KI-10 / KI-11)
