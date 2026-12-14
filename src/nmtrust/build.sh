#!/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#
# build.sh -- build NMTrust.kext (x86_64) as a Lilu plugin, fully offline.
#
# Usage: ./build.sh [--lilu <Lilu.kext>] [--sdk <MacKernelSDK>] [--out <dir>]
#
# Defaults:
#   --lilu /tmp/lilu-sdk/Lilu.kext        Lilu 1.7.2 DEBUG (downloaded if absent)
#   --sdk  ${MACKERNELSDK:-$HOME/NootedRed/MacKernelSDK}
#   --out  <this directory>/build
#
# Produces <out>/NMTrust.kext with Contents/{Info.plist,MacOS/NMTrust}, ad-hoc signed with
# com.nullarc.NMTrust, and verifies: _kmod_info, OSUBundleLibraries (Lilu + KPIs), plutil -lint,
# zero compiler warnings on our translation unit, and codesign --verify --deep --strict.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
LILU=${LILU_KEXT:-/tmp/lilu-sdk/Lilu.kext}
SDK=${MACKERNELSDK:-$HOME/NootedRed/MacKernelSDK}
OUT=${OUT_DIR:-$HERE/build}
LILU_ZIP_URL=https://github.com/acidanthera/Lilu/releases/download/1.7.2/Lilu-1.7.2-DEBUG.zip

while [ $# -gt 0 ]; do
  case "$1" in
    --lilu) LILU=$2; shift 2 ;;
    --sdk)  SDK=$2;  shift 2 ;;
    --out)  OUT=$2;  shift 2 ;;
    *) echo "usage: $0 [--lilu <Lilu.kext>] [--sdk <MacKernelSDK>] [--out <dir>]" >&2; exit 2 ;;
  esac
done

# The Lilu DEBUG release carries the plugin SDK (Headers/ and Library/plugin_start.cpp) in its Resources.
if [ ! -f "$LILU/Contents/Resources/Headers/plugin_start.hpp" ]; then
  echo "NMTrust: downloading Lilu 1.7.2 DEBUG SDK into /tmp/lilu-sdk"
  mkdir -p /tmp/lilu-sdk
  curl -fsSL -o /tmp/lilu-sdk/Lilu-1.7.2-DEBUG.zip "$LILU_ZIP_URL"
  ( cd /tmp/lilu-sdk && unzip -q -o Lilu-1.7.2-DEBUG.zip )
  LILU=/tmp/lilu-sdk/Lilu.kext
fi
LSDK="$LILU/Contents/Resources"
[ -f "$LSDK/Headers/plugin_start.hpp" ] || { echo "STOP: no Lilu SDK in $LILU" >&2; exit 1; }
K="$SDK/Headers"
[ -d "$K" ] || { echo "STOP: no MacKernelSDK at $SDK" >&2; exit 1; }

rm -rf "$OUT/NMTrust.kext"
mkdir -p "$OUT/NMTrust.kext/Contents/MacOS" "$OUT/obj"

# -Werror on our unit: a warning in this file is a defect, and Lilu's own warnings are opted out through the
# pragmas at the top of nmtrust.cpp. Lilu's bundled plugin_start.cpp is Apple-style template code and is compiled
# with its own sign-conversion/shadow opt-outs, as upstream's build does.
FLAGS="-arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -mkernel -nostdinc -I$K -I$LSDK
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DPRODUCT_NAME=NMTrust -DMODULE_VERSION=1.0.0
  -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 -g0"

echo "CC  nmtrust.cpp"
xcrun clang++ $FLAGS -Wall -Wextra -Werror -I"$HERE" -c "$HERE/nmtrust.cpp" -o "$OUT/obj/nmtrust.o"

echo "CC  plugin_start.cpp"
xcrun clang++ $FLAGS -Wno-sign-conversion -Wno-shadow -Wno-unused-parameter \
  -c "$LSDK/Library/plugin_start.cpp" -o "$OUT/obj/plugin_start.o"

