# Item 267 — STAPM Cliff No-Reboot A/B Matrix and PMF/Watch Offline Fix

Date: 2026-12-23. Host: ThinkBook 16 G6+ AHP (Ryzen 7 8845H / Radeon 780M, Darwin 25.6.0,
PhxBringup build 36, PhxCPPC 1.0.4). Scope: owner-approved reversible single-variable A/B
(no reboot, no EFI mount, no kext/bundle/AuxKC/NVRAM change, no GPU/Metal probe) plus an
offline-only code fix for `PhxPmfCore` DYTC v5 decode and the `phx-power-tune --watch` loop.

All Part 1 raw artifacts live under `/Users/Shared/nullarc-stutter-rca-20261223/ab-20261223/`:
`sample1hz.py`, `gate.py`, `summarize.py`, `t0-baseline.csv`, `t1-watch-off.csv`,
`t3-quiet-idle.csv`, `t4-cppc-max130.csv`, `t4b-cppc-boost0.csv`, `t5-gfx-max800.csv`,
`t6-alib-probe.log`, `t3-host-load.txt`.

---

## Part 1 — Reversible no-reboot A/B matrix (live, 17:45–17:58 CST)

### 1.1 Method and safety gate

- 1 Hz sampler uses `sysctlbyname` for the 14 fast cached keys (`stapm_cur`, `stapm_opn`,
  `throttler`, `hard_cnt`, `socket_mw`, `memclk`, `gfxclk`, `gfx_temp`, `zc_flips`,
  `pmf_applies`, `pmf_errors`, `cppc_max`, `cppc_epp`, `cppc_boost`) plus `load1`. It never
  reads `debug.phx_pmf_dytc_status`, so no live `VPC0.DYTC(2)` ACPI evaluation is triggered.
- `gate.py` ran before and after every phase: WindowServer PID == 204, all 8 fault counters
  (`phx_pm_errors`, `phx_hang_kills`, `phx_soft_resets`, `phx_uma_vram_faults`,
  `phxfb_zc_faults`, `phx_vcn_errors`, `phx_vcn_resets`, `phx_vcn_gpuvm_faults`) == 0,
  `debug.phx_device_lost == 0`, `disk0s1` `Mounted: No`. Every gate returned `"ok": true`;
  no fault counter ever became non-zero. `CPPC_EPP` stayed 160 (>= 96) for the entire run.
- Phases ran strictly sequentially with one variable changed at a time and immediate readback
  restore. `/Users/Shared/gpu/phxpm-off` stayed present from T1 through T6 so the resident
  watch could not confound T3–T6.

### 1.2 T0 baseline snapshot (`t0-baseline.csv`, 17:45:10 CST)

| Key | Value |
|---|---|
| `debug.phx_cppc_boost` / `max` / `epp` / `min` / `apply` / `enable` | 1 / 160 / 160 / -2 / 1 / 1 |
| `debug.phx_pm_mode` / `cg` / `gfx_min` / `gfx_max` | 1 / 1 / 0 / 0 |
| `debug.phx_pm_softmax` / `hardmin` | 2700 / 800 |
| `debug.phx_pmf_applies` / `errors` / `rejected` / `disarmed` | 6 / 0 / 0 / 0 |
| `debug.phx_pmf_alib_mw` / `supported` | 45000 / 1 |
| `debug.phx_pmf_dytc_ver` / `dytc_mode` (old kext decode) | 2225410 (0x0021F502) / 65537 (0x00010001) |
| `debug.phx_pm_throttler_hard_count` | 7 |
| `/Users/Shared/gpu/phxpm-off` exists | 0 (absent) |

### 1.3 Results

Each CSV is 1 Hz; "SPL=1" counts samples with `(throttler & 0x1) != 0`; "flips dip" counts
seconds with `zc_flips` delta < 30/s.

