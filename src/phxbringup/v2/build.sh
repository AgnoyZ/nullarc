#!/bin/sh
# SPDX-License-Identifier: MIT
# build.sh — the v2 shell as a signed kext. Offline: nothing is installed, loaded or touched outside build/.
#
# Usage: ./build.sh <MacKernelSDK>
# Produces: <phxbringup>/build/v2-private/PhxBringup.kext, ad-hoc signed with the live identity
# (org.drip.PhxBringup), verified --deep --strict, and containing exactly the three files a kext may contain:
# Contents/Info.plist, Contents/MacOS/PhxBringup, Contents/_CodeSignature/CodeResources.
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
OUT="$ROOT/build/v2-private/PhxBringup.kext"
OBJ="$ROOT/build/v2-private/obj"

rm -rf "$ROOT/build/v2-private"
mkdir -p "$OUT/Contents/MacOS" "$OBJ"

# The kernel flags build34 lives by, plus the frame cap the audit (K1) checks. -fno-strict-aliasing is XNU/Linux
# kernel build hygiene, defence in depth: ip/smu13.cpp's transfer() is TBAA-clean by construction and the -O2
# test_smu13_dpm gate proves it with strict aliasing enabled.
CFLAGS="-arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -nostdinc
  -I$MKSDK/Headers -I$ROOT -I$ROOT/core -I$HERE -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os
  -fno-strict-aliasing -Wall -Wextra -Werror -Wframe-larger-than=1024 -Werror=atomic-memory-ordering
  ${EXTRA_CFLAGS:-}"
CXXFLAGS="$CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions"
if [ -n "${PHX_VCN_FW_HEADER:-}" ]; then
  CXXFLAGS="$CXXFLAGS -include $PHX_VCN_FW_HEADER"
fi
if [ -n "${PHX_BOOT_FW_HEADER:-}" ]; then
  CXXFLAGS="$CXXFLAGS -DPHX_BOOT_FW_HEADER_INCLUDED -include $PHX_BOOT_FW_HEADER"
fi

echo "CC  kmod_info.c"
clang -x c $CFLAGS -c "$HERE/kmod_info.c" -o "$OBJ/kmod_info.o"

# Pure C11 Phase 2 common modules (freestanding-compatible, zero libc/heap, <= 1024 B stack frame).
COMMON="$ROOT/../common"
for csrc in "$COMMON/phx_ctx_recovery.c" "$COMMON/phx_hw_profiles.c" "$COMMON/phx_vram_policy.c"; do
  obj="$OBJ/$(basename "$csrc" .c).o"
  echo "CC  common/$(basename "$csrc")"
  clang -x c -std=c11 $CFLAGS -I"$COMMON" -c "$csrc" -o "$obj"
done

# Every core unit, then the shell. core is compiled from its own tree so the gate sees the same objects the
# kext does (backend_iokit.cpp is the only one that includes an OS header).
CORE_SRCS=$(find "$ROOT/core/mm" "$ROOT/core/vm" "$ROOT/core/sched" "$ROOT/core/ip" "$ROOT/core/vcn" "$ROOT/core/boot" -name '*.cpp' | sort)
for src in $CORE_SRCS "$ROOT/core/backend_iokit.cpp" "$HERE/PhxBringupService.cpp" "$HERE/PhxNativeClient.cpp" \
           "$HERE/PhxDebugClient.cpp" "$HERE/PhxAccelBridge.cpp" "$HERE/PhxSurfaceShare.cpp"; do
  obj="$OBJ/$(basename "$src" .cpp).o"
  echo "CC  ${src#$ROOT/}"
  clang++ $CXXFLAGS -c "$src" -o "$obj"
done

echo "LD  PhxBringup.kext"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/x86_64" -lkmod -lcc_kext "$OBJ"/*.o \
  -o "$OUT/Contents/MacOS/PhxBringup"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"

# Ad-hoc, the identifier the live stack's tooling sees. --deep --strict must pass: a kext that does not verify is
# not a candidate for the EFI trial.
codesign -f -s - --identifier org.drip.PhxBringup "$OUT"
codesign --verify --deep --strict "$OUT"

# No Finder droppings, no per-file xattrs in the bundle.
find "$OUT" -name '._*' -o -name '.DS_Store' | while read -r f; do rm -f "$f"; done
echo "built $OUT"
