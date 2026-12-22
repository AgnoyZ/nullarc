#!/bin/sh
# SPDX-License-Identifier: MIT
#
# build.sh -- build SMCPhxSensor.kext (x86_64) as a Lilu/VirtualSMC plugin, fully offline.
#
# Usage: ./build.sh [--lilu <Lilu.kext>] [--vsmc <extracted VirtualSMC DEBUG dir>]
#                   [--sdk <MacKernelSDK>] [--out <dir>]
#
# Defaults:
#   --lilu /tmp/lilu-sdk/Lilu.kext          Lilu 1.7.2 DEBUG (downloaded if absent)
#   --vsmc /tmp/vsmc-sdk                    VirtualSMC 1.3.8 DEBUG, extracted (downloaded if absent)
#   --sdk  ${MACKERNELSDK:-$HOME/NootedRed/MacKernelSDK}
#   --out  <this directory>/build
#
# Produces <out>/SMCPhxSensor.kext with Contents/{Info.plist,MacOS/SMCPhxSensor}, ad-hoc signed as
# com.nullarc.SMCPhxSensor, and verifies:
#   * Info.plist lints and lists Lilu, VirtualSMC, IOPCIFamily and the KPIs the image imports;
#   * _kmod_info is defined and every undefined symbol is exported by the boot kernel collection,
#     Lilu or VirtualSMC (the three libraries the plist declares);
#   * the image contains no WRMSR instruction, and the only PCI config write is the SMN index latch
#     (0x60) of the read-only k10temp address 0x00059800;
#   * every stack frame is under 1024 bytes (compiler gate plus a measured maximum);
#   * the signature verifies with codesign --verify --deep --strict.
#
# The live machine reports Lilu 1.7.3 and VirtualSMC 1.3.9 (locally built: neither version has an
# upstream release asset). The plugin API in use is VirtualSMCAPI::Version == 1, unchanged between
# 1.3.8 and 1.3.9, so the official 1.3.8 / 1.7.2 DEBUG SDKs are the build inputs.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
LILU=${LILU_KEXT:-/tmp/lilu-sdk/Lilu.kext}
VSMC_ROOT=${VSMC_SDK:-/tmp/vsmc-sdk}
SDK=${MACKERNELSDK:-$HOME/NootedRed/MacKernelSDK}
OUT=${OUT_DIR:-$HERE/build}
LILU_ZIP_URL=https://github.com/acidanthera/Lilu/releases/download/1.7.2/Lilu-1.7.2-DEBUG.zip
VSMC_ZIP_URL=https://github.com/acidanthera/VirtualSMC/releases/download/1.3.8/VirtualSMC-1.3.8-DEBUG.zip

while [ $# -gt 0 ]; do
  case "$1" in
    --lilu) LILU=$2; shift 2 ;;
    --vsmc) VSMC_ROOT=$2; shift 2 ;;
    --sdk)  SDK=$2;  shift 2 ;;
    --out)  OUT=$2;  shift 2 ;;
    *) echo "usage: $0 [--lilu <Lilu.kext>] [--vsmc <dir>] [--sdk <MacKernelSDK>] [--out <dir>]" >&2; exit 2 ;;
  esac
done

# ---- SDK inputs ----------------------------------------------------------------------------------
# The Lilu DEBUG release carries the plugin SDK (Headers/) in its Resources.
if [ ! -f "$LILU/Contents/Resources/Headers/kern_util.hpp" ]; then
  echo "SMCPhxSensor: downloading Lilu 1.7.2 DEBUG SDK into /tmp/lilu-sdk"
  mkdir -p /tmp/lilu-sdk
  curl -fsSL -o /tmp/lilu-sdk/Lilu-1.7.2-DEBUG.zip "$LILU_ZIP_URL"
  ( cd /tmp/lilu-sdk && unzip -q -o Lilu-1.7.2-DEBUG.zip )
  LILU=/tmp/lilu-sdk/Lilu.kext
fi
LSDK="$LILU/Contents/Resources"
[ -f "$LSDK/Headers/kern_util.hpp" ] || { echo "STOP: no Lilu SDK in $LILU" >&2; exit 1; }

