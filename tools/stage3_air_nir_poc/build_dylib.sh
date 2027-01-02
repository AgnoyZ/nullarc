#!/bin/sh
# build_dylib.sh - build the Stage 3 Phase 5 standalone AIR -> NIR -> ACO compiler dylib.
#
# Links the host-only AIR front end (air_nir_frontend.c) and the NIR -> ACO compiler half (air_nir_compiler.c)
# plus the narrow C ABI shim (air_nir_dylib.c) against the external Mesa static libraries in MESA_DIR/MESA_BUILD.
# The output is libnullarc_air_nir.dylib, exporting ONLY the six narrow ABI symbols from
# src/nmplugin/nvmtl_air_nir_abi.h (3 Compute ABI v1 + 3 Graphics ABI v2):
#
#   _nullarc_air_nir_abi_version
#   _nullarc_air_nir_compile
#   _nullarc_air_nir_result_free
#   _nullarc_air_nir_graphics_abi_version
#   _nullarc_air_nir_compile_graphics
#   _nullarc_air_nir_free_graphics_result
#
# -fvisibility=hidden plus an explicit export list keep every Mesa/NIR/ACO symbol local, so the dylib's only
# dependencies are the system C++/C/zlib runtime (no LLVM, no RADV, no IOKit, no Vulkan, no Metal).
#
# Usage: MESA_DIR=<checkout> MESA_BUILD=<build dir> sh tools/stage3_air_nir_poc/build_dylib.sh [output.dylib]
# Nothing here opens a device, reads or writes a live system path, or touches any kext/bundle.
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -eu

here=$(cd "$(dirname "$0")" && pwd)
MESA_DIR=${MESA_DIR:-}
MESA_BUILD=${MESA_BUILD:-}
OUT=${1:-"$here/libnullarc_air_nir.dylib"}

if [ -z "$MESA_DIR" ]; then
    echo "build_dylib.sh: set MESA_DIR to the Mesa checkout (see docs/STAGE3-AIR-NIR-POC.md)" >&2
    exit 2
fi
if [ -z "$MESA_BUILD" ]; then
    MESA_BUILD="$MESA_DIR/build"
fi

B="$MESA_BUILD"
CC=${CC:-cc}
SANITIZER=${SANITIZER:-}

for lib in \
    "$B/src/compiler/nir/libnir.a" \
    "$B/src/compiler/libcompiler.a" \
    "$B/src/amd/compiler/libaco.a" \
    "$B/src/amd/common/libamd_common.a" \
    "$B/src/amd/addrlib/libaddrlib.a" \
    "$B/src/util/libmesa_util.a" \
    "$B/src/util/blake3/libblake3.a" \
    "$B/src/c11/impl/libmesa_util_c11.a"
do
    if [ ! -f "$lib" ]; then
        echo "build_dylib.sh: missing $lib" >&2
        echo "build_dylib.sh: build it first, e.g. ninja -C $MESA_BUILD src/compiler/nir/libnir.a ..." >&2
        exit 2
    fi
done

# Include order matches tools/stage3_air_nir_poc/build.sh: generated build-tree headers win over source copies.
INCLUDES="
-I$B/src/amd/compiler
-I$B/src/amd/common
-I$B/src/compiler
-I$B/src/compiler/nir
-I$B/src/util
-I$B/src/util/format
-I$B/src
-I$B
-I$MESA_DIR/include
-I$MESA_DIR/include/darwin
-I$MESA_DIR/src
-I$MESA_DIR/src/amd
-I$MESA_DIR/src/amd/compiler
-I$MESA_DIR/src/amd/common
-I$MESA_DIR/src/amd/common/nir
-I$MESA_DIR/src/compiler
-I$MESA_DIR/src/compiler/nir
-I$MESA_DIR/src/util
-I$MESA_DIR/src/util/format
-I$here/../../src/nmplugin
"

