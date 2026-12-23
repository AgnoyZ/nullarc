# phx-power-tune

A LaunchDaemon that applies two tunings at every boot and writes nothing else:

- **#14** — PhxBringup SMU power management (`debug.phx_pm_*`): GFX clock gating and the GFX
  clock policy of the Radeon 780M.
- **#21** — PhxCPPC (`debug.phx_cppc_*`): AMD CPPC / EPP for the Zen 4 cores.

It changes sysctls only: no EFI, kext, SIP or phxboot edits, so a bad value costs a reboot, not a
boot loop. Without #14 it applies only the CPPC tuning, without #21 only the GPU tuning, and
without both it does nothing.

With `--watch` (the shipped LaunchDaemon plist passes it; `PMF_WATCH=1` by default) the daemon stays
resident after the boot apply as a low-overhead PMF/EC guard: it polls only lightweight sysctls and the
AC/battery source, writes nothing while healthy, and refuses every write at or above
`PMF_THERM_CEIL_C` (78 °C). An anomaly (`debug.phx_pm_stapm_cur_mw` below `PMF_STAPM_FLOOR_W` or
`debug.phx_pm_throttler & 0x3`) is actionable **only under load** (`debug.phx_pm_socket_mw >=
PMF_LOAD_MIN_MW`, default 25000 mW): at idle the daemon never heals, never counts strikes and never
backs off, so the EC's idle `stapm_cur` reporting cannot churn DYTC/ALIB writes. Under load,
`PMF_ANOMALY_STREAK` consecutive anomalous samples (default 2) confirm a heal and
`PMF_HEAL_COOLDOWN_S` (default 30 s) spaces heal attempts; the heal reasserts DYTC DUAP and sends the
17-byte `\_SB.ALIB(0x0C)` power limit through `debug.phx_pmf_dytc_reassert` / `debug.phx_pmf_alib_mw`.
After three failed heals with `stapm_cur < 25 W` it backs off and temporarily lowers
`debug.phx_cppc_max` to `PMF_BACKOFF_CPPC_MAX` (130) until `stapm_cur >= 40 W` or the system stays
idle through the `PMF_BACKOFF_S` window. The watch loop never reads `debug.phx_pmf_dytc_status`; the
`PhxCPPC 1.0.4` kext serves that sysctl from a 5 s TTL cache. Battery mode uses 25 W +
`CPPC_BATT_MAX=135`; AC uses 45 W + `CPPC_MAX` (or 160 when `CPPC_MAX` is not 1..255).
`AdapterDetails.Watts=60` from `SMCBatteryManager` is ignored. `PMF_WATCH=0`, the `phxpm-off` kill
switch, or running the script without `--watch` keeps the original one-shot behavior. Without
`--watch` the script exits after the boot apply as before.

When the PhxBringup v2 startup package is installed, its gate file
`/Users/Shared/phx-v2/startup/pm-gate.conf` names the startup runner and the startup config, and
the GPU PM tuning then runs only if **this boot's** startup is ready (`--boot-state` 0) and the
runner's `--pm-ready` passes (build 36: the v2 contract, both queues and a valid DPM range; build
34: the DPM range). `state=1` alone is never enough. Without the gate file the original
`state==1` behavior is kept, and the CPPC tuning stays independent in every case.

## Install

```sh
sudo tools/phx-power-tune/install.sh
```

This installs the script to `/Library/Application Support/Nullarc/phx-power-tune.sh`, the default
config to `/Library/Preferences/local.nullarc.phx-power-tune.conf` (an existing config is kept)
and the daemon to `/Library/LaunchDaemons/`, then bootstraps it. It runs at load, once
(`KeepAlive` is off), and waits for `phxboot` to finish before it touches anything.

## Tuning

Edit the config and run the daemon again to apply it now:

```sh
sudo launchctl kickstart -k system/local.nullarc.phx-power-tune
```

