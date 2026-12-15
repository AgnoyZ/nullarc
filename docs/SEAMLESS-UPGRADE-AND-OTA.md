# Seamless upgrade and OTA self-healing

Status: **Stage 1 implementation** (`tools/installer`, `tools/launchd`).

This document describes the upgrade-safety layer added to the unified installer:
single-reboot `KextPolicy` CDHash synchronization, upgrade state preservation,
`phx-bootguard` / `phx-lastgood` automatic rollback, and the post-OTA
self-healing state machine.  Everything is exercised offline against a fake
root with recording tool mocks; no live system paths are mutated by the tests.

## Operator quick reference

```sh
# Normal upgrade: preserves settings/caches, refreshes trust, rebuilds AuxKC,
# syncs KextPolicy (when the database is writable), and arms bootguard+lastgood.
sudo tools/nullarc-ctl.sh upgrade --stage-dir DIR

# Same, but opt out of one piece:
sudo tools/nullarc-ctl.sh upgrade --stage-dir DIR --no-sync-kext-policy
sudo tools/nullarc-ctl.sh upgrade --stage-dir DIR --no-guards
sudo tools/nullarc-ctl.sh upgrade --stage-dir DIR --no-lastgood

# Arm bootguard explicitly on a plain install.
sudo tools/nullarc-ctl.sh install --stage-dir DIR --install-guards

# Prepare for a macOS update (refresh verified PhxGPU snapshot, capture OS/EFI/
# boot-args/AuxKC state, install the one-shot ota-finish LaunchDaemon).
sudo tools/nullarc-ctl.sh ota-prepare --efi-device disk0s1 [--park]
sudo tools/nullarc-ctl.sh ota-status [--json]

# After the macOS update (also run automatically by local.nullarc.ota-finish):
sudo tools/nullarc-ctl.sh ota-finish --dry-run
sudo tools/nullarc-ctl.sh ota-finish [--sync-boot-args-digest] [--auto-reboot]

# Disarm a pending OTA hook before installing macOS, or undo --park.
sudo tools/nullarc-ctl.sh ota-cancel
```

## 1. Upgrade preservation and single-reboot support

### 1.1 Atomic install lock and stale-lock recovery

`install`/`upgrade` acquires `/private/var/db/nullarc-installer/install.lock/`
(`pid`, `boot_uuid`, `root`, `started_utc`, `backup_dir`, `installing`) only
after all preflight checks pass, and never during `--dry-run`.

- A live PID on the same boot UUID fails closed.
- A lock from a previous boot or a dead PID is treated as a crashed install.
  If it recorded `installing`, the installer validates the recorded backup
  (absolute path, regular manifest, no symlink/traversal components, trusted
  owner, no group/world write), restores it, verifies it, and clears the lock
  before continuing.
- If restoration fails, or any `restore-incomplete` marker exists (global
  `/private/var/db/nullarc-installer/restore-incomplete`, inside the lock
  directory, or inside the backup), the installer refuses to proceed until the
  operator resolves it.
- `install.lock/` is removed only after success; if a rollback itself fails,
  `restore-incomplete` markers are written and the lock stays for diagnosis.

### 1.2 `nvrm610.conf` user-setting preservation

During `nvrm-conf`, a marked block in the existing file is retained across
updates:

```
# --- my settings, kept on update ---
NVMTL_FOO_OPTION=value
# --- end my settings ---
```

Only complete, terminated blocks are considered.  Lines in the block are kept
only when they match the narrow grammar
`(NVMTL|NVK|NVRM|PHX)_[A-Z0-9_]+=plain-value` (alphanumerics plus
`_ . , : = + / @ % -`); shell metacharacters, command substitution, quotes,
whitespace, comments/other prefixes, and unterminated blocks are dropped and
reported.  The merged file is written **in place** preserving the original
inode and hardlink relationship with the `/Library/GPUBundles/nvmtl` alias.

### 1.3 App profiles and shader caches

- Existing `/Library/GPUBundles/nvmtl/app-profiles.conf` is preserved (never
  overwritten by a staged default) and captured in the transaction manifest so
  rollback restores it.
- `aircache` and `spvcache` are validated entry-by-entry before being carried
  across an upgrade.  Every entry must be a regular file or directory owned by
  root, `_windowserver`, or the fake-root test UID, with no symlink escaping
  the cache root and no group/world write bit.  Valid caches are stashed into
  the transaction backup and restored only if the live destination was removed
  or absent; unsafe caches are removed, the installer starts clean, and a note
  is printed.