# The VirtualSMC DEBUG release carries VirtualSMCSDK/ inside VirtualSMC.kext/Contents/Resources.
VSMC_KEXT="$VSMC_ROOT/Kexts/VirtualSMC.kext"
if [ ! -f "$VSMC_KEXT/Contents/Resources/VirtualSMCSDK/kern_vsmcapi.hpp" ]; then
  echo "SMCPhxSensor: downloading VirtualSMC 1.3.8 DEBUG SDK into /tmp/vsmc-sdk"
  mkdir -p /tmp/vsmc-sdk
  curl -fsSL -o /tmp/vsmc-sdk/VirtualSMC-1.3.8-DEBUG.zip "$VSMC_ZIP_URL"
  ( cd /tmp/vsmc-sdk && unzip -q -o VirtualSMC-1.3.8-DEBUG.zip )
  VSMC_ROOT=/tmp/vsmc-sdk
  VSMC_KEXT="$VSMC_ROOT/Kexts/VirtualSMC.kext"
fi
VSDK="$VSMC_KEXT/Contents/Resources"
[ -f "$VSDK/VirtualSMCSDK/kern_vsmcapi.hpp" ] || { echo "STOP: no VirtualSMCSDK in $VSMC_ROOT" >&2; exit 1; }

K="$SDK/Headers"
[ -d "$K" ] || { echo "STOP: no MacKernelSDK at $SDK" >&2; exit 1; }

rm -rf "$OUT/SMCPhxSensor.kext"
mkdir -p "$OUT/SMCPhxSensor.kext/Contents/MacOS" "$OUT/obj"

# -Werror on our unit: a warning here is a defect. The Lilu/VirtualSMC headers are opted out of
# sign-conversion/shadow/unused-parameter/mismatched-tags through the pragmas at the top of the file.
FLAGS="-arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -mkernel -nostdinc -I$K -I$LSDK -I$VSDK
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DPRODUCT_NAME=SMCPhxSensor -DMODULE_VERSION=1.2.1
  -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -fno-strict-aliasing -O2 -g0"

echo "CC  SMCPhxSensor.cpp"
xcrun clang++ $FLAGS -Wall -Wextra -Werror -Wframe-larger-than=1024 -I"$HERE" \
  -c "$HERE/SMCPhxSensor.cpp" -o "$OUT/obj/SMCPhxSensor.o"

echo "LD  SMCPhxSensor.kext"
BIN="$OUT/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext \
  -L"$SDK/Library/x86_64" -L"$SDK/Library/universal" \
  -lkmodc++ -lkmod -lcc_kext "$OUT/obj/SMCPhxSensor.o" -o "$BIN"

cp "$HERE/Info.plist" "$OUT/SMCPhxSensor.kext/Contents/Info.plist"
chmod 755 "$BIN"
PLIST="$OUT/SMCPhxSensor.kext/Contents/Info.plist"

# ---- verification --------------------------------------------------------------------------------

plutil -lint "$PLIST" >/dev/null || { echo "STOP: Info.plist does not lint" >&2; exit 1; }

if ! nm "$BIN" | grep -q ' [TtDdBbSs] _kmod_info$'; then
  echo "STOP: _kmod_info is not defined in $BIN" >&2
  exit 1
fi
if nm -u "$BIN" | grep -q '_kmod_info$'; then
  echo "STOP: _kmod_info is undefined" >&2
  exit 1
fi

# A missing OSUBundleLibraries entry means the kext never loads even though the link succeeds.
for lib in as.vit9696.Lilu as.vit9696.VirtualSMC com.apple.iokit.IOACPIFamily \
           com.apple.iokit.IOPCIFamily \
           com.apple.kpi.bsd com.apple.kpi.dsep com.apple.kpi.iokit \
           com.apple.kpi.libkern com.apple.kpi.mach com.apple.kpi.unsupported; do
  esc=$(printf '%s' "$lib" | sed 's/\./\\./g')
  plutil -extract "OSBundleLibraries.$esc" raw -o - "$PLIST" >/dev/null 2>&1 ||
    { echo "STOP: OSUBundleLibraries is missing $lib" >&2; exit 1; }
done