| Key | Default | Meaning |
|---|---|---|
| `PM_CG` | `1` | #14 GFX clock gating (MGCG + CGCG/CGLS, SDMA0 CGCG): `1` on, `0` off |
| `PM_MODE` | `1` | #14 GFX clock policy: `0` PMFW default, `1` AUTO range, `2` kext governor |
| `PM_GFX_MAX` | `0` | #14 GFX ceiling in MHz; `0` is the PMFW's full DPM range |
| `CPPC_ENABLE` | `1` | #21 enable AMD CPPC; `0` leaves the CPU alone |
| `CPPC_BOOST` | `1` | #21 Core Performance Boost: `1` on, `0` off |
| `CPPC_MIN` | `-2` | #21 lowest performance: `-2` each CPU's own lowest non-linear, `-1` keep |
| `CPPC_MAX` | `-2` | #21 highest performance: `-2` each CPU's own (keeps the preferred cores) |
| `CPPC_EPP` | `128` | #21 energy-performance preference: `0` performance … `255` power (values `< 96` are refused unless started with `--unsafe-epp`; `64` trips the throttler) |
| `PHX_SDMA_UNHALT` | `0` | Stage 2 opt-in: `1` unhalts SDMA0 via `phxctl` with readback verification |
| `PHX_GFXOFF` | `0` | Stage 2 opt-in: `1` arms `debug.phx_gfxoff` after all guards and a 60 s healthy settle |
| `PM_GFX_MIN` | `0` | #14 GFX floor in MHz for mode 1/2; `0` leaves `debug.phx_pm_gfx_min` untouched |
| `PMF_WATCH` | `1` | 1 = resident PMF/EC guard under `--watch`; 0 = one-shot only |
| `PMF_POLL_S` | `3` | watch poll interval (1..60 s) |
| `PMF_STAPM_FLOOR_W` | `35` | healthy AC STAPM floor in W |
| `PMF_LOAD_MIN_MW` | `25000` | `socket_mw` load gate in mW; below it (idle) anomalies never heal (`0` = legacy always-on) |
| `PMF_THERM_CEIL_C` | `78` | thermal ceiling in °C; at or above it every watch write is suppressed |
| `PMF_AC_LIMIT_MW` | `45000` | AC ALIB(0x0C) wall in mW (15000..50000) |
| `PMF_BATT_LIMIT_MW` | `25000` | battery ALIB(0x0C) wall in mW (15000..50000) |
| `CPPC_BATT_MAX` | `135` | battery `debug.phx_cppc_max` |
| `PMF_BACKOFF_CPPC_MAX` | `130` | backoff `debug.phx_cppc_max` |
| `PMF_HEAL_COOLDOWN_S` | `30` | minimum seconds between loaded heal attempts |
| `PMF_BACKOFF_S` | `60` | extended heal interval in backoff; also the idle recovery window |
| `PMF_WRITE_GAP_S` | `2` | gap between reassert and ALIB writes (kernel cooldown is 1 s) |
| `PMF_RECOVER_W` | `40` | `stapm_cur` at or above this restores the AC CPPC ceiling |
| `PMF_BACKOFF_W` | `25` | after 3 heals below this, enter backoff |
| `PMF_ANOMALY_STREAK` | `2` | consecutive loaded anomaly samples before a heal |
| `DYTC_BOOT_MODE` | `keep` | Item 267 one-shot boot DYTC mode applied once after the v2 gate/fault checks: `keep`/`off`/`0`/unset no write, `duap`/`1` → `debug.phx_pmf_dytc_reassert=1` (DUAP 50 W), `dupf`/`2` → `=2` (DUPF 65 W), `dubt`/`3` → `=3` (DUBT 22 W); invalid values warn and skip. Requires `debug.phx_pmf_supported=1` and `debug.phx_pmf_disarmed=0`; never written inside the `--watch` loop and never while `PMF_WATCH_WRITE=0` |

Legacy Item 245 config keys are still accepted silently so an existing config parses cleanly:
`PMF_CONFIRM_SAMPLES` maps to `PMF_ANOMALY_STREAK`, `PMF_FALLBACK_CPPC_MAX` maps to
`PMF_BACKOFF_CPPC_MAX`, and `PMF_HEAL_INTERVAL_S` is honoured only when it is longer than
`PMF_HEAL_COOLDOWN_S` (the old 10 s default cannot lower the new 30 s cooldown floor).

A value that is not a whole number, or is outside its range, is ignored with a warning and the
default is used; it never reaches a sysctl. `DYTC_BOOT_MODE` is the one string key: unknown values
log a warning and are treated as `keep` (fail-closed, never a non-zero boot exit).

## What keeps it safe

- **Kill switch:** `sudo touch /Users/Shared/gpu/phxpm-off`. While the file exists every boot
  skips the tuning, before anything is written. The opt-in GFXOFF/SDMA block additionally
  refuses while `/Users/Shared/gpu/phxsdma-off` or `/Users/Shared/gpu/phxgfxoff-off` exists.
