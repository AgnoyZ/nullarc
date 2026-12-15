# nullarc unified installer toolkit

`tools/nullarc-ctl.sh` consolidates the scattered deploy/rollback scripts on
the reference machine into one auditable tool.  It is safe by construction:

- `audit` and every `--dry-run` are **read-only**;
- every mutation is preceded by a timestamped backup with SHA-256, inode and
  mode, plus a `bash -n`-validated `rollback.sh`;
- any later failure automatically restores the components already applied, in
  reverse order, and verifies their hashes (and, for `nvrm610.conf`, the
  original inode).

## Commands

```sh
sudo tools/nullarc-ctl.sh audit                 # structured text inventory
sudo tools/nullarc-ctl.sh audit --json          # machine-readable inventory
sudo tools/nullarc-ctl.sh install --dry-run --stage-dir /path/to/release
sudo tools/nullarc-ctl.sh upgrade --stage-dir /path/to/release
sudo tools/nullarc-ctl.sh install --stage-dir DIR --component nvmtl,nvrm-conf
sudo tools/nullarc-ctl.sh rollback --backup /private/var/db/nullarc-installer/<stamp>
sudo tools/nullarc-ctl.sh uninstall             # never removes EFI kexts by default
sudo tools/nullarc-ctl.sh uninstall --component phxbringup-efi,nmtrust-efi  # opt-in EFI removal
sudo tools/nullarc-ctl.sh restore-phxgpu --check-only   # after a macOS update
sudo tools/nullarc-ctl.sh restore-phxgpu                # restore + verify + relink
```

Components: `all`, `nvmtl` (Metal plugin + `/Library/GPUBundles` aliases and
optional `libphxvcnvt.dylib`), `nvrm-conf`, `nmtrust-list` (strict-AMFI
`NMTrust.kext` + regenerated `NMTrustList.kext`), `phxaccel` (kext + AuxKC),
`daemons` (v0.4.0 LaunchDaemons and `NullArc` runtime scripts/assets),
`phxbringup-efi` (OpenCore kext; opt-in for uninstall) and `nmtrust-efi`
(optional `EFI/OC/Kexts/NMTrust.kext`; opt-in for uninstall).

`--stage-dir` accepts the release layout produced by
`tools/release/build_release.sh` (`PhxGPU/…`, `Library/Extensions/PhxAccel.kext`,
`EFI/OC/Kexts/PhxBringup.kext`) and the flatter layout used by the test suite.
The v0.4.0 daemons/scripts are version-controlled in `tools/launchd/`:

## Safety invariants enforced by code

| Invariant | Where |
|---|---|
| SIP must allow kext/AuxKC changes (fail closed) | `preflight()` before the transaction exists |
| Every non-nullarc AuxKC kext is preserved | `_preserved_before_auxkc()` + post-build `kmutil inspect` |
| `NVMTLDriver` is signed **in a private stage**, verified there, then swapped with `rename(2)` (new inode) | `_sign_stage_plugin()` / `_swap_dir()` |
| `nvrm610.conf` is written in place (`truncate+write`), pre-inode == post-inode | `model.write_in_place()` |
| EFI copy uses `ditto --noextattr`, `plutil -lint`, `ocvalidate`, cold-remount readback, guaranteed unmount | `_EfiMount` / `step_efi()` |
| Any failure rolls back every already-applied component and verifies it | `install()` / `Transaction.rollback()` |

The live binary is **never** passed to `codesign`: only the private staging
copy is signed and verified.

## Strict AMFI (v0.4.0)

`NMTrust.kext` allows a Metal image only when its 20-byte CDHash is listed in
`/Library/Extensions/NMTrustList.kext`. Both kexts are always named with
`--bundle-path` when an AuxKC is rebuilt, so a `phxaccel` rebuild can never
silently drop the allow-list. Whenever `nvmtl` installs/re-signs
`NVMTLDriver.bundle` or `libphxvcnvt.dylib` — or `nmtrust-list` runs — the
installer regenerates the list from the exact installed PhxGPU tree via
`tools/security/gen-cdhash-manifest.py --root … --emit-trust-list-kext`,
validates it with `plutil -lint`, and publishes it with a new inode. A
generator failure is a hard failure (`InstallError`), never a warning: strict
AMFI with a stale list rejects every driver image.

