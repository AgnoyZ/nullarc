# Wave 9A W9-GFXOFF — Controlled GFXOFF/SDMA6 Idle-Power A/B Runbook

Status: **offline implementation + verification plan only.** This document does not authorize a live run.
A live A/B soak requires explicit owner approval under the hardware safety gate in `AGENTS.md`. The Wave 9A
PR itself performs zero live mutation: no `sysctl -w`, no EFI/AuxKC/NVRAM/SIP/AMFI change, no reboot, no GPU
workload. `kKextBuild` remains **36**.

## 1. What changed in Wave 9A (offline)

1. **Kernel telemetry (read-only).** SMU 13.0.4 `ThrottlerStatus` diagnostics distinguish an isolated
   transient `EDC_GFX` (bit 12 = 4096) pulse from sustained/hard throttling:
   - `debug.phx_pm_throttler_mask_seen` — bitwise OR of every sample since boot
   - `debug.phx_pm_edc_gfx_count` — samples with `EDC_GFX` set
   - `debug.phx_pm_edc_gfx_consec` — current consecutive `EDC_GFX` run
   - `debug.phx_pm_edc_gfx_max_consec` — longest consecutive run
   - `debug.phx_pm_throttler_hard_count` — samples with any hard bit (see §2)
   The pure classifier lives in `src/phxbringup/core/ip/throttler_diag.h` and is covered by
   `tests/core/test_smu13_throttler_diag.cpp` (`make test-core`).
2. **Soak harness (`tools/power/phx_gfxoff_soak.sh`).**
   - Default remains **strict**: any nonzero `debug.phx_pm_throttler` at preflight/during soak fails closed.
   - New explicit opt-in `--allow-transient-edc-gfx[=N]` (default N=2, max 10) tolerates only bounded transient
     `EDC_GFX`; `--max-edc-gfx-consec N` and `--max-temp-c C` tune the bound/temperature gate.
   - New `--baseline-sec N` records a GFXOFF-OFF baseline before arming, and `summary.json` now carries an
     `idle_power_ab` section plus a `throttler` bit histogram and mask histogram.
   - SDMA0 state is read from the actual build-36 keys: `debug.phx_gfxoff_sdma_ok` (plus
     `debug.phx_gfxoff_sdma_f32/cntl/cgcg/status/rb_cntl`) and ioreg `phx-sdma0-halted`. There are no
     `debug.phx_sdma6_*` sysctls on `kKextBuild=36`.
3. **A/B report / key probe (`tools/bench/p12_sdma6_gfxoff_soak.py`).** Strictly read-only: it builds the
   idle-power A/B report from `soak.csv`/`summary.json` and can probe the live key family (`--check-keys`).
4. **OID budget.** The 5 new read-only rows take registered demand to **139/256**, leaving **117** free slots.
   `tests/core/test_sysctl_oid_capacity.cpp` enforces this and `kKextBuild == 36`.

## 2. Throttler policy (SMU 13.0.4 DriverIf 8)

| Bits | Name | Policy |
|---:|---|---|
| 0 | `SPL` | Benign package power-limit status (tolerated only under opt-in) |
| 1 | `FPPT` | Benign package power-limit status (same) |
| 2 | `SPPT` | Benign package power-limit status (same) |
| 3 | `SPPT_APU` | Benign package power-limit status (same) |
| 4–6 | `THM_CORE`, `THM_GFX`, `THM_SOC` | **Hard fail-closed, always** |
| 7–8 | `TDC_VDD`, `TDC_SOC` (VR/TDC) | **Hard fail-closed, always** |
| 9–10 | `PROCHOT_CPU`, `PROCHOT_GFX` | **Hard fail-closed, always** |
| 11 | `EDC_CPU` | **Hard fail-closed, always** |
| 12 | `EDC_GFX` (4096) | Only opt-in transient: consec ≤ N, temps safe, faults 0, SDMA unhalted |
| 13–15 | reserved / unknown | **Hard fail-closed, always** |

A transient `EDC_GFX` sample is tolerated **only when all of the following are true** in the same sample:
`consecutive_edc_gfx <= N`, `gfx_temp` and `soc_temp` readable and ≤ `--max-temp-c` (default 90 °C),
`debug.phx_pm_errors == 0`, all 7 fault counters `== 0`, and `debug.phx_gfxoff_sdma_ok == 1`. Any sustained
`EDC_GFX`, any thermal/TDC/VR/PROCHOT/`EDC_CPU`/reserved bit, any SDMA halt/error, or any fault-counter
increment aborts immediately and restores `debug.phx_gfxoff=0`.

## 3. Preconditions for a future owner-approved run

- `phx-build = 36`, `phx-boot-state = 2`, strict AMFI/NMTrust healthy, `phx-debug = No`.
- All 7 fault counters and `debug.phx_vcn_gpuvm_faults` are `0`; WindowServer PID recorded.
- `debug.phx_cppc_epp = 160` (golden ThinkBook baseline; 128 is also accepted) and `debug.phx_pm_stapm_cur_mw`
  ≈ 50 W (not < 25 W).
- The Wave 9A kext revision (with the 5 throttler-diagnostic OIDs) is staged/installed through the approved
  workflow; `kKextBuild` must remain 36. Verify the new rows exist before trusting the histogram.
