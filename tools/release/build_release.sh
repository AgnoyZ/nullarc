#!/bin/bash
# Reference-machine staging helper for a NullArc release package.
#
# Legacy root-only collector: reads the EFI partition, /Library, and
# /Users/Shared/gpu from the reference Mac and stages artifacts under
# <out>/nullarc-<version>/.
#
# WARNING: This script is NOT the verified release gate. Do NOT run it in
# offline CI or unit tests. After staging, run the offline stdlib-only packager:
#
#   python3 tools/build_release_bundle.py \
#       --version "$V" --stage-dir "$OUT/nullarc-$V" --out-dir "$OUT"
#
# tools/build_release_bundle.py enforces the v0.8.0 gates before emitting
# MANIFEST.txt (schema nullarc-release-manifest/2), SHA256SUMS.txt,
# RELEASE_NOTES.md, and the deterministic tarball:
#   - kKextBuild=36 source invariant + 4-token PCI ID match against source
#   - PhxBringup, NMTrust, SMCPhxSensor, PhxAccel, NMTrustList kext contracts
#   - exact 9-CDHash NMTrustList.kext parity (0 missing, 0 stale, 0 duplicates)
#   - libnullarc_air_nir.dylib exact 6 exports / 3 /usr/lib system dylibs
#   - libphxvcnvt.dylib exact 19-symbol export surface (incl. PhxVcnVtCreateInstance /
#     PhxVcnVtCreateEncoderInstance)
#   - PhxVcnVideoDecoder.bundle 5 clear decoders + 2 hardware encoders, 0 DRM/FairPlay fourccs
#   - SSDT-DYTC-50W.aml signature/length/checksum + recovery-rescue.sh zero-dep checks
#
# Usage: tools/release/build_release.sh <version> <repo checkout> [out dir]
# Needs root (it reads the EFI partition). Leaves <out>/nullarc-<version>/ stage.
# NVIDIA-only files of the driver bundle and Apple binaries (air-opt) are left out.
set -euo pipefail
V=${1:?usage: build_release.sh <version> <repo checkout> [out dir]}
R=$(cd "${2:?usage: build_release.sh <version> <repo checkout> [out dir]}" && pwd)
OUT=${3:-$PWD}
H=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU
G=/Users/Shared/gpu
P=$OUT/nullarc-$V
FW="psp_13_0_4_toc.bin gc_11_0_1_pfp.bin gc_11_0_1_me.bin gc_11_0_1_mec.bin gc_11_0_1_mes_2.bin gc_11_0_1_mes1.bin
    gc_11_0_1_imu.bin gc_11_0_1_rlc.bin sdma_6_0_1.bin"

