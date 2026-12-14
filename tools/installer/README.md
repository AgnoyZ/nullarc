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
sudo tools/nullarc-ctl.sh uninstall             # never removes the EFI kext by default
sudo tools/nullarc-ctl.sh uninstall --component phxbringup-efi   # opt-in EFI removal
```

Components: `all`, `nvmtl` (Metal plugin + `/Library/GPUBundles` aliases and
optional `libphxvcnvt.dylib`), `nvrm-conf`, `phxaccel` (kext + AuxKC),
`daemons` (LaunchDaemons and `NullArc` support scripts), and
`phxbringup-efi` (OpenCore kext; opt-in for uninstall).

`--stage-dir` accepts the release layout produced by
`tools/release/build_release.sh` (`PhxGPU/…`, `Library/Extensions/PhxAccel.kext`,
`EFI/OC/Kexts/PhxBringup.kext`) and the flatter layout used by the test suite.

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
```

`--root DIR` remaps every absolute path.  The suite covers audit, a zero-byte
dry run, the install happy path (new plugin inode, unchanged config inode,
preserved AuxKC kexts, manifest/rollback generation), mid-install faults
(`kmutil create` failure, a dropped preserved kext, SIP enabled), explicit
rollback, and uninstall preservation.
