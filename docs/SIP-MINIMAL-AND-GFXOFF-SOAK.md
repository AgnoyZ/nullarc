# Minimal-SIP (`0x803`/`0x843`) Trial and GFXOFF/SDMA0 Soak Runbook

Stage 1 (this repository change) is **offline only**: it fixes the installer SIP
parser, adds reversible config-plist tooling, adds opt-in GFXOFF/SDMA0 guards
that are strict `0` by default, and adds an offline-testable soak harness. No
live EFI, NVRAM, SIP value, AuxKC, LaunchDaemon or sysctl was changed.

Every Stage 2 step below requires explicit owner approval and a maintenance
window. Keep the rollback scripts and USB EFI backup intact throughout.

## Part A — Reversible minimal SIP (`0x803` / `0x843`)

### Masks and encoding

OpenCore stores `NVRAM.Add.7C436110-AB2A-4BBB-A880-FE41995C9F82.csr-active-config`
as 4-byte little-endian data (`NVRAM.Delete` for the same GUID is an array of
key names and must contain `csr-active-config`):

| Mask | Hex bytes | Base64 | Meaning |
|---|---|---|---|
| `0x87f` (current baseline) | `7f 08 00 00` | `fwgAAA==` | `0x001,0x002,0x004,0x008,0x010,0x020,0x040,0x800` |
| `0x803` (minimal runtime candidate) | `03 08 00 00` | `AwgAAA==` | Drops `0x004 TASK_FOR_PID` and `0x040 UNRESTRICTED_NVRAM` |
| `0x843` (conservative runtime fallback) | `43 08 00 00` | `QwgAAA==` | Drops `0x004` only; restores `0x040 UNRESTRICTED_NVRAM` for NVRAM helpers |

`boot_args_sha256` seals `boot-args` only; `csr-active-config` is independent.
Do **not** edit OpenCore `boot-args` in this trial or touch
`/Users/Shared/phx-v2/startup/startup-config.{m2,trial}.json`.

The installer (`tools/installer/nullarc_lib/model.py`) now accepts both legacy
`System Integrity Protection status: disabled.` (`0x87f`) and
`Custom Configuration` only when **both** `Kext Signing: disabled` and
`Filesystem Protections: disabled` are reported. Fully `enabled`, partial
custom configurations and unparsable output fail closed. `nullarc-ctl audit
--json` exposes `platform.sip_relaxed`, `platform.sip_flags`,
`platform.sip_detail` and `platform.sip_nvram_protections` alongside the
legacy `platform.sip` value.

### Pre-flight USB EFI backup checklist (Stage 2, before touching EFI)

1. Mount a known-good USB EFI backup volume and copy the working EFI tree
   byte-for-byte (`ditto` or `rsync -a`), including `EFI/OC/config.plist`.
2. Verify the copy: compare SHA-256 of both `config.plist` files and keep a
   copy off the machine (or on the USB stick itself, which must be bootable).
3. Confirm you can boot from the backup USB EFI in the OpenCore picker.
4. Record the current `csrutil status`, `nvram csr-active-config`,
   `debug.nmtrust_routed`, `debug.nmtrust_elsewhere`, PhxBringup build 36,
   PhxAccel load state, `phx-vcn-arena-pool-bytes = 134217728`, and all five
   fault counters = 0:
   ```sh
   sudo tools/security/verify_sip_trial.sh --expect 0x87f
   ```
5. Do not use the installer `install`/`upgrade` path as the SIP trial vehicle;
   it intentionally requires the relaxed SIP contract for AuxKC/PhxGPU work.
   Use `sip_trial_tool.py` on the EFI `config.plist` only in the approved
   window.

### Apply and boot the `0x803` trial

Dry-run first (zero modifications, default behavior):

```sh
sudo tools/security/sip_trial_tool.py \
  --target 0x803 \
  --config /Volumes/EFI/EFI/OC/config.plist \
  --backup-dir /private/var/db/nullarc-sip-trial
```

Confirm the report shows `DRY-RUN`, `boot-args unchanged: True`, the expected
`03080000` / `AwgAAA==` encoding, `plutil -lint: rc=0`, and `ocvalidate: rc=0`
when OpenCore's `ocvalidate` is installed.

Apply the trial copy:

```sh
sudo tools/security/sip_trial_tool.py \
  --target 0x803 \
  --config /Volumes/EFI/EFI/OC/config.plist \
  --backup-dir /private/var/db/nullarc-sip-trial \
  --apply
```

The tool validates a temporary same-directory copy with `plutil -lint` and
`ocvalidate` (when present), writes a timestamped `.bak`, generates an
executable `rollback-sip-087f.sh`, and atomically replaces `config.plist`.
It also ensures `csr-active-config` is listed in `NVRAM.Delete.<GUID>` and
refuses any change to `boot-args`.

Copy the generated backup and rollback script to the USB backup too, then
reboot. If the machine fails to boot, boot from the USB EFI and restore the
working EFI tree (or run the backup copy of `rollback-sip-087f.sh`).