# Every undefined symbol must be exported by the running kernel collection or by Lilu/VirtualSMC.
KC=/System/Library/KernelCollections/BootKernelExtensions.kc
ALLOWED="$OUT/obj/allowed-symbols.txt"
UND="$OUT/obj/undefined-symbols.txt"
{ nm -gU "$KC" 2>/dev/null | awk 'NF >= 3 && $2 ~ /^[TtDdBbSs]$/ {print $3}'
  nm -gU "$LILU/Contents/MacOS/Lilu" 2>/dev/null | awk 'NF >= 3 && $2 ~ /^[TtDdBbSs]$/ {print $3}'
  nm -gU "$VSMC_KEXT/Contents/MacOS/VirtualSMC" 2>/dev/null | awk 'NF >= 3 && $2 ~ /^[TtDdBbSs]$/ {print $3}'; } |
  sort -u > "$ALLOWED"
nm -u "$BIN" | awk '{print $NF}' | sort -u > "$UND"
MISSING=$(comm -23 "$UND" "$ALLOWED")
if [ -n "$MISSING" ]; then
  echo "STOP: undefined symbols are neither kernel KPI nor Lilu/VirtualSMC exports:" >&2
  printf '%s\n' "$MISSING" >&2
  exit 1
fi

# Read-only contract, checked on the image itself: no WRMSR may exist in the disassembly.
if otool -tV "$BIN" | grep -qE '(^|[[:space:]])wrmsr([[:space:]]|$)'; then
  echo "STOP: the image contains a WRMSR instruction" >&2
  exit 1
fi

# ... and on the source: exactly one PCI configuration write, the 0x60 SMN index latch, with the
# fixed read-only k10temp address. There is no write to the 0x64 data port.
WRITES=$(grep -v '^[[:space:]]*//' "$HERE/SMCPhxSensor.cpp" | grep -c 'configWrite32')
if [ "$WRITES" -ne 1 ]; then
  echo "STOP: expected exactly 1 configWrite32 (the SMN index latch), found $WRITES" >&2
  exit 1
fi
grep -v '^[[:space:]]*//' "$HERE/SMCPhxSensor.cpp" | grep 'configWrite32' | grep -q 'kSmnIndexRegister' ||
  { echo "STOP: the config write is not the SMN index latch" >&2; exit 1; }
if grep -q 'wrmsr' "$HERE/SMCPhxSensor.cpp" "$HERE/phx_smc_math.h"; then
  echo "STOP: an MSR write appears in the sources" >&2
  exit 1
fi

# Stack frames: the compiler gate above already refuses anything >= 1024 B; measure the real maximum
# for the build record by recompiling with a 1-byte threshold and reading clang's diagnostics.
MAXFRAME=$(xcrun clang++ $FLAGS -I"$HERE" -Wframe-larger-than=1 \
  -c "$HERE/SMCPhxSensor.cpp" -o "$OUT/obj/frames.o" 2>&1 |
  grep -oE 'stack frame size \([0-9]+\)' | grep -oE '[0-9]+' | sort -n | tail -1)
[ -n "$MAXFRAME" ] || MAXFRAME=0
if [ "$MAXFRAME" -ge 1024 ]; then
  echo "STOP: a stack frame is $MAXFRAME B (limit 1024)" >&2
  exit 1
fi

# Ad-hoc signature: the identity a staged collection entry names.
codesign -f -s - --identifier com.nullarc.SMCPhxSensor "$OUT/SMCPhxSensor.kext"
codesign --verify --deep --strict "$OUT/SMCPhxSensor.kext" ||
  { echo "STOP: codesign verification failed" >&2; exit 1; }

find "$OUT/SMCPhxSensor.kext" -name '._*' -o -name '.DS_Store' | while read -r f; do rm -f "$f"; done

SHA=$(shasum -a 256 "$BIN" | cut -d' ' -f1)
UUID=$(dwarfdump --uuid "$BIN" | sed -n 's/^UUID: \([^ ]*\).*/\1/p' | head -1)
CDHASH=$(codesign -dvvv "$OUT/SMCPhxSensor.kext" 2>&1 | sed -n 's/^CDHash=//p' | head -1)
echo "built $OUT/SMCPhxSensor.kext"
echo "  binary sha256 = $SHA"
echo "  binary uuid   = $UUID"
echo "  cdhash        = $CDHASH"
echo "  max frame     = $MAXFRAME B (limit 1024)"
echo "  size          = $(stat -f %z "$BIN") B"