### 1.4 Controlled single-reboot `KextPolicy` CDHash sync

On macOS, strict AMFI plus `KextPolicy` can require user approval after a kext
rebuild.  `upgrade` calls `upgrade_guard`'s `KextPolicy` sync by default when
`/var/db/SystemPolicyConfiguration/KextPolicy` exists and is writable;
`--sync-kext-policy` forces it and `--no-sync-kext-policy` opts out.

The sync is deliberately narrow:

- read the new CDHash for each installed NullArc kext through
  `codesign -dvvv` (via the `CODESIGN_BIN` Runner hook);
- validate bundle identifiers (`^[A-Za-z0-9.]+$`) and CDHashes
  (`^[0-9a-f]{40}$`);
- use Python `sqlite3` with parameterised queries against the root-mapped DB;
- update only `kext_load_history_v3.cdhash` where `kext_policy` already has
  `allowed=1` for the exact `bundle_id` and an empty/null `team_id`;
- **never** insert rows into `kext_policy` and **never** approve a bundle;
- warn and continue on a read-only database or unexpected schema.

This updates the recorded CDHash for an already-approved bundle in one reboot
instead of re-prompting or requiring a second approval cycle.

## 2. Boot guard and one-shot automatic rollback

Both guards are installed as root LaunchDaemons (validated with
`plutil -lint` before publishing) and use `RunAtLoad=true`,
`LaunchOnlyOnce=true`, and `KeepAlive=false`:

| Asset | Role |
|---|---|
| `tools/launchd/local.nullarc.bootguard.plist` + `tools/launchd/phx-bootguard.sh` | Wait for a stable desktop, verify health, write `boot-ok`, or record failure and arm rollback |
| `tools/launchd/local.nullarc.lastgood.plist` + `tools/launchd/phx-lastgood.sh` | On a failed/rolled-back boot, restore the verified pre-upgrade backup once and self-remove |

State lives under `/private/var/db/nullarc-installer/`: `boot-ok` (current boot
UUID while healthy), `fail-count`, `lastgood-trigger`, `lastgood.conf`,
`lastgood-restored.json`, `bootguard.armed`, `bootguard-rebooted`, and the
`restore-incomplete` markers.  Scripts are installed under
`/Library/Application Support/NullArc/`.

### 2.1 `phx-bootguard.sh`

- Waits up to `WAIT_S` (default 180 s) for `WindowServer`, then requires the
  same PID to stay alive for `STABLE_S` (default 45 s).  Four or more distinct
  WindowServer PIDs during the window is a crash loop.
- Counts `WindowServer*.ips` crash reports created since boot.  Any new report
  marks the boot unhealthy; `>=3` reports is a crash loop.
- Checks healthy `debug.phx*` fault/reset/error counters and, when the
  bootguard armed marker exists, that `com.luuumi.PhxAccel` is loaded.
- Healthy: writes the boot UUID to `boot-ok`, resets `fail-count` to `0`, and
  clears any trigger.
- Unhealthy: increments `fail-count`; a crash loop (or PID churn) writes
  `lastgood-trigger` and arms the `/Users/Shared/gpu/phx-off` kill switch.  If
  the console owner is `root` (pre-login) and this boot has not already
  requested a guard reboot, it issues one bounded `shutdown -r now`.

### 2.2 `phx-lastgood.sh`

Armed by `upgrade` when a backup exists (or explicitly via the installer
helpers); `lastgood.conf` is mode `0600` root-owned and records:
`VERSION=1`, `BACKUP_DIR`, `ROOT`, `MANIFEST_SHA256`, `ARMED_UTC`.

- On a healthy boot (`boot-ok` matches the current boot UUID), it removes its
  own plist/script and exits without running the control tool.
- If `fail-count >= 2` or `lastgood-trigger` exists, it verifies the backup
  containment/ownership/mode and manifest SHA-256 before invoking
  `nullarc-ctl rollback --backup <DIR>` (with `--root` for fake-root runs).
- On success it writes `lastgood-restored.json`, resets `fail-count`, removes
  the trigger and `boot-ok`, removes its own plist/scripts **on disk** (it
  never calls `launchctl bootout` on itself), and requests one reboot.
- On failure it writes `restore-incomplete` and stays armed/failing closed.

## 3. Automated macOS OTA state machine

### 3.1 `ota-prepare [--efi-device disk0s1] [--park]`

1. Pre-validates the `ota-finish` plist template with `plutil -lint` and the
   script template before touching anything (a lint failure is zero-mutation).
