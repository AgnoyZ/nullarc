# Installing NullArc (`v0.13.0+`) — 5-Minute Quick Start

**English** · [简体中文](INSTALL_ZH.md) · [Русский (upstream Build 34 reference)](INSTALL_RU.md)

This is the current install guide for **NullArc `v0.13.0+`**:

- **Strict macOS AMFI** via `NMTrust.kext` + AuxKC `NMTrustList.kext` (no `AMFIPass.kext`, no `amfi=0x80`).
- **Minimal runtime SIP `0x803`** (`csr-active-config = 03080000`).
- **Zero `phxdebug=1` in-kernel M2 bring-up** (`PhxBringup.kext` v2, `kKextBuild=36`).
- **One CLI entrypoint:** `nullarc-ctl` (`preflight` · `setup` · `oc-patch` · `doctor` · `menu`).

Every mutating command defaults strictly to **`--dry-run`** (zero disk writes). You review the plan first, then pass **`--apply`** explicitly.

---

## 0. Safety Checklist (30 seconds)

Before touching boot kexts or AuxKC, make sure you have a recovery path:

- [ ] **Bootable USB backup of your working EFI folder** (and a timestamped backup of `/Library/Extensions` + `/Library/KernelCollections/AuxiliaryKernelExtensions.kc`).
- [ ] **Supported GPU** (RDNA 3 / `gfx1103`, one of these PCI IDs):

  | GPU | PCI ID | Notes |
  |---|---|---|
  | Radeon 780M (Hawk Point / Phoenix) | `1002:1900`, `1002:15bf` | Tier 1 verified / architecture-matched |
  | Radeon 890M / Strix Point | `1002:150e` | Tier 1 matched |
  | Radeon 860M / Krackan Point | `1002:1586` | Tier 1 matched |

  See the full **[Hardware Compatibility List](HCL.md)** for firmware and bring-up boundaries.
- [ ] **macOS Tahoe 26.x** (`x86_64`), booting via OpenCore with a working base config (`Lilu.kext`, `VirtualSMC.kext`).
- [ ] **OpenCore EFI mounted** (usually `/Volumes/EFI`) when you want automated `oc-patch`.

> [!IMPORTANT]
> NullArc never auto-applies changes. Run every command below with `--dry-run` first and read the plan.

---

## 1. Download & Verify Release