| Phase (17:xx CST) | Samples | SPL=1 samples (%) / episodes | memclk=400 s | `stapm_cur` min–max (median) W | `stapm_opn` | `socket_mw` min–max | flips/s min–med–max (dip s) | `pmf_applies` Δ | `hard_cnt` | load1 med / max |
|---|---|---|---|---|---|---|---|---|---|---|
| **T1** watch off (`phxpm-off`), 17:45:40–17:47:40 | 120 | 37 (30.8%) / 21 | 41 | 5–50 (27.5) | 54 | 3200–26962 | 4–15–84 (80) | 0 | 7→7 | 6.47 / 8.7 |
| **T3** quiet-idle, 17:47:52–17:49:51 | 120 | 34 (28.3%) / 16 | 33 | 4–50 (29.5) | 54 | 3344–27924 | 2–67–90 (45) | 0 | 7→7 | 6.34 / 7.91 |
| **T4** `CPPC_MAX=130`, 17:50:08–17:52:07 | 120 | 31 (25.8%) / 17 | 18 | 4–50 (31.0) | 54 | 3188–23461 | 0–65–104 (40) | 0 | 7→7 | 6.47 / 7.53 |
| **T4b** `CPPC_BOOST=0`, 17:52:24–17:53:53 | 90 | 24 (26.7%) / 10 | 23 | 4–50 (39.0) | 54 | 3906–33497 | 0–12–82 (68) | 0 | 7→7 | 6.46 / 7.02 |
| **T5** `PM_GFX_MAX=800`, 17:54:19–17:56:18 | 120 | 18 (15.0%) / 12 | 18 | 7–50 (44.0) | 54 | 3152–21264 | 0–0–2 (119) | 0 | 7→7 | 4.11 / 4.94 |

Notes and honest confounds:

- **T1 watch stop:** `phxpm-off` created at 17:45:15. The watch performed one last heal at
  17:45:16–18 (`applies` 6→8) and logged `watch: kill switch present ... exiting` /
  `watch: done` at 17:45:21. No live watch process remained; `applies` stayed 8 over three
  reads 6 s apart. **The cliff persisted with the watch stopped** (37/120 s SPL=1, 21 episodes,
  41 s at memclk 400): watch writes are not the trigger and stopping them does not cure it.
- **T3 is not a pristine quiet host.** Concurrent Wave 16 offline work was running in other
  worktrees: `ps` repeatedly showed one to three `log` processes at ~90–105 % CPU
  (`t3-host-load.txt`), load1 median 6.3–6.5 across T1/T3/T4. The cliff persisted anyway
  (34/120 s SPL=1, 16 episodes).
- **T4 / T4b readback:** T4 CSV shows `cppc_max=130, epp=160, boost=1` for all 120 rows;
  restored to 160/160/1 at 17:52:12. T4b CSV shows `cppc_max=160, epp=160, boost=0` for all
  90 rows; restored to 160/160/1 at 17:54:00. Neither CPU ceiling nor disabling Core
  Performance Boost removed the cliff (~26 % SPL=1 in both).
- **T5 readback:** `debug.phx_pm_gfx_max=800`, `softmax=800` at apply (17:54:07); restored
  to `gfx_max=0`, `softmax=2700` at 17:56:24. `gfxclk` stayed 800 MHz in every T5 row. The
  lower SPL=1 fraction (15.0 %) is **confounded by host activity**: `zc_flips` was 0–2/s for
  119 s (static desktop, load1 median 4.1) versus 65–67/s median in T3/T4. The cliff itself
  still occurred (12 episodes, 18 s at memclk 400). Flip-rate dips are therefore only
  comparable between phases with similar compositor activity.
- T4b also showed `gfxclk` briefly at 917/964 MHz (the GPU cap was restored to 0 by then) and
  `gfx_temp` up to 4937 (0.01 °C units = 49.37 °C).

### 1.4 T6 — `ALIB(0x0C)` efficacy probe (`t6-alib-probe.log`, 17:56:56–17:57:30)