After boot, run the read-only verification:

```sh
sudo tools/security/verify_sip_trial.sh --expect 0x803
```

Then opt in to the NVRAM write probe (the only mutating mode; it restores the
previous `phxfb-boot` / `IONVRAM-FORCESYNCNOW-PROPERTY` state afterwards):

```sh
sudo tools/security/verify_sip_trial.sh --expect 0x803 --test-nvram-rearm
```

### Decision tree

- **All checks pass and `VERDICT: 0x803 PASS`** — the reduced runtime mask
  works and `phx-m2-rearm.sh` can still write NVRAM without `0x040`. Keep
  `0x803` for runtime. Continue to Part B.
- **All runtime checks pass but `VERDICT: NEEDS_0x843 (NVRAM write refused)`**
  — apply the `0x843` fallback from the same starting conditions (or directly
  from `0x803`, which keeps the generated backup chain). The generated
  `rollback-sip-087f.sh` restores the pre-trial config captured in its own
  backup directory, so keep the original `0x87f` backup directory; if this is
  the sole trial from baseline, it restores `0x87f` directly:
  ```sh
  sudo tools/security/sip_trial_tool.py \
    --target 0x843 \
    --config /Volumes/EFI/EFI/OC/config.plist \
    --backup-dir /private/var/db/nullarc-sip-trial-843 \
    --apply
  ```
  Reboot, then verify:
  ```sh
  sudo tools/security/verify_sip_trial.sh --expect 0x843 --test-nvram-rearm
  ```
  Expect `RESULT: PASS (0x843)` and `VERDICT: 0x803 PASS` (NVRAM write works
  with `0x040` restored).
- **Boot failure, partial `Custom Configuration`, failed check, or NVRAM write
  refusal under `0x843`** — restore the pre-trial EFI config immediately:
  ```sh
  sudo bash /private/var/db/nullarc-sip-trial/rollback-sip-087f.sh
  ```
  Reboot and re-run `sudo tools/security/verify_sip_trial.sh --expect 0x87f`.
  Revert the trial and retain the output for review.

`verify_sip_trial.sh` exit codes: `0` pass, `1` any check failed, `2` NVRAM
write probe refused (`NEEDS_0x843`).

## Part B — Opt-in GFXOFF + SDMA0 unhalt and 30-minute soak

### Defaults and guards

`tools/launchd/phx-power-tune.sh` (mirrored in
`tools/phx-power-tune/phx-power-tune.sh`) keeps the Stage 2 opt-in strictly
off by default:

```ini
PHX_SDMA_UNHALT=0
PHX_GFXOFF=0
```

When either key is `1`, the daemon refuses to arm unless all of these pass:

1. The v2 boot-state (`--boot-state 0`) and `--pm-ready` gate passed.
2. Kill switches `/Users/Shared/gpu/phxpm-off`, `/Users/Shared/gpu/phxsdma-off`
   and `/Users/Shared/gpu/phxgfxoff-off` are absent.
3. `/var/db/phxgfxoff.pending` does not already exist. The marker is written
   **before** any SDMA0 unhalt or `debug.phx_gfxoff=1` write and is cleared
   only after a 60 s steady-state check with a stable WindowServer PID and all
   five Phx fault counters at 0 (plus `debug.phx_gfxoff_errors=0` and
   `debug.phx_gfxoff_reason=0` when GFXOFF is enabled). Any failure disables
   GFXOFF, restores SDMA0 registers and leaves the marker in place as a
   boot-loop brake.
4. All five fault counters are 0 before starting:
   `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
   `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`.
5. `CPPC_EPP` stays in the safe range (`>= 96`, golden baselines `128` generic /
   `160` ThinkBook 16 G6+ AHP). Values `< 96` (including the known-bad `64`
   that trips `debug.phx_pm_throttler=1` and clamps CPU cores near 540 MHz)
   are refused unless explicitly started with `--unsafe-epp`.

`PHX_SDMA_UNHALT=1` unhalts SDMA0 through `phxctl` debug selectors with
readback verification (clear `SDMA0_F32_CNTL` bit 0 at `0xF89A`, set
`SDMA0_CNTL` bit 28 at `0x127C`, set `SDMA0_RLC_CGCG_CTRL` bit 1 at `0x12BC`).

### Stage 2 enablement (explicit owner approval)

1. Complete Part A and confirm the selected SIP mask passes verification.
2. Edit `/Library/Preferences/local.nullarc.phx-power-tune.conf`:
   ```ini
   PHX_SDMA_UNHALT=1
   PHX_GFXOFF=1
   ```
   Leave `CPPC_EPP=128`.
3. Ensure no stale marker exists (remove `/var/db/phxgfxoff.pending` only after
   confirming the previous boot log had no unhandled fault) and no kill switch
   files exist.
4. Run a dry run first:
   ```sh
   sudo PHX_TUNE_DRY_RUN=1 "/Library/Application Support/Nullarc/phx-power-tune.sh" --dry-run
   ```
5. Kickstart the daemon and check `/var/log/phx-power-tune.log`:
   ```sh
   sudo launchctl kickstart -k system/local.nullarc.phx-power-tune
   sudo tail -n 80 /var/log/phx-power-tune.log
   ```
   Expect `SDMA0 unhalt OK`, `GFXOFF/SDMA stable for 60s`, and cleared marker.

### Soak harness

Offline dry run (zero sysctl/GPU/MMIO/mesboot calls):

```sh
tools/power/phx_gfxoff_soak.sh --dry-run
tools/power/phx_gfxoff_soak.sh --dry-run --duration 1800 --idle-ms 500 --sample-sec 5 --with-mix
```

Live 30-minute plain soak:

```sh
sudo tools/power/phx_gfxoff_soak.sh --live \
  --duration 1800 --idle-ms 500 --sample-sec 5 \
  --out-dir /private/var/tmp/gfxoff-soak-$(date -u +%Y%m%d-%H%M%SZ)
