# phx-power-tune

A LaunchDaemon that applies two tunings at every boot and writes nothing else:

- **#14** — PhxBringup SMU power management (`debug.phx_pm_*`): GFX clock gating and the GFX
  clock policy of the Radeon 780M.
- **#21** — PhxCPPC (`debug.phx_cppc_*`): AMD CPPC / EPP for the Zen 4 cores.

It changes sysctls only: no EFI, kext, SIP or phxboot edits, so a bad value costs a reboot, not a
boot loop. Without #14 it applies only the CPPC tuning, without #21 only the GPU tuning, and
without both it does nothing.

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

A value that is not a whole number, or is outside its range, is ignored with a warning and the
default is used; it never reaches a sysctl.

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

`PHX_TUNE_CONF`, `PHX_TUNE_OFF`, `PHX_TUNE_MARK`, `PHX_TUNE_LOG`, `PHX_TUNE_WAIT_MAX`,
`PHX_TUNE_GUARD_S`, `PHX_TUNE_V2_GATE`, `PHX_TUNE_V2_PYTHON`, `PHX_TUNE_PHXCTL`,
`PHX_TUNE_SDMA_OFF`, `PHX_TUNE_GFXOFF_OFF`, `PHX_TUNE_GFXOFF_PENDING` and
`PHX_TUNE_GFXOFF_SETTLE_S` override the paths and timings for that test; leave them unset
otherwise. The v2 gate tests run the real `phx_v2_startup.py` with its
`commands` config paths pointed at fakes, so the daemon behavior is proven through its real entry
point, not only through the Python gate.