Sequence: 3 baseline samples → `debug.phx_pmf_alib_mw=15000`, sleep 3 s, 10 × 1 Hz samples →
`=50000`, sleep 3 s, 10 × 1 Hz samples → restore `=45000`, sleep 2 s, verify.

| Step | `alib_mw` readback | `pmf_applies` | `errors` / `rejected` / `disarmed` | `stapm_opn` (all samples) | `stapm_cur` samples | `throttler`/`memclk` |
|---|---|---|---|---|---|---|
| before (×3) | 45000 | 8 | 0 / 0 / 0 | 54 | 50, 50, 50 | 0 / 937 |
| apply 15000 | 45000→15000 (rc 0) | 9 | 0 / 0 / 0 | **54** | 37, 44, 48, 49, 50, 50, 35, 30, 43, 47 | one SPL=1/memclk=400 sample at 17:57:08 |
| apply 50000 | 15000→50000 (rc 0) | 10 | 0 / 0 / 0 | **54** | 50, 50, 13, 16, 38, 44, 48, 49, 50, 50 | one SPL=1/memclk=400 sample at 17:57:18 |
| restore 45000 | 50000→45000 (rc 0) | 11 (then 12 from the script's idempotent exit-trap re-write of 45000) | 0 / 0 / 0 | 54 | 39, 45 | 0 / 937 |

**Conclusion:** `ALIB(0x0C)` is a proven no-op with respect to the STAPM telemetry on CB-01.
All three accepted writes (`applies` 8→9→10→11, `errors=0`, `rejected=0`, `disarmed=0`) left
`StapmOpnLimit` pinned at 54 W and produced no dose-response in `StapmCurrentLimit` between
15000 mW and 50000 mW; the single low-STAPM excursions during the 15000 and 50000 windows
are the same spontaneous SPL=1/memclk=400 cliff + recovery ramp seen in every other phase
(including baseline). `phx_pmf_errors=0` only proves the ACPI method returned. This matches
the RCA warning that CB-01's `A032` tag map may forward `ALIB` tags to unrelated SMU13
messages (the Firebat reference maps tags 0x05/0x06/0x07 to 0x14/0x15/0x16, not STAPM/fPPT/sPPT).

### 1.5 End-of-A/B restore (verified 17:58:06 CST)

- `debug.phx_cppc_max=160`, `cppc_epp=160`, `cppc_boost=1`, `cppc_min=-2`, `cppc_apply=1`.
- `debug.phx_pm_mode=1`, `pm_cg=1`, `gfx_min=0`, `gfx_max=0` (`softmax=2700`).
- `debug.phx_pmf_alib_mw=45000`, `applies=12`, `errors=0`, `rejected=0`, `disarmed=0`.
- `/Users/Shared/gpu/phxpm-off` **removed**; `local.nullarc.phx-power-tune` had exited on the
  kill switch (`KeepAlive=false`), so it was restored with
  `launchctl kickstart -k system/local.nullarc.phx-power-tune` (17:57:45). The daemon re-ran
  its normal boot apply with the unchanged conf (same baseline values) and is running
  `--watch` again (pid 96120).
- Final gate: WindowServer PID 204, all 8 fault counters 0, `device_lost=0`,
  `disk0s1 Mounted: No`.

Operational note: `phxpm-off` is a boot-tuning kill switch, not a clean way to silence the
watch (it exits the daemon and launchd does not restart it, and a reboot while it exists would
skip `PM_CG=1`/`PM_MODE=1`/`CPPC` tuning). To disable only the resident watch, set
`PMF_WATCH=0` in `/Library/Preferences/local.nullarc.phx-power-tune.conf` and kickstart the
daemon; with the Item 267 script fix, the watch's own writes are off by default
(`PMF_WATCH_WRITE=0`) while boot tuning remains intact.

### 1.6 Part 1 conclusion

The 540 MHz / 400 MHz SPL cliff is **not** caused or worsened by `--watch` writes (T1),
is **not** a CPU boost-transient effect (T4, T4b), and is **not** a GPU clock-boost effect
(T5). It continues under every tested single-variable change at ~15–31 % of seconds, with
`stapm_opn` fixed at 54 W and `memclk` 937→400 at each SPL=1 onset. That points to an
autonomous PMFW/EC STAPM/STT limit cycle rather than any sysctl-controlled ceiling, and
`ALIB(0x0C)` does not change the STAPM limits (T6).

---

## Part 2 — Offline fixes (branch `AgnoyZ/item267-pmf-dytc-decode-and-watch-fix`, base `origin/main` 912c622)

### 2.1 `PhxPmfCore` DYTC v5 decode and query opcode (`src/phxcppc/PhxPmfCore.{h,cpp}`, `PhxCPPC.cpp`)

- `kDytcCmdQuery` corrected from `0x00000001` (which is `DYTC_CMD_SET`, not a read-only query)
  to `0x00000000` (`DYTC_CMD_QUERY`); added `kDytcCmdSet = 0x00000001`,
  `kDytcCmdReset = 0x000001FF`. The read-only probe now sends `DYTC(0)` then `DYTC(2) GET`.
- DYTC v5 GET status masks corrected to Linux `ideapad-laptop.c`: function = `(raw >> 8) & 0xF`
  (bits [11:8]), mode = `(raw >> 12) & 0xF` (bits [15:12]). Removed the invented
  `lapmode`/`mmc` fields and masks (`0x0F`/`0x30`/`0xC0`/`0x30000`) that decoded CB-01's
  `0x0021F501` as function 1 / mode 0 / mmc 1 instead of **function 5 (DUAP) / mode 0xF
  (BALANCE)**. Vendor status bits are preserved verbatim in `DytcStatus::raw`.
- `decodeDytcVersionInfo()` decodes revision `(raw >> 28) & 0xF`, subrevision
  `(raw >> 16) & 0xFFF`, enabled `(raw >> 8) & 1`; revision 0 (e.g. the old `DYTC(1)` reply
  `0x0021F502`) is reported as unknown (all fields 0, `decodeDytcVersion()` returns 0) instead
  of `raw & 0xFF` = 2.
- `dytcModePacked()` now packs only function/mode into bits [11:8]/[15:12]; `PhxCPPC.cpp`
  sysctl descriptions updated (`raw DYTC(0) QUERY ...`, `function[11:8] mode[15:12]`).
- `tests/test_phx_pmf_core.cpp` updated with real CB-01 vectors `0x0021F501` / `0x0021F502`,
  the four command words `0x000FB001` / `0x00105001` / `0x0012B001` / `0x0013B001` (SET
  opcode, function, mode, valid fields), and v5 version decode vectors.
  `tests/test_phxcppc.py` had a stale assertion pinning `kDytcCmdQuery = 0x00000001u`; it was
  updated to `0x00000000u` so the existing suite stays green.

### 2.2 `phx-power-tune.sh` watch: read-only default, opt-in heal, fixed cliff criterion

The live `--watch` implementation lives in `tools/phx-power-tune/phx-power-tune.sh` (byte-identical
to `/Library/Application Support/Nullarc/phx-power-tune.sh`, SHA-256 `7b215039…`); the older
`tools/launchd/phx-power-tune.sh` is the pre-watch boot-only copy and was left untouched.

- **Read-only by default:** new `PMF_WATCH_WRITE=0` default. In this mode the resident watch
  reads `stapm_cur`/`throttler`/`socket_mw` only, logs a confirmed cliff episode once (and its
  clear once), and issues **zero** sysctl writes — no `dytc_reassert`, no `alib_mw`, no
  `cppc_max` backoff, no battery/AC profile writes. Explicit opt-in `PMF_WATCH_WRITE=1`
  (alias `PMF_WATCH_HEAL=1`) restores the legacy heal writes with the old cooldown/backoff/
  thermal-ceiling semantics. Boot-time `PM_CG`/`PM_MODE`/`CPPC`/opt-in GFX tuning is unchanged.
- **Fixed anomaly criterion:** a cliff is `(throttler & 0x1) != 0 && stapm_cur < PMF_STAPM_FLOOR_W`,
  **regardless of `socket_mw`** (the SPL cliff clamps socket power to 3–6 W, far below the old
  `PMF_LOAD_MIN_MW=25000` gate, which classified every real cliff as idle). A `throttler == 0`
  sample — including a low-STAPM recovery ramp — is never classified as a cliff. Episodes are
  debounced by `PMF_ANOMALY_STREAK` and logged once. `PMF_LOAD_MIN_MW` is still parsed for
  config compatibility but no longer gates detection or writes.
- **Tests:** `tests/test_phx_power_tune_pmf.py` updated (write-mode tests opt in explicitly)
  and extended with: default read-only zero-write detection of an SPL cliff at
  `socket_mw=3600` (3.6 W), AC/battery transition zero writes, the SPL-bit/low-stapm truth
  table (including `throttler=0` ramps and EDC/GFX bit 12), once-per-episode logging,
  `PMF_WATCH_WRITE=1` and `PMF_WATCH_HEAL=1` opt-in heals at low socket, and smooth-ramp
  backoff expiry. All 30 PMF tests, all 40 `test_phx_power_tune.py` tests, and all 8
  `test_phxcppc.py` tests pass; `test_phx_pmf_core` passes under ASan/UBSan; privacy audit
  passes.

### 2.3 Next steps / recommendation

1. Keep the watch read-only in production (`PMF_WATCH_WRITE=0` default); do not deploy the
   fix live without owner approval and the normal release/install path (Part 2 is offline only;
   the running daemon still uses the old script).
2. Treat `ALIB(0x0C)` writes as disabled/ineffective until the CB-01 `A032`/`A018` ASL proves
   which SMU13 messages tags 0x05/0x06/0x07 map to. Never re-enable them based on
   `phx_pmf_errors=0` alone.
3. Root-cause the STAPM/STT cycle next: expose read-only `SmuMetrics_t` `SkinTemp` /
   `CurTemp` / `DeviceState` / `FilterAlphaValue` / TDC-EDC / `AverageSocketPower` telemetry in
   `PhxBringup` (separate kext PR so it does not mix with `PhxCPPC`/watch changes), and obtain
   the CB-01 `VPC0.TCAM`/`DUAP`/`ALIB`/`A032`/`A018` + EC `_Qxx` ASL to see whether the PMFW or
   EC is driving the limit. The A/B matrix already excludes watch writes, CPU boost, and GPU
   boost as the trigger.

### 2.4 Files changed in this PR

- `src/phxcppc/PhxPmfCore.h`
- `src/phxcppc/PhxPmfCore.cpp`
- `src/phxcppc/PhxCPPC.cpp`
- `tools/phx-power-tune/phx-power-tune.sh`
- `tests/test_phx_pmf_core.cpp`
- `tests/test_phx_power_tune_pmf.py`
- `tests/test_phxcppc.py` (stale `kDytcCmdQuery` assertion only)
- `docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md`

---

## Part 3 — Follow-up: OEM DYTC mode whitelist (branch `AgnoyZ/item267-phxcppc-dytc-oem-modes`)

Base: `origin/main` after PR #214. Scope: offline-only `PhxCPPC`/`PhxPmfCore` change, unit tests,
staged binary parity report; no live kext swap, no EFI/AuxKC/NVRAM/sysctl changes.

- `debug.phx_pmf_dytc_reassert` now accepts the strict whitelist `{0=noop, 1=DUAP, 2=DUPF,
  3=DUBT}` mapped to fixed CB-01 `SSDT-1` `VPC0.DYTC` SET words:
  - `1` DUAP: `0x000FB001` (clear MMC) then `0x00105001` (SET fn 5 valid; `ITSV |= 0x20`,
    `ITSM=5`, 50 W OEM table).
  - `2` DUPF: `0x0012B001` (SET fn 11 mode 2 valid; `ITSV |= 0x800`, `MMCM=0x15`, `ITSM=0x15`,
    65 W OEM table `XSMU [65000, 13, 512, 3751, 10880]`).
  - `3` DUBT: `0x0013B001` (SET fn 11 mode 3 valid; `ITSV |= 0x800`, `MMCM=0x19`, `ITSM=0x19`,
    22 W OEM table `XSMU [22000, 171, 169, 4796, 7936]`).
- Any value outside `[0, 3]` (including negatives and raw DYTC words such as `0x0012B001` or
  `0x01FF`) returns `EINVAL` before any ACPI call and increments `rejected`. No arbitrary 32-bit
  word injection. Cooldown (1000 ms), 3-failure disarm, post-apply `DYTC(2)` status refresh and
  `applies`/`errors`/`rejected` accounting are unchanged.
- `decodeDytcStatus()` verified against CB-01 ASL vectors: DUAP `0x0021F501` (function 5, mode
  0xF), DUPF `0x08212B01` (function 0xB, mode 2, ITSV bit 11 set), DUBT `0x08213B01` (function
  0xB, mode 3, ITSV bit 11 set). DUPF/DUBT set `ITSV & 0x800`, which outranks DUAP's `ITSV & 0x20`,
  so revert to DUAP is always `0x000FB001` then `0x00105001`.
- `debug.phx_pmf_alib_mw` and its 17-byte `ALIB(0x0C)` encoder are kept backward-compatible.
  Per the CB-01 ACPI deep RCA, CB-01's OEM power path is the 27-byte `XSMU` packet via
  `VPC0.TCAM`/`DYTC` (tags `0x2E/0x26/0x27/0x2C/0x22`), not the 17-byte ALIB tags
  `0x05/0x06/0x07` (a proven no-op for `StapmCurrentLimit`).
- Tests: `tests/test_phx_pmf_core.cpp` (ASan/UBSan), `tests/test_phxcppc.py`, plus the existing
  PMF/power-tune suites. Staged build and parity report live under
  `/Users/Shared/nullarc-item267-stage-20261223/` (not in the repository).

---

## Part 4 — Zero-reboot DUPF boot persistence (`DYTC_BOOT_MODE`)

`tools/phx-power-tune/phx-power-tune.sh` gains an opt-in one-shot boot key `DYTC_BOOT_MODE`:

- `keep`/`off`/`0`/unset (default) = no write; `duap`/`1` → `debug.phx_pmf_dytc_reassert=1`;
  `dupf`/`2` → `=2` (65 W OEM DUPF); `dubt`/`3` → `=3` (22 W OEM DUBT). Any other value logs a
  warning and skips without a non-zero exit.
- Applied once in the boot apply path only, after the v2 gate/fault checks and the
  `/Users/Shared/gpu/phxpm-off` kill switch, and only when `debug.phx_pmf_supported=1` and
  `debug.phx_pmf_disarmed=0`. It never writes `debug.phx_pmf_alib_mw`, and the `--watch` loop
  keeps `PMF_WATCH_WRITE=0` read-only with zero `dytc_status` reads; a single post-apply
  `dytc_status`/`dytc_mode` read is logged in the one-shot apply.
- Offline coverage lives in `tests/test_phx_power_tune_pmf.py` (all modes/aliases, invalid value,
  supported/disarmed gates, kill switch, fault/gate skip, and `--watch` zero-write) and the shipped
  config check in `tests/test_phx_power_tune.py`.