Grab the latest release archive and `SHA256SUMS.txt` from **[Releases](https://github.com/AgnoyZ/nullarc/releases/latest)**, verify integrity, and extract it:

```sh
mkdir -p ~/nullarc && cd ~/nullarc
curl -fLO https://github.com/AgnoyZ/nullarc/releases/latest/download/nullarc-v0.13.0-macos26-x86_64.tar.gz
curl -fLO https://github.com/AgnoyZ/nullarc/releases/latest/download/SHA256SUMS.txt
shasum -a 256 -c SHA256SUMS.txt
tar -xzf nullarc-v0.13.0-macos26-x86_64.tar.gz
cd nullarc-v0.13.0-macos26-x86_64
```

Prefer to inspect before running? Use the auditable bootstrap **[`scripts/install.sh`](../scripts/install.sh)** — it downloads the latest release, verifies `SHA256SUMS.txt` strictly with `shasum -a 256 -c`, extracts it, and launches only the read-only `preflight` / `setup --dry-run` (never `sudo --apply`):

```sh
curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
less nullarc-install.sh          # inspect before running
bash nullarc-install.sh          # download + verify + extract + dry-run setup
bash nullarc-install.sh --menu   # ...or launch the interactive menu
```

---

## 2. Run Guided Setup (Dry-Run First, Then Apply)

### Self-contained release bundle (`v0.14.0+` archives)

Release archives built by the current packager bundle `./nullarc-ctl`, `./install.sh`, `tools/nullarc_ctl/`, and `tools/security/gen-cdhash-manifest.py` at the archive root, so you do **not** need to clone the repository:

```sh
sudo ./nullarc-ctl setup --dry-run
sudo ./nullarc-ctl setup --apply
```

- `./install.sh` is a thin wrapper for `./nullarc-ctl setup "$@"` (it also defaults to `--dry-run`).
- **One documented setup entry:** `nullarc-ctl setup` is the single install/upgrade entry point; the CLI and the interactive TUI menu item **Guided Install / Upgrade (setup)** call the same transactional `run_setup` implementation (no separate install script or hidden code path).
- Prefer a menu? Run `./nullarc-ctl menu` (or `./nullarc-ctl tui`). Every mutating menu action shows the `--dry-run` plan first and requires you to type the exact word `APPLY`.
- **Transactional by design:** `setup --apply` preflights every phase (including optional `--efi` and `--consolidate-daemons`), validates the complete `kmutil` argv against documented syntax (using `-A`/`--auxiliary-path`, never `--aux-path`) and probes tool capability before any mutation. On first install it stages, lints, signs and verifies `NMTrustList.kext` in staging before the required-bundle/signature guard is finalised; it builds and inspects a candidate `AuxiliaryKernelExtensions.kc` in staging using final bundle paths before atomically publishing it. Existing same-type file/directory replacements (driver bundle, nvmtl dylibs, trust list, AuxKC, configs, EFI kexts) use atomic `renamex_np(RENAME_SWAP)` swaps where supported; newly created/type-changed paths use staged sibling renames, symlinks use atomic replacement, the live driver is never overwritten or signed in place, and `nvrm610.conf` keeps its inode via in-place writes.
- **Durable backups and automatic rollback:** before the first live change, `setup` creates a verified backup directory (default under `/private/var/db/nullarc-ctl/setup-backups/`, unique per transaction; with `--backup-dir DIR`, an explicitly supplied existing empty directory is reused with its existing mode preserved, while a non-empty path gets a unique sibling and is never overwritten) containing `manifest.json`, `manifest.tsv`, verified `files/` copies, displaced original inodes, and staging artifacts. The manifest records the snapshotted replacement/absent-original entries, symlinks, modes/uid/gid/inodes metadata, startup configs, trust list, AuxKC, caches, and optional daemon/EFI files. Backup files and the manifest JSON/TSV are fsynced fail-closed: any open/fsync failure (including `EIO`/`ENOSPC`) aborts before live changes. Regular-file fsync never ignores errors; only documented platform/filesystem unsupported directory-fsync results (`EINVAL`, `ENOTSUP`, `EOPNOTSUPP`) are tolerated for directory descriptors, and that narrow exception is recorded here (other directory sync errors fail closed). Failures before the first live change abort and clean only transaction-created paths (preexisting parents, explicit empty backup directories, and prior evidence are preserved); failures after a live change trigger an automatic reverse rollback when possible, restore/verify the snapshotted entries, and print a real recovery command with the actual backup path. If rollback or marker cleanup cannot complete, the backup, manifest, evidence and active marker are preserved for recovery; never delete that evidence before recovery.
- **Interrupted setups:** if a previous `setup --apply` was interrupted, the next `setup --apply` verifies the recorded backup and rolls the interrupted transaction back before starting (a leftover committed/rolled-back marker is cleared safely; marker cleanup failures preserve evidence and fail closed); `setup --dry-run` is strictly read-only and fails closed with the recovery command. A concurrent setup is refused.
- **Recovery limits (older failed installs without backups):** already-failed installs created by older installer versions (for example the `--aux-path` failure that changed the driver/trust list before AuxKC rebuild, or the old driver deletion with no backup) have no durable manifest or preserved originals. They **cannot** be rolled back automatically. Do not blindly retry `setup` or assume a reboot repairs a half-applied state. Inspect the live state with `nullarc-ctl preflight` and `doctor`, restore from a known-good release/Time Machine/bootable EFI backup, or complete a clean install from a verified release after `setup --dry-run`. A reboot is not a recovery action; reboot only after a verified successful `setup --apply`.
- To patch OpenCore in the same pass, add `--efi /Volumes/EFI`:
  ```sh
  sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
  sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
  ```
  `setup` automatically reseals `boot_args_sha256` in `startup-config.{m2,trial}.json` to match the patched EFI `boot-args` so you never hit `hidpi-contract-digest-mismatch`.

### Current `v0.13.0` tarball (from a repo checkout)

The published `v0.13.0` tarball predates the bundled CLI. Until the next release archive ships with `./nullarc-ctl`, run the exact same CLI from a repository checkout:

```sh
git clone https://github.com/AgnoyZ/nullarc.git
cd nullarc
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --apply
# optional interactive menu:
tools/nullarc-ctl menu --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64
```

`setup` runs, in order:

1. read-only `preflight` for all phases (compatibility, SIP, AMFI, disk space, EFI readiness, optional daemon/EFI prerequisites, required kext bundles, signatures, trust-list/AuxKC plan and `kmutil` capability/argv validation);
2. release integrity (`MANIFEST.txt` SHA-256 + `codesign --verify --deep --strict`);
3. durable backup snapshot + fsynced verified manifest written before the first live change (backup directory unique unless an explicit empty `--backup-dir` is reused; I/O sync failures fail closed; narrow unsupported dir-sync exception as documented above);
4. system-side install (`PhxGPU` atomic swap, staged/verified `NMTrustList.kext` before the first-install bundle guard, candidate AuxKC built and inspected in staging with final bundle paths, atomic publication, 5-kext guard preserving third-party kexts);
5. optional `--consolidate-daemons`;
6. optional `--efi` OpenCore patch + `boot_args_sha256` reseal;
7. verification; failures before the first live change abort and clean transaction-created paths, while later failures trigger automatic reverse rollback when possible (or preserve evidence and print a real recovery command if rollback cannot complete).

---

## 3. Patch OpenCore EFI (Automated or Manual Cheat Sheet)

### Automated (`oc-patch`)

Mount your EFI partition (for example `sudo diskutil mount disk0s1`), then preview and apply:

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

`oc-patch`:

- copies the staged `EFI/OC/Kexts/*.kext` (`PhxBringup.kext`, `NMTrust.kext`, `SMCPhxSensor.kext`, and optional `PhxCPPC.kext`) with timestamped backups of replaced kexts;
- fails closed if `Lilu.kext` is absent; places `NMTrust.kext` **immediately after `Lilu.kext`**;
- enables `PhxBringup.kext` (`MinKernel 25.0.0`) and the staged sensor/CPPC kexts; disables `AMFIPass.kext` (never deletes unrelated user kexts);
- strips `amfi=0x80`, `amfi_get_out_of_my_way=0x1`, `-amfipassbeta`, and legacy `phxdebug=1` from `boot-args` while preserving your other arguments (for example `alcid=11`, `-btleadv`), and ensures `phx780m=1 phx_uma_vram=2`;
- sets `csr-active-config` to `03080000` (`0x803`) and lists both `boot-args` and `csr-active-config` in `NVRAM → Delete`;
- sets `Misc → Security → SecureBootModel = Disabled`;
- backs up `config.plist`, validates with `plutil -lint` (and `ocvalidate` when available), then atomically replaces `config.plist` and prints the exact rollback command.

### Manual cheat sheet (edit `config.plist` by hand)

| Location | Required setting |
|---|---|
| `EFI/OC/Kexts/` | Copy `PhxBringup.kext`, `NMTrust.kext`, `SMCPhxSensor.kext` (optional `PhxCPPC.kext`). |
| `Kernel → Add` | Enable `Lilu.kext`; place **`NMTrust.kext` immediately after `Lilu.kext`**; enable `PhxBringup.kext` with `MinKernel` `25.0.0`; enable `SMCPhxSensor.kext`; **disable** `AMFIPass.kext`. |
| `NVRAM → Add → 7C436110-AB2A-4BBB-A880-FE41995C9F82 → boot-args` | `phx780m=1 phx_uma_vram=2` plus your platform args (`alcid=...`, `-btleadv`, …). **No** `amfi=0x80`, `amfi_get_out_of_my_way=0x1`, `-amfipassbeta`, or `phxdebug=1`. |
| `NVRAM → Add → 7C436110-AB2A-4BBB-A880-FE41995C9F82 → csr-active-config` | `03080000` (`0x803`, minimal runtime SIP). |
| `NVRAM → Delete → 7C436110-AB2A-4BBB-A880-FE41995C9F82` | List both `boot-args` and `csr-active-config`. |
| `Misc → Security → SecureBootModel` | `Disabled`. |

Validate with `ocvalidate` (must report 0 issues). Strict AMFI does **not** need `AMFIPass.kext` or `amfi=0x80`.

---

## 4. Reboot & Verify (`1 command`)

Reboot, then run the one-command health check:

```sh
sudo reboot
# after reboot, from the extracted release folder:
./nullarc-ctl doctor
```

A healthy stack looks like:

```text
nullarc-ctl doctor  (macOS 26.7.2 25G332 / Darwin 25.6.0)
------------------------------------------------------------------------------
[PASS]  phxbringup         build=36 boot-state=2 startup=31 vcn-fw=Yes
[PASS]  kexts              PhxBringup=2B1E2E5B PhxAccel=FCEA4C07 ...
[PASS]  nmtrust_list       9/9 exact unique CDHashes match live PhxGPU binaries
[PASS]  auxkc              5 kexts present (all 5 required kexts verified)
[PASS]  boot_args_seal     boot_args_sha256=... sealed across 2 config(s)
[PASS]  fault_sysctls      all 7 fault sysctls == 0
------------------------------------------------------------------------------
Summary: HEALTHY  (PASS=12 WARN=0 FAIL=0, WindowServer PID=...)
```

Other useful read-only checks:

```sh
./nullarc-ctl preflight --efi /Volumes/EFI
./nullarc-ctl ota-check
./nullarc-ctl diag --out /tmp/nullarc-diag.md
```

---

<details>
<summary><b>Advanced / Recovery</b></summary>

### Kill switches (no reboot, no kext edits)

Create a file under `/Users/Shared/gpu/` to disable a subsystem before the next runtime daemon action:

| Kill switch | Effect |
|---|---|
| `/Users/Shared/gpu/phx-off` | Emergency full GPU bring-up disable |
| `/Users/Shared/gpu/phxboot-off` | Skip `phx-v2` startup bring-up |
| `/Users/Shared/gpu/phxzc-off` | Disable DCN zero-copy scan-out |
| `/Users/Shared/gpu/phxzc-async-off` | Disable Layer-3 async zero-copy worker |
| `/Users/Shared/gpu/phxhwcursor-off` | Disable BAR0 VRAM hardware cursor |
| `/Users/Shared/gpu/phxpm-off` | Disable GPU power management / `PhxCPPC` tuning |
| `/Users/Shared/gpu/phxvcn-off` | Disable VCN 4.0.2 firmware staging and VideoToolbox path |
| `/Users/Shared/gpu/phxsdma-off` | Refuse opt-in SDMA0 unhalt |
| `/Users/Shared/gpu/phxgfxoff-off` | Refuse opt-in GFXOFF gate |

### Emergency rollback

- **Roll back a setup/setup-failure transaction (real backup path printed by the command):**
  ```sh
  # Use the exact backup directory printed by setup; it contains manifest.json
  sudo ./nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/setup-backups/setup-<stamp>-<pid> --apply
  ```
  When the verified backups are intact, this restores the snapshotted changed entries (replaced artifacts, originally-absent paths, symlinks, configs, trust list, AuxKC, caches and optional changes) in reverse order with verification; repeated runs verify already-restored entries as no-ops. If the backup is missing/corrupt or finalization sync fails, rollback reports failure and preserves evidence instead of claiming success. For offline fake-root testing add `--root <fake-root>` (the printed command includes it automatically).
- **Undo an OpenCore patch:** `oc-patch` prints the exact rollback command (restores the timestamped `config.plist` + replaced kexts from `<backup-dir>`).
- **Roll back an atomic driver swap:**
  ```sh
  sudo ./nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/swap-<stamp> --apply
  ```
- **Recovery limits for already failed older installs (no backups):** older failed installs without a durable manifest/originals (including the historic `--aux-path` partial failure and old driver deletion) cannot be reconstructed automatically. Do **not** blindly retry setup or reboot expecting repair. Inspect with `preflight`/`doctor`, restore your pre-change backups (bootable USB EFI, `/Library/Extensions`, `/Library/KernelCollections/AuxiliaryKernelExtensions.kc`, Time Machine), or reinstall cleanly from a verified release using `setup --dry-run` then `setup --apply`. Reboot only after a verified successful `--apply`.
- **If automatic rollback fails:** the backup directory, `manifest.json`, `rollback-failed.json`, and active marker are preserved as evidence; fix the underlying cause, then run the printed `rollback --backup-dir <real-backup-path> --apply` command. Do not delete evidence or start a new transaction before recovery.
- **Recovery rescue (macOS Recovery Terminal, zero dependencies):**
  ```sh
  tools/recovery-rescue.sh --help
  tools/recovery-rescue.sh --safe-mode
  tools/recovery-rescue.sh --restore-backup
  tools/recovery-rescue.sh --restore-efi
  ```
- **USB EFI fallback:** boot your backup USB EFI with `PhxBringup.kext` / `NMTrust.kext` disabled, then restore `/Library/Extensions` and `AuxiliaryKernelExtensions.kc` from your pre-change backups.

### macOS minor OTA updates

A macOS point update can wipe `CoreTypes/.../PhxGPU` and rebuild AuxKC. Use the OCLP-style park/restore flow:

```sh
# Before the update: snapshot + park kill switches (dry-run first, then --apply)
sudo ./nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --dry-run
sudo ./nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --apply

# Run Software Update and reboot into the updated macOS

# After the update: restore PhxGPU, NMTrustList, 5-kext AuxKC, and boot_args seal
sudo ./nullarc-ctl repatch --release-dir . --dry-run
sudo ./nullarc-ctl repatch --release-dir . --apply
./nullarc-ctl doctor
```

See **[Seamless Upgrade & OTA](SEAMLESS-UPGRADE-AND-OTA.md)** for the full runbook and `scripts/install.sh --menu` for the interactive menu.

### Optional features

- **10-bit SDR (`ARGB2101010`)** — live toggle, default off:
  ```sh
  sudo sysctl -w debug.phxfb_10bit=1
  ```
- **`DUPF` power profile** — allow-listed OEM DYTC mode on `PhxCPPC.kext` (`DYTC_BOOT_MODE=dupf`, opt-in).
- **Consolidate the 4 LaunchDaemons** into `local.nullarc.boot` + `/Library/Preferences/local.nullarc.conf` (dry-run first):
  ```sh
  sudo ./nullarc-ctl daemon-consolidate --dry-run
  sudo ./nullarc-ctl daemon-consolidate --apply
  ```

### What is NOT part of NullArc

- **Audio:** macOS Tahoe requires `AppleHDA.kext` restoration (for example via OCLP) alongside `AppleALC`; NullArc does not redistribute Apple binaries.
- **Wi-Fi / Bluetooth / Battery:** handled by standard Hackintosh kexts (for example `ForbiddenItlwm` + `BTLEAdvFixup` on Intel AX210, `VirtualSMC` / `SMCBatteryManager`). See [`hardware/REQUIRED_KEXTS.md`](../hardware/REQUIRED_KEXTS.md).
- **External displays / S0ix sleep:** deferred scope (see the roadmap in the README).

### Non-negotiable safety invariants

- **Atomic swap only:** never overwrite or run `codesign` on a live `NVMTLDriver.bundle` in place; use `nullarc-ctl swap` (`renamex_np(RENAME_SWAP)`).
- **Preserve `nvrm610.conf` inode:** always write in place (`O_WRONLY | O_TRUNC`).
- **Keep strict AMFI & AuxKC intact:** no `AMFIPass.kext`, no `amfi=0x80`; `trust-sync` preserves all 5 required AuxKC kexts and never puts `PhxBringup.kext` in AuxKC.
- **Keep `kKextBuild=36` & Wave32 interlock:** never disable `NVMTL_COMPUTE_WAVE_SIZE=32` / `RADV_PERFTEST=cswave32`.
- **Reseal after any `boot-args` change:** `nullarc-ctl reseal --apply` (or let `setup --efi` do it).

</details>

---

**Next:** [Unified CLI reference (`nullarc-ctl`)](NULLARC-CTL.md) · [Hardware Compatibility List](HCL.md) · [Seamless Upgrade & OTA](SEAMLESS-UPGRADE-AND-OTA.md) · [In-Kernel Boot (Zero `phxdebug=1`)](INKERNEL-MESBOOT-NO-PHXDEBUG.md)