[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
rm -rf "$P"; mkdir -p "$P"/{EFI/OC/Kexts,Library/Extensions,Library/Video/Plug-Ins,PhxGPU/nvmtl,gpu/phxctl,gpu/fw,extras/firebat-u6c,tools}

# the EFI partition of the disk macOS booted from (disk numbers move when other drives enumerate first)
STORE=$(diskutil apfs list "$(diskutil info / | awk -F': *' '/Part of Whole/ {print $2}')" | grep -m1 'Physical Store' | grep -oE 'disk[0-9]+s[0-9]+')
ESP=${STORE%s*}s1
EFI=$(diskutil info "$ESP" | awk -F': *' '/Mount Point/ {print $2}')
[ -n "$EFI" ] || { diskutil mount "$ESP" >/dev/null; EFI=$(diskutil info "$ESP" | awk -F': *' '/Mount Point/ {print $2}'); }
[ -d "$EFI/EFI/OC" ] || { echo "no OpenCore on $ESP"; exit 1; }
for kext in PhxBringup NMTrust SMCPhxSensor; do
    if [ -d "$EFI/EFI/OC/Kexts/$kext.kext" ]; then
        ditto "$EFI/EFI/OC/Kexts/$kext.kext" "$P/EFI/OC/Kexts/$kext.kext"
    else
        echo "WARNING: EFI/OC/Kexts/$kext.kext not present on $ESP" >&2
    fi
done
cp "$R/hardware/Sample.plist" "$R/hardware/REQUIRED_KEXTS.md" "$P/EFI/OC/"
ditto /Library/Extensions/PhxAccel.kext "$P/Library/Extensions/PhxAccel.kext"
if [ -d /Library/Extensions/NMTrustList.kext ]; then
    ditto /Library/Extensions/NMTrustList.kext "$P/Library/Extensions/NMTrustList.kext"
fi
# Installed bundles may predate the supported PCI IDs (GitHub #3 / #4).
python3 "$R/tools/release/check_pci_matches.py" "$R" "$P"

# the plugin as it runs, without what only NVIDIA GPUs use
ditto "$H/NVMTLDriver.bundle" "$P/PhxGPU/NVMTLDriver.bundle"
rm -f "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvdec_* "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvenc_*
rm -rf "$P/PhxGPU/NVMTLDriver.bundle/Contents/Resources/sass"
codesign --force --sign - "$P/PhxGPU/NVMTLDriver.bundle" >/dev/null 2>&1
# Mesa RADV, the Vulkan loader and its ICD manifest; not air-opt (an Apple binary) and not the shader caches
for f in libvulkan_radeon.dylib libphxvcnvt.dylib libnullarc_air_nir.dylib radeon_icd.json nvrm610.conf; do
    cp "$H/nvmtl/$f" "$P/PhxGPU/nvmtl/"
done
L=$(readlink "$H/nvmtl/libvulkan.1.dylib"); cp "$H/nvmtl/$L" "$P/PhxGPU/nvmtl/"
ln -s "$L" "$P/PhxGPU/nvmtl/libvulkan.1.dylib"; ln -s libvulkan.1.dylib "$P/PhxGPU/nvmtl/libvulkan.dylib"

# cold-start CoreMedia VideoToolbox decoder plug-in bundle
if [ -d /Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle ]; then
    ditto /Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle "$P/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle"
else
    echo "WARNING: /Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle not present" >&2
fi

# boot-time bring-up: scripts from the repository, tools built on the Mac, the firmware the scripts are written for
for f in phxboot.sh full.sh bringup5.sh kinst.sh local.phxboot.plist; do cp "$R/tools/phxctl/$f" "$P/gpu/"; done
for tool in phxctl mesboot phx_boot_bringup; do
    if [ -f "$G/phxctl/$tool" ]; then
        cp "$G/phxctl/$tool" "$P/gpu/phxctl/"
    else
        echo "WARNING: $G/phxctl/$tool not present" >&2
    fi
done
for f in $FW; do cp "$G/fw/$f" "$P/gpu/fw/"; done

cp "$R/install/install.sh" "$R/install/uninstall.sh" "$P/"
cp "$R/docs/INSTALL.md" "$R/docs/INSTALL_RU.md" "$R/LICENSE" "$R/THIRD_PARTY_NOTICES.md" "$P/"
cp -R "$R/LICENSES" "$P/"
cp "$R/hardware/acpi/SSDT-ADP1.aml" "$R/hardware/acpi/SSDT-ADP1.dsl" "$P/extras/firebat-u6c/"
if [ -f "$R/hardware/acpi/SSDT-DYTC-50W.aml" ]; then
    cp "$R/hardware/acpi/SSDT-DYTC-50W.aml" "$P/extras/firebat-u6c/"
fi
if [ -f "$R/tools/recovery-rescue.sh" ]; then
    cp "$R/tools/recovery-rescue.sh" "$P/tools/recovery-rescue.sh"
fi
cat > "$P/README.txt" <<EOF
nullarc $V — Metal on AMD Radeon 780M for macOS Tahoe

  INSTALL.md / INSTALL_RU.md   how to install, check, update and remove it
  install.sh, uninstall.sh     run with sudo from this folder
  EFI/OC/Kexts/PhxBringup.kext goes into your OpenCore EFI
  EFI/OC/Kexts/NMTrust.kext, SMCPhxSensor.kext
                               strict AMFI trust + AppleSMC GPU sensor kexts
  Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle
                               VCN 4.0.2 cold-start VideoToolbox decoder plug-in
  extras/firebat-u6c/          SSDT-ADP1 and SSDT-DYTC-50W ACPI tables
  tools/recovery-rescue.sh     zero-dependency macOS Recovery rescue script
  LICENSE, THIRD_PARTY_NOTICES.md, LICENSES/
                               the licenses of everything in this package; parts derived from NullMoth's
                               driver are for noncommercial use only (PolyForm Noncommercial 1.0.0)

https://github.com/AgnoyZ/nullarc
EOF
chown -R root:wheel "$P"; chmod 755 "$P"/install.sh "$P"/uninstall.sh "$P"/gpu/*.sh "$P"/gpu/phxctl/*
if [ -f "$P/tools/recovery-rescue.sh" ]; then chmod 755 "$P/tools/recovery-rescue.sh"; fi

# Verified release packaging (MANIFEST schema 2, 9-CDHash parity, round-trip SHA-256):
#   python3 "$R/tools/build_release_bundle.py" --version "$V" --stage-dir "$P" --out-dir "$OUT"
echo "Staged release tree at $P; run tools/build_release_bundle.py to verify and package."