`audit` compares the list against the live Mach-O CDHashes and reports
`missing`, `extra` and `stale` hashes, the `NMTrust.kext`/AuxKC membership, and
a warning when the deprecated `local.phxboot.plist` is still installed.

## PhxGPU and macOS OTA updates

A macOS minor update rebuilds `CoreTypes.bundle/Contents/Library` and deletes
`PhxGPU`; WindowServer then aborts with "Failed to create MetalDevice".
Every successful `install` captures a verified snapshot at
`/private/var/db/nullarc-installer/ota-phxgpu/` (tree copy + `manifest.json`
with SHA-256 and CDHash per file). After an update:

```sh
sudo tools/nullarc-ctl.sh restore-phxgpu --check-only   # exit 0, status needs-restore
sudo tools/nullarc-ctl.sh restore-phxgpu               # atomic tree restore
```

The restore verifies every snapshot hash before publishing, runs
`codesign --verify --deep --strict` on the restored bundle, repairs the
`/Library/GPUBundles/NVMTLDriver.bundle` and `nvmtl` aliases (a real `nvmtl`
directory is left intact) and the `nvrm610.conf` hardlink, then cross-checks
the restored CDHashes against `NMTrustList.kext`. `--dry-run` plans without
touching anything.

## v0.4.0 daemons

`NULLARC_DAEMONS` is the five-plist v0.4.0 set
(`local.phxv2startup`, `phx-vcn`, `phx-zerocopy`, `phx-power-tune`,
`phx-m2-rearm`); `NULLARC_DAEMON_SCRIPTS` covers `phx-zerocopy.sh`,
`phx-power-tune.sh`, `phx-vcn.sh`, `phx-m2-rearm.sh`, with optional
`phx-vcnstage` + `vcn_4_0_2.bin` assets. `local.phxboot.plist` is in
`LEGACY_DAEMONS`: it is warned about in `audit`, never freshly installed from
a stage, and removed by `uninstall`/migration. The kill switches are
`phxpm-off`, `phxzc-off`, `phxzc-async-off`, `phxvcn-off`, `phxvcn-arena-bar0`,
`phxhwcursor-off`, `phxsdma-off`, `phxgfxoff-off`.

## Backups

Each run creates `/private/var/db/nullarc-installer/<UTC-stamp>/` (or
`<backup-root>`), containing:

```
manifest.json     full record (component, path, kind, sha256, inode, mode)
manifest.tsv      the same, tab separated
rollback.sh       self-contained, bash -n verified, restores in reverse order
files/            byte-for-byte copies of every path that was replaced
staged/           the signed copy that was installed (install only)
```

Existing `/private/var/db/nullarc-*` rollback scripts from earlier workstreams
are detected by `audit` and checked with `bash -n`; they are never modified.

## Offline testing

```sh
make test-installer
```

`tests/test_nullarc_installer.py` builds a temporary fake root and replaces
every mutating tool through the documented hooks:

```
KMUTIL_BIN CODESIGN_BIN CSRUTIL_BIN DISKUTIL_BIN OCVALIDATE_BIN
LAUNCHCTL_BIN PLUTIL_BIN DITTO_BIN KEXTSTAT_BIN SHASUM_BIN
NMTRUST_GEN_BIN
```

`NMTRUST_GEN_BIN` replaces the NMTrust CDHash generator; the test stand-in
uses the real Mach-O parser but skips the live-tree completeness checks.
`--root DIR` remaps every absolute path.  The suite covers audit, a zero-byte
dry run, the install happy path (new plugin inode, unchanged config inode,
preserved AuxKC kexts, manifest/rollback generation), mid-install faults
(`kmutil create` failure, a dropped preserved kext, SIP enabled), explicit
rollback, uninstall preservation, strict-AMFI list regeneration and drift
detection, v0.4.0 daemon install/migration, OTA PhxGPU wipe recovery, and
`bash -n` / `plutil -lint` for every file in `tools/launchd/`.
