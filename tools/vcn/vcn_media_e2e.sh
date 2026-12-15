#!/bin/bash
#
# vcn_media_e2e.sh — build and run the VCN 4.0.2 Real Media / AVFoundation + VideoToolbox probe.
#
# Default mode is --dry-run: compiles the Objective-C++ probe against the local macOS SDK and
# runs pure CPU/offline checks (synthetic H.264/HEVC/VP9/AV1 bitstreams, format descriptions and
# 58 MiB vs 128 MiB coherent-arena budget math). It never creates a VT session, never touches
# IOKit and never uses the GPU/VCN.
#
# Stage 2 hardware run:
#   tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128
# (requires the installed NullArc stack with debug.phx_vcn_vt=1 and the VCN user client).
#
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${VCN_MEDIA_PROBE_BIN:-$ROOT/build/vcn_media_probe}"
SRC="$HERE/vcn_media_probe.mm"

MODE="dry-run"
PROBE_ARGS=()
NO_BUILD=0
while [ $# -gt 0 ]; do
    case "$1" in
        --live) MODE="live"; PROBE_ARGS+=("$1"); shift ;;
        --dry-run) MODE="dry-run"; PROBE_ARGS+=("$1"); shift ;;
        --no-build) NO_BUILD=1; shift ;;
        --help|-h)
            echo "Usage: $0 [--dry-run|--live] [--no-build] [probe options...]"
            echo "  Default and --dry-run are strictly offline CPU checks."
            echo "  All other options are forwarded to vcn_media_probe (try --help after --no-build? see source)."
            exit 0
            ;;
        *) PROBE_ARGS+=("$1"); shift ;;
    esac
done

if [ "$NO_BUILD" -eq 0 ] || [ ! -x "$BIN" ]; then
    SDK="$(xcrun --sdk macosx --show-sdk-path)"
    mkdir -p "$(dirname "$BIN")"
    echo "[build] $SRC -> $BIN (sdk=$SDK)" >&2
    xcrun clang++ -std=c++17 -ObjC++ -fobjc-arc -O2 -Wall -Wextra \
        -isysroot "$SDK" -mmacosx-version-min=13.0 \
        -I"$ROOT/src" -I"$ROOT/src/phxbringup" -I"$ROOT/src/amd" -I"$ROOT/src/uapi" \
        "$SRC" -o "$BIN" \
        -framework AVFoundation -framework VideoToolbox -framework CoreMedia \
        -framework CoreVideo -framework CoreFoundation -framework Foundation -framework IOKit
fi

if [ "$MODE" = "dry-run" ]; then
    # Dry-run must not inherit a live gate; the probe also never opens VT/IOKit on this path.
    env -u NVMTL_VCNVT -u NVMTL_VCN_VT -u NMXVT -u PHXVCNVT_REAL \
        "$BIN" "${PROBE_ARGS[@]}"
else
    # Only seed the canonical gate when the caller set no explicit gate variable.
    if [ -z "${NVMTL_VCNVT+x}" ] && [ -z "${NVMTL_VCN_VT+x}" ] && \
       [ -z "${NMXVT+x}" ] && [ -z "${PHXVCNVT_REAL+x}" ]; then
        export NVMTL_VCNVT=1
        export NVMTL_VCN_VT=1
    fi
    "$BIN" "${PROBE_ARGS[@]}"
fi
