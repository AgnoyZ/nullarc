#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Item 317/318 standalone AIR cold/warm byte-to-text gateway build/link target.
# Compiles the gateway and the original pure-C semantic decoder into an
# isolated versioned dylib exporting only the nullarc_air_gateway_* C ABI.
# No runtime/device/LLVM/Vulkan/IOKit dependency and no external tool fallback.
#
# Usage: sh tools/item317_air_cache_gateway/build_gateway.sh [output.dylib]
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
OUT=${1:-"$root/build/item317/libnullarc_air_gateway.dylib"}
CC=${CC:-cc}

OUT_DIR=$(dirname "$OUT")
mkdir -p "$OUT_DIR"
TMP_DIR=$(mktemp -d "$OUT_DIR/.item317_gateway_build.XXXXXX") || exit 2
EXPORTS="$TMP_DIR/exports.txt"
TMP_OUT="$TMP_DIR/libnullarc_air_gateway.dylib"
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM

cat > "$EXPORTS" <<'EOF'
_nullarc_air_gateway_abi_version
_nullarc_air_gateway_status_str
_nullarc_air_gateway_guard_reason_str
_nullarc_air_gateway_cache_lookup_str
_nullarc_air_gateway_cache_store_str
_nullarc_air_gateway_cache_reason_str
_nullarc_air_gateway_bytes_to_text
_nullarc_air_gateway_bytes_to_text_auto
_nullarc_air_gateway_free
_nullarc_air_gateway_cache_key
_nullarc_air_gateway_cache_key_auto
EOF

CFLAGS_COMMON="-std=c11 -Wall -Wextra -Werror -O2 -fvisibility=hidden -I$root/src/nmplugin"
# shellcheck disable=SC2086
$CC $CFLAGS_COMMON -c "$root/src/nmplugin/nvmtl_air_gateway.c" -o "$TMP_DIR/gateway.o"
# shellcheck disable=SC2086
$CC $CFLAGS_COMMON -c "$root/src/nmplugin/nvmtl_air_decode.c" -o "$TMP_DIR/decoder.o"

$CC -dynamiclib -install_name @rpath/libnullarc_air_gateway.dylib \
    -current_version 1.0 -compatibility_version 1.0 \
    -Wl,-exported_symbols_list,"$EXPORTS" \
    -o "$TMP_OUT" "$TMP_DIR/gateway.o" "$TMP_DIR/decoder.o"

mv -f "$TMP_OUT" "$OUT"
echo "build_gateway.sh: built $OUT"