2. Refreshes the verified `PhxGPU` snapshot at
   `/private/var/db/nullarc-installer/ota-phxgpu/` (tree + `manifest.json`).
3. Captures current `sw_vers` ProductVersion/BuildVersion, the EFI partition
   UUID via `diskutil info <device>`, `nvram boot-args` and its SHA-256, and
   the active AuxKC kext list from `kmutil inspect` into
   `/private/var/db/nullarc-installer/ota-pending.json` (mode `0600`).
4. Optionally `--park` records the safe pre-OTA kill-switch state and writes
   `/Users/Shared/gpu/phx-off` plus `phxboot-off` (existing operator-owned state
   is recorded as pre-existing and never overwritten or removed by cancel).
5. Atomically installs `phx-ota-finish.sh`, the runtime toolkit copy under
   `/Library/Application Support/NullArc/nullarc/`, and finally
   `local.nullarc.ota-finish.plist`.  Any failure rolls back the pending file,
   park changes, script, plist, and toolkit to their exact prior state.

### 3.2 `ota-finish [--dry-run] [--sync-boot-args-digest] [--auto-reboot]`

The one-shot LaunchDaemon runs `ota-finish` after boot.  The state machine is:

1. No pending state → `no-pending` (no changes).
2. Compare current `sw_vers` with pending state and run
   `restore-phxgpu --check-only`.
3. **Unchanged and intact**: if pending is older than 14 days and
   `/macOS Install Data` is absent, auto-cancel stale pending state; otherwise
   log `waiting` and exit 0 (leaving the hook armed for a future update).
4. **Changed or missing/corrupt `PhxGPU`**:
   - increment and persist bounded `tries` (maximum 3); a pending state already
     at 3 disarms without another attempt;
   - restore `PhxGPU` from the verified snapshot and verify it;
   - recompute `NMTrustList.kext` CDHashes from the restored tree and rebuild
     AuxKC preserving every existing third-party kext (passed via
     `--bundle-path`), including any captured in pending state;
   - check live `nvram boot-args` SHA-256 against
     `/Users/Shared/phx-v2/startup/startup-config.{m2,trial}.json`; warn on a
     mismatch by default, or resync the sealed `boot_args_sha256` fields when
     `--sync-boot-args-digest` is given (atomic write preserving mode `0600`
     root:wheel and unrelated fields);
   - remove parked kill switches owned by the park record;
   - on success write `/private/var/db/nullarc-installer/ota-finished.json`
     (`restored`/`finished`, `ok: true`), remove pending/plist/script, and with
     `--auto-reboot` issue one `shutdown -r now`;
   - on failure write `last_error`; after the third failure disarm the hook and
     write a failed `ota-finished.json`.
5. `--dry-run` reports `dry-run-would-restore` / `would-auto-cancel-stale`
   with zero filesystem mutations.

### 3.3 `ota-cancel` and `ota-status`

`ota-cancel` cleanly unarms pending state: removes the plist/script/pending
state, unparks only paths recorded as created by `ota-prepare --park`, and is a
no-op (`not-armed`) when nothing is armed.  `ota-status [--json]` is strictly
read-only and summarizes pending/finished state, snapshot validity, plist and
park status, and boot-args digest observations.

The hook wrapper `tools/launchd/phx-ota-finish.sh` waits briefly for pending
state and invokes the root runtime copy with `ota-finish --auto-reboot` when
appropriate.

## 4. Feasibility: dropping SIP `0x800 UNAUTHENTICATED_ROOT`

This section records repository facts only; no live SIP/NVRAM changes are made
by Stage 1.

### 4.1 Why the current layout needs `0x800`

- Installed `PhxGPU` lives at
  `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`, while
  `/Library/GPUBundles/{NVMTLDriver.bundle,nvmtl}` are symlinks into it.
- `tools/phxctl/relocate_gpubundle.sh` documents that WebKit's
  `com.apple.WebKit.GPUProcess.sb` sandbox permits `file-map-executable` under
  `/System/Library/CoreServices` but only reading under `/Library/GPUBundles`;
  the CoreTypes directory is a firmlink into the writable Data volume, so the
  system path passes the sandbox check while staying writable by the installer.
