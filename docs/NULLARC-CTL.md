# `nullarc-ctl` — Unified NullArc Operations CLI

`tools/nullarc-ctl` (`tools/nullarc_ctl/nullarc_ctl.py`) is a pure Python 3
stdlib-only operations CLI for managing, diagnosing, upgrading, and safely
rolling back the NullArc macOS RDNA 3 (`gfx1103` / Radeon 780M) driver stack.

**Single entrypoint:** `tools/nullarc-ctl` is the official CLI. `tools/nullarc-ctl.sh`
is a backwards-compatible shim: it forwards `setup`, `preflight`, `oc-patch`,
`doctor`, `menu`, `tui`, and the other unified commands to `tools/nullarc-ctl`,
while keeping the legacy installer subcommands (`audit`, `install`, `upgrade`,
`rollback`, `uninstall`, `restore-phxgpu`, `ota-*`) working unchanged.
Self-contained `v0.14.0+` release archives bundle `./nullarc-ctl` and `./install.sh`
(a thin `setup` wrapper) at the archive root — no repo checkout required.
The auditable bootstrap **`scripts/install.sh`** downloads a GitHub Release,
verifies `SHA256SUMS.txt`, extracts it, and launches only read-only
`preflight` / `setup --dry-run` (or `--menu`).

## Design Principles & Safety Invariants

- **Zero external dependencies:** Python 3 standard library only (`ctypes`,
  `plistlib`, `hashlib`, `tarfile`, `struct`, `subprocess`, `json`).
- **Strict `--dry-run` default:** Every mutating subcommand defaults to
  `--dry-run` (zero disk mutations) and requires explicit `--apply` to write.
- **No live in-place bundle overwrite / codesign:** Live replacement of
  `NVMTLDriver.bundle` and `nvmtl/*.dylib` uses macOS `renamex_np(RENAME_SWAP)`
  via `ctypes` on a sibling staged copy on the same volume, preventing
  `WindowServer` `SIGBUS`.
- **Inode-preserving `nvrm610.conf` writes:** `write_nvrm610_inplace()` writes
  strictly via `O_WRONLY | O_TRUNC` (never rename/unlink) and asserts inode
  equality before and after.
- **`app-profiles.conf` linter:** Enforces directive syntax, non-group/world
  writable permissions, and the `<= 7`-word comment safety rule.
- **AuxKC 5-kext preservation guard:** Refuses to rebuild
  `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` unless all 5
  required kexts are present and explicitly passed to `kmutil create`:
  `AppleMobileDevice`, `HighPointIOP`, `HighPointRR`, `PhxAccel`, and
  `NMTrustList`.
- **`kKextBuild = 36` invariant:** `reseal` preserves `expect_build: 36` and
  `0600` (`root:wheel`) mode across `startup-config.{m2,trial}.json`.
- **Wave32 compute interlock:** `doctor` verifies `NVMTL_COMPUTE_WAVE_SIZE=32`
  and rejects wildcard `NVMTL_ALLOW_NN` values (`1`, `all`, `*`).
- **Explicit-only OpenCore edits:** `nullarc-ctl` never touches live system
  NVRAM, SIP, or an unmounted EFI. `oc-patch` edits only the `config.plist`
  under an explicitly supplied `--efi` mount, behind `--dry-run` diff preview,
  timestamped backups, `plutil -lint`/`ocvalidate` validation, and atomic
  replacement; `setup --efi` additionally reseals `boot_args_sha256`.

---

## Architecture

```
tools/
├── nullarc-ctl                       # Executable wrapper entrypoint
├── nullarc-ctl.sh                    # Compatibility shim -> nullarc-ctl (legacy installer for audit/install/...)
├── install.sh                       # (bundled in release archives) thin setup wrapper, --dry-run default
└── nullarc_ctl/
    ├── __init__.py                   # Package version
    ├── common.py                     # Constants, CommandRunner, Mach-O UUID/CDHash parser,
    │                                 # renamex_np(RENAME_SWAP), nvrm610.conf in-place helper,
    │                                 # app-profiles.conf linter, MANIFEST.txt verifier
    ├── inspect_ops.py                # Read-only: doctor, ota-check, diag + PII scrubber
    ├── onboarding_ops.py             # Onboarding: preflight, setup, oc-patch
    ├── transaction.py                # Durable fail-closed backups/manifest, atomic swap-in,
    │                                 # ownership-safe cleanup, reverse rollback, recovery, lock
    ├── mutate_ops.py                 # Mutating (--dry-run default): reseal, trust-sync
    │                                 # (kmutil -A argv validation + staged candidate AuxKC),
    │                                 # swap, rollback (swap + setup manifests)
    ├── lifecycle_ops.py              # OCLP-style: install, unpatch, repatch,
    │                                 # daemon-consolidate + local.nullarc.conf schema
    ├── tui_ops.py                    # Zero-dependency interactive menu (`menu` / `tui`)
    └── nullarc_ctl.py                # CLI parser & dispatcher
```

