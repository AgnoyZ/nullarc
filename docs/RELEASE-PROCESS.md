# NullArc Release Process (v0.8.0)

This document describes the offline-verifiable release packaging pipeline for NullArc `v0.8.0` and the
gates required before any owner-approved publication.

> **Safety:** Do not run live system mutations, EFI/AuxKC/NVRAM writes, GPU/VCN submissions, git tag
> creation, or GitHub Release publication from CI or automated preparation tasks. `v0.8.0` preparation is
> strictly offline and pending final Wave 6 live packaging sign-off.

---

## 1. Pipeline Overview

| Stage | Owner | What happens |
|---|---|---|
| 1. Staging | Reference Mac (`tools/release/build_release.sh`, root-only) or offline fixture | Populate a stage tree with exact signed artifacts. The helper script is reference-only and is never executed by offline CI. |
| 2. Source invariants | `tools/build_release_bundle.py` | Verify `kKextBuild=36`, 11 `SMCPhxSensor` keys, `phxfb_bl_gamma`, Graphics ABI v2 declarations, `NVMTL_AIR_COMPILER_TEX` gate, tessellation bounds/synth headers (PR #128), G1/G2 opt-in gate tokens (PR #127/#129), and optional `--check-privacy-audit` from checked-out source. |
| 3. Artifact & contract gates | `tools/build_release_bundle.py` | Verify required inventory, PCI ID match against source plists, kext/video bundle schemas, ABI symbol/dylib gates, ACPI SSDT checksum, recovery/install static checks. |
| 4. Signature & trust parity | `tools/build_release_bundle.py` | `codesign --verify --deep --strict` on every Mach-O and signed bundle; exact **9-CDHash** `NMTrustList.kext` parity (0 missing, 0 stale, 0 duplicates, no unlisted Mach-O under `PhxGPU/`). |
| 5. Deterministic packaging | `tools/build_release_bundle.py` | Emit `MANIFEST.txt` (`nullarc-release-manifest/2`), `RELEASE_NOTES.md`, `SHA256SUMS.txt`, and deterministic `nullarc-<version>-macos26-x86_64.tar.gz`. |
| 6. Round-trip verification | `tools/build_release_bundle.py` | Extract to a temp directory; validate manifest schema; verify every file size/SHA-256/symlink and archive SHA-256; reject extra/missing files. |
| 7. Owner sign-off | Project owner | Approve the staged hashes and runbook; explicitly authorize any live staging/install, tag, or publish action. |

---

## 2. Stage Directory Layout

The bundler expects a `--stage-dir` containing at least:

```text
EFI/OC/Kexts/PhxBringup.kext/Contents/{Info.plist,MacOS/PhxBringup}
EFI/OC/Kexts/NMTrust.kext/Contents/{Info.plist,MacOS/NMTrust}
EFI/OC/Kexts/SMCPhxSensor.kext/Contents/{Info.plist,MacOS/SMCPhxSensor}
Library/Extensions/PhxAccel.kext/Contents/{Info.plist,MacOS/PhxAccel}
Library/Extensions/NMTrustList.kext/Contents/Info.plist
PhxGPU/NVMTLDriver.bundle/Contents/{Info.plist,MacOS/...}
PhxGPU/nvmtl/{libphxvcnvt.dylib,libnullarc_air_nir.dylib,libvulkan.1.4.362.dylib,libvulkan_radeon.dylib}
PhxGPU/nvmtl/{nvrm610.conf,radeon_icd.json,libvulkan.1.dylib -> libvulkan.1.4.362.dylib}
Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/{Info.plist,MacOS/PhxVcnVideoDecoder}
gpu/phxctl/phx_boot_bringup
extras/firebat-u6c/SSDT-DYTC-50W.aml   (also accepted at EFI/OC/ACPI/ or hardware/acpi/)
tools/recovery-rescue.sh              (also accepted at tools/recovery/recovery-rescue.sh)
install/{install.sh,uninstall.sh}
LICENSE, THIRD_PARTY_NOTICES.md
```

Required trust images (11 staged images; exact **9 unique CDHashes** when the three VCN dylibs share one
signed-binary CDHash):

1. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver`
2. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib`
3. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib`
4. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib`
5. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib`
6. `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib`
7. `PhxGPU/nvmtl/libphxvcnvt.dylib`
8. `PhxGPU/nvmtl/libvulkan.1.4.362.dylib`
9. `PhxGPU/nvmtl/libvulkan_radeon.dylib`
10. `PhxGPU/nvmtl/libnullarc_air_nir.dylib`
11. `Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder`

Any additional Mach-O placed under `PhxGPU/` that is not listed as a trust image fails closed.

---

## 3. Bundler Usage

### 3.1 Offline synthetic fixture (recommended for CI/pre-commit)

```sh
nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json
```

- Builds a complete synthetic v0.8.0 stage in a temporary directory (real source plists/scripts copied
  when present, synthetic Mach-Os with LC_UUID/LC_SYMTAB/LC_CODE_SIGNATURE, valid SSDT checksum,
  shared VCN CDHash).
- Runs every gate 100% offline with an internal synthetic codesign verifier; requires **no root, no live
  EFI, no `/usr/bin/codesign`, and no network**.
- `--dry-run` never creates or writes `--out-dir`.

### 3.2 Real stage verification

```sh
# Validation + round-trip only (no persistent output)
nice -n 15 python3 -B tools/build_release_bundle.py \
    --version v0.8.0 --stage-dir <stage-dir> --dry-run --json

# Package into an output directory
nice -n 15 python3 -B tools/build_release_bundle.py \
    --version v0.8.0 --stage-dir <stage-dir> --out-dir <out-dir> --json
```

Options:

| Option | Purpose |
|---|---|
| `--version` | Semantic tag `vN.N.N[-suffix]`; defaults to `v0.8.0` with `--synthetic-fixture` |
| `--stage-dir` | Staged release tree (required unless `--synthetic-fixture`) |
| `--out-dir` | Output directory (not written with `--dry-run`; optional with synthetic fixture) |
| `--dry-run` | Run every gate + packaging + round-trip inside a temp dir, writing nothing to `--out-dir` |
| `--synthetic-fixture` | Build and verify a synthetic v0.8.0 stage fully offline |
| `--expect-trust-cdhashes N` | Override the unique CDHash count gate (default `9`) |
| `--codesign-bin PATH` | Mock/alternate codesign binary (`NULLARC_CODESIGN_BIN`) |
| `--git-commit SHA` | Record an explicit commit in `RELEASE_NOTES.md` |
| `--repo-root PATH` | Override repo root for source-invariant/PCI checks |
| `--check-privacy-audit` | Run `.github/scripts/privacy_audit.py` and fail closed on any violation |
| `--privacy-audit-diff REF` | Diff base for `--check-privacy-audit` (default `origin/main`; `""` for full repo scan) |
| `--json` | Emit structured JSON summary |

### 3.3 Reference-machine staging helper

`tools/release/build_release.sh` is a legacy root-only collector that reads the reference Mac's EFI,
`/Library`, and `/Users/Shared/gpu` into `<out>/nullarc-<version>/`. It must **not** be executed by
offline CI/tests (static `bash -n` and source checks only). After staging, always run
`tools/build_release_bundle.py --version "$V" --stage-dir "$P" --out-dir "$OUT"` so the verified gates
decide whether a package may be published.

---

## 4. Trust-List (`NMTrustList.kext`) Generation Notes

For a real owner-approved staging pass, regenerate the trust list from the exact installed bytes:

```sh
python3 tools/security/gen-cdhash-manifest.py \
    --emit-trust-list-kext <NMTrustList.kext-dir> \
    --extra-binary <PhxGPU>/nvmtl/libnullarc_air_nir.dylib \
    --video-plugin-bundle <PhxVcnVideoDecoder.bundle>
```

- The default 9 core trust images plus `libnullarc_air_nir.dylib` and the `PhxVcnVideoDecoder` binary
  produce the v0.8.0 11-image / **9-unique-CDHash** set (the three VCN dylibs share one CDHash).
- The bundler fails closed on any missing, stale, duplicate, or unlisted CDHash; it never rewrites
  `NMTrustList.kext`.
- Keep `NMTrust.kext`, `NMTrustList.kext`, and AuxKC changes strictly synchronized; preserve all
  existing AuxKC kexts during rebuild.

---

## 5. Manifest Schema (`nullarc-release-manifest/2`)

`MANIFEST.txt` starts with:

```text
# NullArc Release Manifest — <version>
# Schema: nullarc-release-manifest/2
# Format: <sha256>  <size>  <rel_path>  [uuid=<UUID>] [cdhash=<CDHASH20>]
# Files: <count>
# NMTrustList unique CDHashes: <count>
# Kext build: 36
# Trust images: <count>
# AirNIR ABI: graphics_abi=v2 exports=6 system_libs=3
```

File rows carry a 64-hex SHA-256, non-negative byte size, safe relative path, and optional `uuid=`,
`cdhash=`, or `symlink=` tokens. The trailing section lists each verified CDHash as `cdhash  <40-hex>`.
`validate_manifest_text()` rejects wrong schema/version, header count mismatches, wrong `kKextBuild`,
duplicate paths, duplicate/invalid CDHashes, unknown tokens, and unsafe paths.

---

## 6. Offline Verification Checklist

Run with polite CPU scheduling before committing or opening a PR:

```sh
nice -n 15 bash -n tools/release/build_release.sh
nice -n 15 python3 -m py_compile tools/build_release_bundle.py tools/release/check_pci_matches.py
nice -n 15 python3 -B tools/build_release_bundle.py --synthetic-fixture --dry-run --json
nice -n 15 python3 -m unittest -v \
    tests/test_recovery_and_release.py \
    tests/test_release_pci_matches.py \
    tests/test_release_v080_pipeline.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --self-test
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

Expected: all commands exit `0`; the printer reports `0 violations`; the synthetic bundler JSON reports
`kext_build=36`, `manifest_schema=nullarc-release-manifest/2`, `trust_cdhash_count=9`,
`trust_image_count=11`, and `verified_roundtrip=true`.

---

## 7. Publication Gate (Manual, Owner-Approved Only)

This preparation task stops before publication. A future publication requires:

1. All offline gates green on the release commit (including privacy audit `0` violations).
2. Owner-approved Wave 6 live packaging sign-off with rollback artifacts retained.
3. Explicit confirmation that `kKextBuild=36`, `phxdebug=1` + sealed `boot_args_sha256`, SIP `0x803`,
   strict AMFI/NMTrust, and the Wave32 compute interlock are unchanged.
4. Real stage verification (`--dry-run`, then full `--out-dir`) with exact 9-CDHash parity and
   round-trip SHA-256 pass.
5. Only then: create the annotated tag and GitHub Release from the verified archive, attaching
   `SHA256SUMS.txt`, `MANIFEST.txt`, and `RELEASE_NOTES.md`; never publish a draft or unverified tree.

Rollback: keep prior EFI/OpenCore backup, `NMTrustList.kext`/AuxKC snapshot, and rollback scripts; use
`tools/recovery-rescue.sh` (`--safe-mode`, `--restore-backup`, `--restore-efi`) in Recovery if needed.
