#!/bin/bash
#
# vp9_broker_diag.sh — build and run tools/vcn/vp9_broker_diag.mm.
#
# Read-only: the helper dlopens the live libphxvcnvt.dylib and registers decoders only inside
# its own process.  It never changes /Library, the kext, NVRAM or any system state.
#
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${VP9_BROKER_DIAG_BIN:-$ROOT/build/vp9_broker_diag}"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
mkdir -p "$(dirname "$BIN")"
xcrun clang++ -std=c++17 -ObjC++ -fobjc-arc -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" -mmacosx-version-min=13.0 \
    "$HERE/vp9_broker_diag.mm" -o "$BIN" \
    -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    -framework AVFoundation
exec "$BIN" "$@"