---

## Subcommand Reference

All subcommands accept `--json` for machine-readable output and `--root <dir>`
for offline fake-root testing.

### Read-Only Commands

| Command | Purpose | Exit Code |
|---|---|---|
| `tools/nullarc-ctl preflight [--release-dir <dir>] [--efi <mount>] [--json]` | Onboarding compatibility checklist: macOS version/architecture (`x86_64`), GPU PCI ID (`1002:15bf`, `1002:1900`, `1002:150e`, `1002:1586`), SIP `0x803`, AMFI / legacy `boot-args` hazards (`amfi=0x80`, `amfi_get_out_of_my_way`, `AMFIPass`, stale `phxdebug=1`), disk space, `CoreTypes/PhxGPU` + AuxKC state, `boot_args_sha256` seal drift, OpenCore `config.plist` readiness, and `MANIFEST.txt` integrity. Prints `[PASS]` / `[WARN]` / `[FAIL]` with exact copy-paste remediation commands. | `0` no `FAIL`, `1` any `FAIL` |
| `tools/nullarc-ctl doctor [--json]` | Full stack health check (`PhxBringup`, loaded kexts, `NMTrustList` CDHash match, AuxKC 5-kext guard, `codesign --verify --deep --strict`, `nvrm610.conf` inode & wave32 interlock, `app-profiles.conf` linter, LaunchDaemons & kill-switches, `boot-args` seal, 7 fault sysctls, `WindowServer` PID, VCN firmware). | `0` healthy, `1` any `FAIL` |
| `tools/nullarc-ctl ota-check [--json]` | Pre- or post-OTA readiness and drift audit (`sw_vers`/XNU version, `CoreTypes/PhxGPU` symlinks, `nvrm610.conf` inode, AuxKC 5 kexts, `NMTrustList` drift, `boot-args` seal, `-btleadv` note) with exact recovery commands. | `0` OTA-ready, `1` drift detected |
| `tools/nullarc-ctl diag [--out <path>] [--format markdown\|json]` | Exports a privacy-scrubbed diagnostic bundle for bug reports (UUIDs, CDHashes, SHA-256s, sysctl counters, `PhxBringup`/`NMXAccel` telemetry, LaunchDaemon log counts). Automatically scrubs usernames, hostnames, serial numbers, MAC addresses, private IPs, and email addresses. | `0` |

### Guided Onboarding (`--dry-run` default)

