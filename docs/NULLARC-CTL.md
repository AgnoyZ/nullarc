# `nullarc-ctl` — Unified NullArc Operations CLI

`tools/nullarc-ctl` (`tools/nullarc_ctl/nullarc_ctl.py`) is a pure Python 3
stdlib-only operations CLI for managing, diagnosing, upgrading, and safely
rolling back the NullArc macOS RDNA 3 (`gfx1103` / Radeon 780M) driver stack.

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
- **Zero live EFI / NVRAM / SIP mutations:** `nullarc-ctl` never writes EFI,
  NVRAM, or SIP directly; it verifies state and prints exact operator steps
  whenever an OpenCore change is needed.

---

## Architecture

```
tools/
├── nullarc-ctl                       # Executable wrapper entrypoint
└── nullarc_ctl/
    ├── __init__.py                   # Package version
    ├── common.py                     # Constants, CommandRunner, Mach-O UUID/CDHash parser,
    │                                 # renamex_np(RENAME_SWAP), nvrm610.conf in-place helper,
    │                                 # app-profiles.conf linter
    ├── inspect_ops.py                # Read-only: doctor, ota-check, diag + PII scrubber
    ├── mutate_ops.py                 # Mutating (--dry-run default): reseal, trust-sync,
    │                                 # swap, rollback
    ├── lifecycle_ops.py              # OCLP-style: install, unpatch, repatch,
    │                                 # daemon-consolidate + local.nullarc.conf schema
    └── nullarc_ctl.py                # CLI parser & dispatcher
```

---

## Subcommand Reference

All subcommands accept `--json` for machine-readable output and `--root <dir>`
for offline fake-root testing.

### Read-Only Commands

| Command | Purpose | Exit Code |
|---|---|---|
| `tools/nullarc-ctl doctor [--json]` | Full stack health check (`PhxBringup`, loaded kexts, `NMTrustList` CDHash match, AuxKC 5-kext guard, `codesign --verify --deep --strict`, `nvrm610.conf` inode & wave32 interlock, `app-profiles.conf` linter, LaunchDaemons & kill-switches, `boot-args` seal, 7 fault sysctls, `WindowServer` PID, VCN firmware). | `0` healthy, `1` any `FAIL` |
| `tools/nullarc-ctl ota-check [--json]` | Pre- or post-OTA readiness and drift audit (`sw_vers`/XNU version, `CoreTypes/PhxGPU` symlinks, `nvrm610.conf` inode, AuxKC 5 kexts, `NMTrustList` drift, `boot-args` seal, `-btleadv` note) with exact recovery commands. | `0` OTA-ready, `1` drift detected |
| `tools/nullarc-ctl diag [--out <path>] [--format markdown\|json]` | Exports a privacy-scrubbed diagnostic bundle for bug reports (UUIDs, CDHashes, SHA-256s, sysctl counters, `PhxBringup`/`NMXAccel` telemetry, LaunchDaemon log counts). Automatically scrubs usernames, hostnames, serial numbers, MAC addresses, private IPs, and email addresses. | `0` |

### Atomic Driver & Trust Operations (`--dry-run` default)

```sh
# 1. Recompute and atomically reseal boot_args_sha256 in startup-config.{m2,trial}.json
sudo tools/nullarc-ctl reseal --dry-run
sudo tools/nullarc-ctl reseal --boot-args '<new boot-args>' --apply

# 2. Compute exact unique CDHashes (zero stale entries), verify codesign --deep --strict,
#    emit NMTrustList.kext, and rebuild AuxKC preserving all 5 required kexts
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

Every `swap` and `rollback` enforces:
- **Pre-flight:** live `WindowServer` PID present, 0 core GPU/PM/ZC faults,
  `codesign --verify --deep --strict`, and `NMTrustList.kext` CDHash check.
- **Post-flight:** `WindowServer` PID unchanged, 0 core faults, and
  `nvrm610.conf` inode unchanged.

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