```

Live mixed workload soak (quiet idle alternating with Wave32 Metal compute and
VCN probe bursts; build the probes first with `make -j2 phx-mtl-audit` and
`tools/vcn/vcn_media_e2e.sh --dry-run`):

```sh
sudo tools/power/phx_gfxoff_soak.sh --live \
  --duration 1800 --idle-ms 500 --sample-sec 5 --with-mix \
  --out-dir /private/var/tmp/gfxoff-soak-mix-$(date -u +%Y%m%d-%H%M%SZ)
```

The harness pre-flights the Phx fault counters = 0 (5 core + optional VCN/HW-cursor
7-fault guard), WindowServer PID, PhxBringup build 36, SDMA0 unhalted state,
`debug.phx_gfxoff_errors = 0`, safe `CPPC_EPP` (`160` ThinkBook golden baseline,
`128` generic baseline, or safe value `>= 96` from `local.nullarc.phx-power-tune.conf`;
never `64`), and `StapmCurrentLimit` / throttler sanity. It samples every
`--sample-sec` into `soak.csv` and writes
`summary.json` with averages/min/max/last values for `socket_mw`, `apu_mw`,
`gfxclk`, `busy`, `gfx_temp`, `vbl_late_us`, GFXOFF entries/wakes/errors/
active samples, and all five fault counters. It aborts immediately on any
fault counter increment, `gfxoff_errors > 0`, WindowServer PID change, or
SIGINT/SIGTERM: it sets `debug.phx_gfxoff=0`, logs the telemetry, writes the
JSON summary with `"pass": false` and the abort reason, and exits non-zero.

### 30-minute soak pass/fail criteria

- **PASS**: exit code `0`; `summary.json` has `"pass": true`; samples span the
  requested window (`duration_s / sample_sec`, allowing for burst runtime);
  `gfxoff_entries` delta `> 0` (with `--with-mix`, entries resume after bursts
  and `wakes_delta > 0`); `gfxoff_errors` max `0`; every fault counter max and
  last value `0`; `windowserver_pid_stable` true with no abort reason; power
  and temperature telemetry collected with no anomaly (no sustained
  `gfx_temp` rise, and separately verify `debug.phx_pm_throttler = 0`).
- **FAIL**: non-zero exit/abort, any fault increment, `gfxoff_errors > 0`,
  WindowServer PID change, zero GFXOFF entries during a quiet 30-minute window,
  failure to wake/re-enter under `--with-mix`, or thermal/clock anomaly.
  Keep the CSV/JSON and `/var/log/phx-power-tune.log`; touch the kill switches
  and revert SIP/GFXOFF below.

### Rollback

One-command runtime/daemon rollback:

```sh
sudo sh -c 'touch /Users/Shared/gpu/phxgfxoff-off /Users/Shared/gpu/phxsdma-off /Users/Shared/gpu/phxpm-off; sysctl -w debug.phx_gfxoff=0; sed -i "" -e "s/^PHX_SDMA_UNHALT=.*/PHX_SDMA_UNHALT=0/" -e "s/^PHX_GFXOFF=.*/PHX_GFXOFF=0/" "/Library/Preferences/local.nullarc.phx-power-tune.conf"'
```

This disables the opt-in immediately, disables `debug.phx_gfxoff`, and makes
every future boot skip the feature. Remove kill switches only after
inspection. If a stale `/var/db/phxgfxoff.pending` was left by an aborted boot,
inspect it and the log before deleting it.

For SIP rollback, run the generated script from the trial backup directory and
reboot:

```sh
sudo bash /private/var/db/nullarc-sip-trial/rollback-sip-087f.sh
```

If the machine cannot reach macOS, boot the USB EFI backup and restore the
pre-trial `EFI/OC/config.plist`.

## Offline verification (Stage 1)

```sh
taskpolicy -b nice -n 15 make -j2 test-installer test-security
taskpolicy -b nice -n 15 python3 -B tests/test_sip_and_gfxoff_soak.py -v
env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test
```