- **GFXOFF/SDMA opt-in guards (default off):** both `PHX_SDMA_UNHALT` and `PHX_GFXOFF` default
  to `0`. When enabled they require the v2 boot-state/pm-ready gate, all five Phx fault counters
  at `0`, an absent `/var/db/phxgfxoff.pending` marker, and `CPPC_EPP >= 96`. The marker is
  written before any SDMA0/GFXOFF write and cleared only after a 60 s healthy WindowServer +
  zero-fault settle check; failure disables GFXOFF, restores SDMA0 registers and leaves the
  marker as a boot-loop brake.
- **Safe boot:** nothing is written when `kern.safeboot` is `1`.
- **It waits** up to 180 s for `phxboot` to finish (no `/var/db/phxboot.pending`), WindowServer to
  be up and the sysctls of both kexts to answer. When the time is over it goes on with what is
  there, so a machine without #14 or #21 is tuned after the full wait.
- **v2 startup gate:** with `/Users/Shared/phx-v2/startup/pm-gate.conf` present, GPU PM waits for
  `--boot-state` 0 and then `--pm-ready` (the same wait budget). A failed boot refuses at once; a
  pending one is retried and then refused. The gate file is plain `KEY=value`
  (`PHX_V2_GATE_TOOL`, `PHX_V2_GATE_CONFIG`, absolute paths only), is never sourced, and an
  unusable file falls back to the legacy gate.
- **Health guard:** before the GPU tuning the fault counters must be zero; if one grows, or
  WindowServer changes, within 2 s after it, the GPU tuning is put back to
  `cg=0 mode=0 gfx_max=0`. A counter a kext does not export reads as 0.
- **Dry run:** `sudo PHX_TUNE_DRY_RUN=1 "/Library/Application Support/Nullarc/phx-power-tune.sh"`
  logs the writes it would make.

The log is `/var/log/phx-power-tune.log`. To see what is in effect: `sysctl debug.phx_pm_gfxclk
debug.phx_pm_busy debug.phx_pm_socket_mw` (#14) and `sysctl debug.phx_cppc_dump` (#21).

## Uninstall

```sh
sudo tools/phx-power-tune/uninstall.sh                  # removes the daemon and its files
sudo tools/phx-power-tune/uninstall.sh --revert-runtime  # … and puts the GPU PM sysctls back
```

## Test

```sh
make test-phx-power-tune
```

Offline and macOS only (`plutil`): the daemon, installer and uninstaller run against fake
`sysctl`, `pgrep`, `id` and `launchctl`, with every system path redirected into a temporary tree.

`make test-phx-pmf` additionally runs the Item 245/248 core/daemon suites: `tests/test_phx_pmf_core.cpp`
(ASan/UBSan, pure `PhxPmfCore`, including the DYTC status TTL cache and post-apply refresh),
`tests/test_phx_power_tune_pmf.py` (37 end-to-end scenarios with fake sysctl/ioreg/pmset/sleep/date,
including read-only watch default, idle load gating, debounce, cooldown, backoff/recovery, legacy
config parsing, zero `dytc_status` reads and every `DYTC_BOOT_MODE` value/guard),
`tests/test_phx_power_tune.py` and `tests/test_phxcppc.py`.
`PHX_TUNE_WATCH_MAX_POLLS` is a test-only bound on the watch loop; leave it unset in production.

`PHX_TUNE_CONF`, `PHX_TUNE_OFF`, `PHX_TUNE_MARK`, `PHX_TUNE_LOG`, `PHX_TUNE_WAIT_MAX`,
`PHX_TUNE_GUARD_S`, `PHX_TUNE_V2_GATE`, `PHX_TUNE_V2_PYTHON`, `PHX_TUNE_PHXCTL`,
`PHX_TUNE_SDMA_OFF`, `PHX_TUNE_GFXOFF_OFF`, `PHX_TUNE_GFXOFF_PENDING` and
`PHX_TUNE_GFXOFF_SETTLE_S` override the paths and timings for that test; leave them unset
otherwise. The v2 gate tests run the real `phx_v2_startup.py` with its
`commands` config paths pointed at fakes, so the daemon behavior is proven through its real entry
point, not only through the Python gate.