```sh
# 1. Read-only compatibility / SIP / AMFI / EFI check
tools/nullarc-ctl preflight --release-dir /path/to/release --efi /Volumes/EFI

# 2. End-to-end guided setup: preflight -> MANIFEST + codesign -> PhxGPU/NMTrustList/AuxKC
#    -> optional daemon-consolidate -> optional oc-patch -> boot_args_sha256 reseal
sudo ./nullarc-ctl setup --release-dir . --dry-run
sudo ./nullarc-ctl setup --release-dir . --apply
sudo ./nullarc-ctl setup --release-dir . --efi /Volumes/EFI --dry-run
sudo ./nullarc-ctl setup --release-dir . --efi /Volumes/EFI --apply
sudo ./nullarc-ctl setup --release-tarball /path/to/nullarc-v0.13.0-macos26-x86_64.tar.gz --dry-run

# 3. Safe OpenCore config.plist + EFI kext patch (backup + plutil -lint/ocvalidate + atomic replace)
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

- **`setup`** is the single documented install/upgrade entry shared by the CLI
  and the TUI menu (`Guided Install / Upgrade (setup)` calls the same
  `onboarding_ops.run_setup`). It auto-discovers a sibling extracted release
  (`MANIFEST.txt` + `PhxGPU/` next to a bundled `./nullarc-ctl`), verifies
  `MANIFEST.txt` SHA-256 and `codesign --verify --deep --strict`, then runs a
  transactional install: read-only preflight of every phase (including optional
  `--efi` and `--consolidate-daemons`), complete `kmutil` argv validation
  against documented syntax (uses `-A` / `--auxiliary-path`, never
  `--aux-path`) plus capability probe before any mutation, staged/linted/signed
  verified `NMTrustList.kext` before the first-install required-bundle guard,
  candidate AuxKC build+inspect in staging with final bundle paths, atomic
  driver/nvmtl swaps, atomic AuxKC publication, deterministic daemon
  consolidation, optional EFI patch and `boot_args_sha256` reseal. A durable
  backup directory (`manifest.json`, `manifest.tsv`, verified `files/`,
  displaced original inodes, `staging/`; unique per transaction except an
  explicit existing empty `--backup-dir` reused as-is) is written, fsynced
  and verified before the first live change and records replaced
  artifacts, absent originals, symlinks, metadata/inodes, configs, trust list,
  caches and optional daemon/EFI files. Backup files and manifest JSON/TSV
  fsync failures (including `EIO`/`ENOSPC`) fail closed before live changes;
  regular-file fsync never ignores errors, and only documented
  platform/filesystem unsupported directory-fsync results (`EINVAL`,
  `ENOTSUP`, `EOPNOTSUPP`) are tolerated for directory descriptors (other
  directory sync errors fail closed). An explicitly supplied existing empty
  `--backup-dir` keeps its mode and is reused; non-empty backup paths get a
  unique sibling and cleanup touches only transaction-created paths
  (preexisting parents and prior evidence are never deleted). Failures before the first live change abort and clean only
  transaction-created paths; later failures run automatic reverse rollback
  when possible and print a real recovery command, preserving evidence if
  rollback/finalization cannot complete. Flags: `--release-dir`,
  `--release-tarball`, `--efi`, `--backup-dir`, `--consolidate-daemons`,
  `--no-auxkc`, `--force-preflight`, `--keep-phxdebug`, `--ocvalidate-bin`.
- **Setup transaction recovery:** a successful or rolled-back backup stays
  usable with `sudo ./nullarc-ctl rollback --backup-dir <real-backup-path> --apply`
  (the exact command is printed by `setup`; `--root <fake-root>` is included
  automatically for offline testing). Rollback restores and verifies
  snapshotted changed entries when verified backups are intact and is
  idempotent; if the backup is missing/corrupt or finalization sync fails it
  reports failure and preserves evidence. If a previous `setup --apply` was
  interrupted, the next `--apply` verifies and rolls the interrupted
  transaction back before starting (stale committed/rolled-back markers are
  cleared safely; cleanup failures preserve evidence and fail closed);
  `--dry-run` is read-only and fails closed. A rollback failure preserves the
  backup, `rollback-failed.json`, manifest and active marker as evidence and
  prints the real recovery command. **Recovery limit:** older failed installs
  without a durable backup/manifest (e.g. the historic `--aux-path` partial
  failure or deleted old driver) cannot be rolled back automatically; do not
  blindly retry or reboot expecting repair — inspect with `preflight`/`doctor`,
  restore from a known-good release/Time Machine/bootable EFI backup, or
  reinstall cleanly after `setup --dry-run`.
- **`oc-patch`** fails closed if `Lilu.kext` is absent; positions `NMTrust.kext`
  immediately after `Lilu.kext`; enables `PhxBringup.kext` (`MinKernel 25.0.0`),
  `SMCPhxSensor.kext`, and staged `PhxCPPC.kext`; disables `AMFIPass.kext`
  (never deletes unrelated user kexts); strips `amfi=0x80`,
  `amfi_get_out_of_my_way=0x1`, `-amfipassbeta`, and legacy `phxdebug=1` from
  `boot-args` while preserving user args (`alcid=...`, `-btleadv`, …); ensures
  `phx780m=1 phx_uma_vram=2`; sets `csr-active-config` to `03080000` (`0x803`) and
  arms `NVRAM -> Delete` for both keys; sets `Misc -> Security -> SecureBootModel
  = Disabled`; copies staged `EFI/OC/Kexts/*.kext` with timestamped backups;
  validates with `plutil -lint` and `ocvalidate` (when available/`--ocvalidate-bin`)
  before atomically replacing `config.plist`, and prints the exact rollback command.
  Dry-run prints a unified diff plus structured change summary.

### Interactive Menu (`menu` / `tui`) & Bootstrap (`scripts/install.sh`)

```sh
# Zero-dependency numbered terminal menu (plain text when NO_COLOR is set or stdout is not a TTY)
./nullarc-ctl menu
./nullarc-ctl tui --release-dir . --efi /Volumes/EFI

# Scripted/offline testing hook
./nullarc-ctl menu --non-interactive-script /path/to/answers.txt

# Auditable release bootstrap: download -> shasum -a 256 -c SHA256SUMS.txt -> extract -> dry-run
curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
less nullarc-install.sh
bash nullarc-install.sh            # read-only preflight + setup --dry-run (never sudo --apply)
bash nullarc-install.sh --menu     # launch the interactive menu after verification
bash nullarc-install.sh --skip-run # download, verify, extract only
```

Menu entries are thin orchestration over the same functions: `preflight`,
`doctor`, `setup`, `oc-patch`, `unpatch --park`, `repatch`, `diag`, and Quit.
The **Guided Install / Upgrade (setup)** menu entry calls the exact same
transactional `setup` implementation as the CLI (single documented entry).
Every mutating entry always runs its `--dry-run` preview first and requires the
exact word `APPLY` before executing `--apply`.

### Atomic Driver & Trust Operations (`--dry-run` default)

```sh
# 1. Recompute and atomically reseal boot_args_sha256 in startup-config.{m2,trial}.json
sudo tools/nullarc-ctl reseal --dry-run
sudo tools/nullarc-ctl reseal --boot-args '<new boot-args>' --apply

# 2. Compute exact unique CDHashes (zero stale entries), verify codesign --deep --strict,
#    stage/lint/sign/verify NMTrustList.kext, build+inspect a candidate AuxKC in staging
#    with validated `kmutil create ... -A <staging>` argv (never `--aux-path`), then
#    atomically publish preserving all 5 required kexts
sudo tools/nullarc-ctl trust-sync --dry-run
sudo tools/nullarc-ctl trust-sync --apply

# 3. Atomically swap staged NVMTLDriver.bundle and/or dylibs via renamex_np(RENAME_SWAP)
sudo tools/nullarc-ctl swap \
    --bundle /path/to/staged/NVMTLDriver.bundle \
    --dylib /path/to/staged/libphxvcnvt.dylib \
    --backup-dir /private/var/db/nullarc-ctl/swap-20261218 \
    --dry-run
sudo tools/nullarc-ctl swap \
    --bundle /path/to/staged/NVMTLDriver.bundle \
    --dylib /path/to/staged/libphxvcnvt.dylib \
    --backup-dir /private/var/db/nullarc-ctl/swap-20261218 \
    --apply

# 4. Atomically roll back to the displaced pre-swap inodes
sudo tools/nullarc-ctl rollback \
    --backup-dir /private/var/db/nullarc-ctl/swap-20261218 \
    --apply
```

Every `swap` (and swap-manifest `rollback`) enforces:
- **Pre-flight:** live `WindowServer` PID present, 0 core GPU/PM/ZC faults,
  `codesign --verify --deep --strict`, and `NMTrustList.kext` CDHash check.
- **Post-flight:** `WindowServer` PID unchanged, 0 core faults, and
  `nvrm610.conf` inode unchanged.

A setup transaction backup (`manifest.json` with schema
`nullarc-ctl-setup/1`) is restored by the same `rollback --backup-dir ... --apply`
command without live WindowServer checks; when verified backups are intact it
restores and verifies the snapshotted changed entries in reverse order, is
idempotent on re-run, and fails closed with evidence preserved if backups or
finalization sync fail.

### OCLP-Style Lifecycle Commands (`--dry-run` default)

```sh
# Verified release tarball install (validates MANIFEST SHA-256 + codesign --deep --strict first)
sudo tools/nullarc-ctl install --release-tarball /path/to/nullarc-release.tar.gz --dry-run
sudo tools/nullarc-ctl install --release-tarball /path/to/nullarc-release.tar.gz --apply

# Pre-OTA snapshot & clean preparation
sudo tools/nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --dry-run
sudo tools/nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --apply

# Post-OTA one-shot restore, trust-sync, AuxKC 5-kext rebuild, reseal, and verify
sudo tools/nullarc-ctl repatch --release-dir /path/to/release --dry-run
sudo tools/nullarc-ctl repatch --release-dir /path/to/release --apply
```

---

## Unified LaunchDaemon Consolidation (`daemon-consolidate`)

`tools/nullarc-ctl daemon-consolidate` replaces the 4 scattered boot daemons:

1. `local.phxv2startup`
2. `local.nullarc.phx-zerocopy`
3. `local.nullarc.phx-power-tune`
4. `local.nullarc.phx-vcn`

with a single orchestrator daemon:

- **Plist:** `/Library/LaunchDaemons/local.nullarc.boot.plist`
- **Orchestrator script:** `/Library/Application Support/Nullarc/nullarc-boot-orchestrator.sh`
- **Declarative config:** `/Library/Preferences/local.nullarc.conf` (strictly parsed key=value, never sourced; enforces `CPPC_EPP >= 96` so `debug.phx_pm_throttler` never trips)

All existing safety invariants remain intact:
- Strict v2 startup gate (`--boot-state 0` AND `--pm-ready 0`) before GPU PM, zero-copy, or VCN.
- Pre-flight 0-fault check across `debug.phx_*` fault counters.
- Crash-loop `.pending` markers (`/var/db/phxboot.pending`, `phxzc.pending`, `phxvcn.pending`).
- Independent `/Users/Shared/gpu/phx*-off` kill-switches (`phx-off`, `phxboot-off`, `phxzc-off`, `phxpm-off`, `phxvcn-off`).
- Complete backup of all 4 legacy plists (`consolidate-manifest.json`) for rollback.

```sh
sudo tools/nullarc-ctl daemon-consolidate --dry-run
sudo tools/nullarc-ctl daemon-consolidate --apply
```

---

## macOS OTA Upgrade & Rollback Runbook

### Before Upgrading macOS

1. Verify current stack health and OTA readiness:
   ```sh
   tools/nullarc-ctl doctor
   tools/nullarc-ctl ota-check
   ```
2. Snapshot the active NullArc userland, kexts, and LaunchDaemons (preview first):
   ```sh
   sudo tools/nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --dry-run
   sudo tools/nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --apply
   ```
3. If your OpenCore `boot-args` are edited for the macOS installer (for example,
   temporarily adjusting `-btleadv`), keep `startup-config.{m2,trial}.json`
   synchronized with the exact SHA-256 digest:
   ```sh
   sudo tools/nullarc-ctl reseal --boot-args '<exact new boot-args>' --apply
   ```
4. Run macOS Software Update and reboot into the updated macOS release.

### After Upgrading macOS

1. Inspect post-OTA drift (macOS updates commonly wipe `CoreTypes/PhxGPU` and
   rebuild `AuxKC`):
   ```sh
   tools/nullarc-ctl ota-check
   ```
2. Restore the driver tree, symlinks, `NMTrustList.kext`, 5-kext `AuxKC`, and
   sealed startup configs in one command (dry-run first):
   ```sh
   sudo tools/nullarc-ctl repatch --release-dir /path/to/nullarc-release --dry-run
   sudo tools/nullarc-ctl repatch --release-dir /path/to/nullarc-release --apply
   ```
   *(Or pass `--release-tarball` to `tools/nullarc-ctl install` if deploying from
   a release archive with a `MANIFEST` file.)*
3. Remove any temporary pre-OTA kill-switches parked in `/Users/Shared/gpu/`
   once `repatch` succeeds, reboot, and confirm full health:
   ```sh
   tools/nullarc-ctl doctor
   ```

### Emergency Rollback

- **After a failed or unwanted setup transaction:**
  ```sh
  sudo tools/nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/setup-backups/setup-<stamp>-<pid> --apply
  ```
  Use the exact real backup path printed by `setup` (its `manifest.json` records
  the snapshotted replacement/absent-original entries, symlinks, configs, trust
  list, AuxKC and optional daemon/EFI files). Rollback restores and verifies
  those entries when verified backups are intact; a failed or incomplete
  rollback reports failure and preserves evidence in place.
- **Older failed installs without backups cannot be auto-recovered:** do not
  retry blindly or treat reboot as recovery; inspect state and restore from a
  known-good release/backup or reinstall cleanly after `setup --dry-run`.
- **After a bad driver swap:**
  ```sh
  sudo tools/nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/swap-<stamp> --apply
  ```
- **Disable acceleration / specific subsystem on next boot (no kext edits needed):**
  - Full GPU bring-up kill switch: `touch /Users/Shared/gpu/phx-off`
  - Zero-copy only: `touch /Users/Shared/gpu/phxzc-off`
  - Power tuning only: `touch /Users/Shared/gpu/phxpm-off`
  - VCN VideoToolbox only: `touch /Users/Shared/gpu/phxvcn-off`
- **Restore legacy 4 LaunchDaemons after `daemon-consolidate`:**
  Copy the 4 backed-up plists from `<backup-dir>/plists/` back to
  `/Library/LaunchDaemons/`, run `launchctl disable system/local.nullarc.boot`,
  and re-enable the 4 legacy labels via `launchctl enable system/<label>`.

---

## Offline Testing

Run the complete isolated unit suite (zero live system mutations, tests real
temp `renamex_np(RENAME_SWAP)` and `bash -n`):

```sh
nice -n 15 make -j2 test-nullarc-ctl
```