- SDMA0 unhalted by the documented opt-in path (`debug.phx_gfxoff_sdma_ok = 1`, ioreg `phx-sdma0-halted = 0`).
- Keep the kill switches and rollback (`debug.phx_gfxoff=0`, reboot restores halted SDMA0) intact.

## 4. Commands (owner-approved live run only)

All commands are `nice -n 15`, offline-first, and write only to the harness output directory.

```sh
# 0. Read-only live key probe: proves the build-36 SDMA/GFXOFF/throttler key family is present.
nice -n 15 python3 -B tools/bench/p12_sdma6_gfxoff_soak.py --check-keys

# 1. Dry-run the exact plan (zero live calls).
nice -n 15 bash tools/power/phx_gfxoff_soak.sh --dry-run \
    --baseline-sec 60 --duration 300 --sample-sec 5 --allow-transient-edc-gfx=2

# 2. Owner-approved controlled A/B: 60 s GFXOFF-OFF baseline, then 300 s idle soak with
#    bounded transient EDC_GFX tolerance (N=2). Any hard/sustained bit aborts and restores the gate.
sudo nice -n 15 bash tools/power/phx_gfxoff_soak.sh --live \
    --baseline-sec 60 --duration 300 --sample-sec 5 --allow-transient-edc-gfx=2

# 3. Strict control run (no transient allowance): the same plan with the opt-in flag removed.
sudo nice -n 15 bash tools/power/phx_gfxoff_soak.sh --live \
    --baseline-sec 60 --duration 300 --sample-sec 5

# 4. Clean report consumed by the owner/reviewer.
nice -n 15 python3 -B tools/bench/p12_sdma6_gfxoff_soak.py \
    --report build/gfxoff-soak-<stamp>/soak.csv \
    --summary build/gfxoff-soak-<stamp>/summary.json \
    --out build/gfxoff-soak-<stamp>/ab-report.json
```

## 5. Acceptance evidence (must all hold)

- `summary.json`: `pass = true`, `abort_reason = ""`, `windowserver_pid_stable = true`.
- `gfxoff.entries_delta > 0`, `gfxoff.wakes_delta > 0`, `gfxoff.errors_max = 0`, `gfxoff.sdma_ok_last = 1`.
- All 7 `fault_counters[*].all_zero = true`.
- `throttler.hard_bit_samples = 0`; `throttler.ok = true`; the bit histogram contains only benign bits and
  bounded `EDC_GFX`; `max_consecutive_edc_gfx_csv <= N`; kernel `edc_gfx_max_consec <= N`.
- `idle_power_ab.ready = true`; the idle/socket (`socket_mw`), APU (`apu_mw`) and VDD (`vdd_mw`) deltas versus
  the GFXOFF-OFF baseline are recorded. The expected direction is a lower idle power in the soak window.
- Temperatures during any `EDC_GFX` sample stay below the configured limit (`--max-temp-c`, default 90 °C).

## 6. Abort / rollback

The harness restores `debug.phx_gfxoff=0` on every abort, signal, or normal exit. On failure:

1. Confirm `debug.phx_gfxoff=0` and `debug.phx_gfxoff_errors` is stable.
2. Run the read-only health check (`tools/nullarc_health_check.py --strict`) and confirm all fault counters 0.
3. Leave `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` in `phx-power-tune.conf`; a reboot restores the halted-SDMA0
   baseline. Do not retry with a looser bound; investigate the `throttler.mask_histogram` and temperatures first.

Do **not** remove the transient gate, increase `--max-edc-gfx-consec` beyond 10, or ignore a hard bit to make a run
pass. The default strict policy is the safe control; the opt-in flag is an evidence-gathering tool, not a new
baseline.

## 7. GFXOFF/SDMA0 state-machine audit (Wave 9A)

Audited `src/phxbringup/core/ip/gfxoff.cpp` / `gfxoff.h`, `src/phxbringup/core/ip/smu13.cpp`, and the PM-tick
call sites in `src/phxbringup/v2/PhxBringupService.cpp` (`applyTuningInputs`, `gfxoffTick`, `unhaltSdma`):

- All enable/disable/arm/wake transitions take the rank-Client `lock_`; `enabled_`/`allowed_`/`faultDisabled_`
  are atomic, and `parked()` is lock-free so `smu13SetGfxParked()` can suppress `cgPolicy` GC register access.
- Runtime `debug.phx_gfxoff` writes latch only on the PM tick (`setEnabled`), never in a sysctl handler. 1 → 0
  wakes GFX (`DisallowGfxOff` + bounded `GRBM_STATUS` poll) before returning; a failed wake stays `Refused`
  with `allowed_` set and is retried, never masked as `Allowed`.
- `unhaltSdma()` wakes parked GFX first, rejects unpowered/all-ones decode, writes HALT clear + `SDMA0_CNTL`
  bit 28 + `RLC_CGCG_CTRL` bit 1, and re-halts/rolls back on any read-back mismatch (fail-closed).
- The controller has **no CPPC_EPP dependency**; the golden `CPPC_EPP=160` value is enforced only by the soak
  harness preflight. `tests/core/test_gfxoff_sdma0.cpp` now exercises runtime 1 → 0 → 1 toggling while parked
  and while a hold is active (no stale `allowed_`/refcount/state, no gate-off re-arm), alongside the existing
  rollback, wake-retry, refcount and fault-disable cases.