# The same feature macros Mesa's own build passes (copied verbatim from build.sh and `ninja -t commands`).
DEFINES="
-DNDEBUG
-DHAVE_OPENGL=0 -DHAVE_OPENGL_ES_1=0 -DHAVE_OPENGL_ES_2=0
-DMESA_SYSTEM_HAS_KMS_DRM=0 -DBUILDING_MESA
-DAMD_LLVM_AVAILABLE=0 -DDRAW_LLVM_AVAILABLE=0 -DGALLIVM_USE_ORCJIT=0
-DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DHAVE_POSIX_MEMALIGN -DHAVE_FMEMOPEN
-DHAVE_STRTOF -DHAVE_STRTOD_L -DHAVE_DLFCN_H -DHAVE_DLADDR -DHAVE_ZLIB -DHAVE_COMPRESSION
-DHAVE_MKOSTEMP -DHAVE_FLOCK -DHAVE_SYS_SHM_H -DHAVE_SYS_SYSCTL_H -DHAVE_SYSCONF -DHAVE_POLL_H
-DHAVE___BUILTIN_BSWAP32 -DHAVE___BUILTIN_BSWAP64 -DHAVE___BUILTIN_CLZ -DHAVE___BUILTIN_CLZLL
-DHAVE___BUILTIN_CTZ -DHAVE___BUILTIN_EXPECT -DHAVE___BUILTIN_FFS -DHAVE___BUILTIN_FFSLL
-DHAVE___BUILTIN_POPCOUNT -DHAVE___BUILTIN_POPCOUNTLL -DHAVE___BUILTIN_UNREACHABLE
-DHAVE___BUILTIN_TYPES_COMPATIBLE_P -DHAVE___BUILTIN_ADD_OVERFLOW -DHAVE_UINT128
-DHAVE_FUNC_ATTRIBUTE_CONST -DHAVE_FUNC_ATTRIBUTE_FLATTEN -DHAVE_FUNC_ATTRIBUTE_MALLOC
-DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_UNUSED -DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT
-DHAVE_FUNC_ATTRIBUTE_WEAK -DHAVE_FUNC_ATTRIBUTE_FORMAT -DHAVE_FUNC_ATTRIBUTE_PACKED
-DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL -DHAVE_FUNC_ATTRIBUTE_NORETURN -DHAVE_FUNC_ATTRIBUTE_COLD
-DHAVE_FUNC_ATTRIBUTE_VISIBILITY -DUSE_GCC_ATOMIC_BUILTINS
"

# -force_load keeps every ACO object (aco_compile_shader is reached through a function-pointer table).
LIBS="
-Wl,-force_load,$B/src/amd/compiler/libaco.a
$B/src/amd/common/libamd_common.a
$B/src/compiler/nir/libnir.a
$B/src/compiler/libcompiler.a
$B/src/util/libmesa_util.a
$B/src/util/blake3/libblake3.a
$B/src/c11/impl/libmesa_util_c11.a
$B/src/amd/addrlib/libaddrlib.a
-lc++ -lm -lpthread -lz
"

# The narrow export list: exact 3 Compute ABI v1 + 3 Graphics ABI v2 symbols with Mach-O leading underscore.
# Build into a private temp dir in the destination directory and publish with an atomic rename so
# concurrent offline suites rebuilding this shared dylib never observe a truncated/partial file.
OUT_DIR=$(dirname "$OUT")
mkdir -p "$OUT_DIR"
TMP_DIR=$(mktemp -d "$OUT_DIR/.nullarc_air_nir_build.XXXXXX") || exit 2
TMP_OUT="$TMP_DIR/libnullarc_air_nir.dylib"
EXPORTS=$(mktemp "${TMPDIR:-/tmp}/nullarc_air_nir_exports.XXXXXX") || exit 2
trap 'rm -rf "$TMP_DIR"; rm -f "$EXPORTS"' EXIT INT TERM
cat > "$EXPORTS" <<'EOF'
_nullarc_air_nir_abi_version
_nullarc_air_nir_compile
_nullarc_air_nir_result_free
_nullarc_air_nir_graphics_abi_version
_nullarc_air_nir_compile_graphics
_nullarc_air_nir_free_graphics_result
EOF

# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -dynamiclib -fvisibility=hidden \
    -install_name @rpath/libnullarc_air_nir.dylib \
    -Wl,-exported_symbols_list,"$EXPORTS" \
    -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable -Wno-sign-compare \
    $INCLUDES $DEFINES $SANITIZER \
    "$here/air_nir_frontend.c" "$here/air_nir_compiler.c" "$here/air_nir_dylib.c" \
    -o "$TMP_OUT" $LIBS

mv -f "$TMP_OUT" "$OUT"
echo "build_dylib.sh: built $OUT"