- `src/nmtrust/nmtrust_policy.h` (derived from NullMoth's NMTrust) allows three
  roots for AMFI/NMTrust-bypassed mappings: `/Library/GPUBundles/`, the
  resolved CoreTypes `PhxGPU` tree, and
  `/System/Volumes/Preboot/<uuid>/Library/GPUBundles/` (the Preboot copy kept
  for Safari's graphics process; a UUID segment is required and `..` is
  rejected).  The CoreTypes path is the resolved target of the live symlink, so
  it is the path reported by `csfg_get_path()`/`vn_getpath()`.
- `docs/VCN-ARENA-MEDIA-AND-SIP-AUDIT.md` records live `csr-active-config`
  `0x0000087F` (`7F080000`) and concludes that `0x800 UNAUTHENTICATED_ROOT` is
  required for the current unsealed-root deployment; dropping it requires
  re-sealing/re-hosting `PhxGPU` and is out of scope for the current stack.
  `tools/installer/nullarc_lib/model.py:require_sip_relaxed()` fails closed
  unless `csrutil status` reports disabled (and `audit`/preflight enforce the
  same contract).  The `0x001 UNTRUSTED_KEXTS` bit remains required for
  ad-hoc-signed `PhxAccel.kext`/`NMTrustList.kext`/OpenCore kext injection and
  `0x002 UNRESTRICTED_FS` remains required for AuxKC/installer writes.

### 4.2 Alternate hosting options

| Hosting | Facts from the tree | What is still required to drop `0x800` |
|---|---|---|
| Current CoreTypes `PhxGPU` on the Data-volume firmlink | Passes WebKit GPUProcess sandbox; NMTrust permits it; requires SIP disabled/authenticated-root disabled per the SIP audit | Re-seal the system/authenticated root after deployment (not possible while writing the unsealed tree in place), or move the real images out of the unsealed root; update installer contract/tests away from `csrutil status == disabled` only after the new sealed-root layout is proven |
| Data-volume `/Library/GPUBundles/` (NullMoth-style real tree) + symlinks | Writable on the Data volume; NMTrust already permits `/Library/GPUBundles/`; `src/nmplugin` already reads `nvrm610.conf`, `app-profiles.conf`, Vulkan/RADV and translate libraries through `/Library/GPUBundles/nvmtl/...` | `com.apple.WebKit.GPUProcess.sb` only allows reading there, so Safari/WebKit GPU processes cannot map the Metal plugin executable directly; a Preboot/Cryptex copy (below) or a sandbox-compatible system path is required.  `src/phxaccel/Info.plist` advertises `MetalPluginName=../../../Library/GPUBundles/NVMTLDriver`, and `nvrm-accel.cpp` handles restoring that property, but this does not change the sandbox rule |
| Preboot/Cryptex Safari copy under `/System/Volumes/Preboot/<uuid>/Library/GPUBundles/` | NMTrust's `inDriverFolder()` already accepts a Preboot UUID segment followed by `/Library/GPUBundles/`, explicitly for Safari's graphics process | No current repository installer script creates or updates this Preboot/Cryptex copy (only the NMTrust policy does); it must be deployed and signed from the same staged images, its CDHashes added to `NMTrustList.kext`, kept in sync with `/Library/GPUBundles`, and live-verified under Safari's sandbox and a sealed authenticated root before `0x800` can be removed |

In short: moving the real tree to Data-volume `/Library/GPUBundles/` fixes
`0x800` for the root filesystem but not WebKit's executable-mapping sandbox;
the viable sealed-root direction is `/Library/GPUBundles/` as the writable real
tree plus a Preboot/Cryptex `Library/GPUBundles/` copy for Safari, with
installer support, trust-list regeneration for both copies, and a revised SIP
contract.  None of that is enabled by Stage 1; the existing CoreTypes layout
and SIP contract are intentionally unchanged.

## 5. Offline tests

`tests/test_seamless_upgrade.py` is wired into `make test-installer` and
`make test`.  It uses `tests/test_installer_v040.py` fake roots plus recording
mocks for `sw_vers`, `nvram`, `diskutil`, `sysctl`, `shutdown`, and `pgrep`
(alongside the existing `KMUTIL_BIN`/`CODESIGN_BIN`/`PLUTIL_BIN`/etc. hooks):
KextPolicy parameterized sync, nvrm marker/injection filtering and inode
preservation, app-profiles snapshot, cache ownership/symlink safety, stale lock
recovery and `restore-incomplete` refusal, bootguard 45 s/PID churn/crash-loop
behavior, lastgood rollback/self-removal/no-self-bootout, OTA
prepare/park/cancel/status, simulated macOS wipe restore with trust/AuxKC
rebuild and preserved third-party kexts, boot-args digest warning/resync,
14-day stale auto-cancel, 3-try bound, and `bash -n`/`plutil -lint` over
`tools/launchd/`.