echo "LD  NMTrust.kext"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext \
  -L"$SDK/Library/x86_64" -L"$SDK/Library/universal" \
  -lkmodc++ -lkmod -lcc_kext \
  "$OUT/obj/nmtrust.o" "$OUT/obj/plugin_start.o" \
  -o "$OUT/NMTrust.kext/Contents/MacOS/NMTrust"

cp "$HERE/Info.plist" "$OUT/NMTrust.kext/Contents/Info.plist"
chmod 755 "$OUT/NMTrust.kext/Contents/MacOS/NMTrust"

BIN="$OUT/NMTrust.kext/Contents/MacOS/NMTrust"
PLIST="$OUT/NMTrust.kext/Contents/Info.plist"

# --- verification ---------------------------------------------------------------------------------------------
plutil -lint "$PLIST" >/dev/null || { echo "STOP: Info.plist does not lint" >&2; exit 1; }

if ! nm "$BIN" | grep -q ' [TtDdBbSs] _kmod_info$'; then
  echo "STOP: _kmod_info is not defined in $BIN" >&2
  nm "$BIN" | tail -20 >&2
  exit 1
fi
if nm -u "$BIN" | grep -q '_kmod_info$'; then
  echo "STOP: _kmod_info is undefined" >&2
  exit 1
fi

# OSUBundleLibraries must name Lilu and the KPIs the image imports (a missing family entry means the kext never
# loads even though the link succeeds). Checked from the plist, then a sample of the import table.
for lib in as.vit9696.Lilu com.apple.kpi.bsd com.apple.kpi.dsep com.apple.kpi.iokit \
           com.apple.kpi.libkern com.apple.kpi.mach com.apple.kpi.unsupported; do
  esc=$(printf '%s' "$lib" | sed 's/\./\\./g')
  plutil -extract "OSBundleLibraries.$esc" raw -o - "$PLIST" >/dev/null 2>&1 ||
    { echo "STOP: OSUBundleLibraries is missing $lib" >&2; exit 1; }
done

# Every undefined symbol must be exported by the running kernel collection or by Lilu (the two libraries the
# Info.plist declares). This is measured, not assumed: the same import set a kext loader would resolve.
KC=/System/Library/KernelCollections/BootKernelExtensions.kc
LILUBIN="$LILU/Contents/MacOS/Lilu"
ALLOWED="$OUT/obj/allowed-symbols.txt"
UND="$OUT/obj/undefined-symbols.txt"
{ nm -gU "$KC" 2>/dev/null | awk 'NF >= 3 && $2 ~ /^[TtDdBbSs]$/ {print $3}'
  nm -gU "$LILUBIN" 2>/dev/null | awk 'NF >= 3 && $2 ~ /^[TtDdBbSs]$/ {print $3}'; } | sort -u > "$ALLOWED"
nm -u "$BIN" | awk '{print $NF}' | sort -u > "$UND"
MISSING=$(comm -23 "$UND" "$ALLOWED")
if [ -n "$MISSING" ]; then
  echo "STOP: undefined symbols are neither kernel KPI nor Lilu exports:" >&2
  printf '%s\n' "$MISSING" >&2
  exit 1
fi

# Ad-hoc signature, the identity the installer's collection entries name.
codesign -f -s - --identifier com.nullarc.NMTrust "$OUT/NMTrust.kext"
codesign --verify --deep --strict "$OUT/NMTrust.kext" || { echo "STOP: codesign verification failed" >&2; exit 1; }

find "$OUT/NMTrust.kext" -name '._*' -o -name '.DS_Store' | while read -r f; do rm -f "$f"; done
SHA=$(shasum -a 256 "$BIN" | cut -c1-16)
echo "built $OUT/NMTrust.kext  sha256=$SHA  size=$(stat -f %z "$BIN") B"