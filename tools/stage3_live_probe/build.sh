#!/bin/sh
# build.sh - build the Stage 3 Phase 4A live probe against the external Mesa tree.
#
# The probe is the one Stage 3 binary that links IOKit, because its --live half submits on the 780M through
# PhxBringup. It lives outside tools/stage3_air_nir_poc on purpose: that directory is the host-only boundary and
# its tests forbid IOKit there. The AIR front end and compiler are still the exact same two translation units.
#
# MESA_DIR must point at the Mesa checkout; MESA_BUILD defaults to $MESA_DIR/build. Both builds' static libraries
# are build_by_default:false in Mesa, so they must already exist (see docs/STAGE3-AIR-NIR-POC.md §2).
#
# Usage: build.sh [OUTPUT_BINARY]
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
MESA_DIR=${MESA_DIR:-}
MESA_BUILD=${MESA_BUILD:-}

if [ -z "$MESA_DIR" ]; then
    echo "build.sh: set MESA_DIR to the Mesa checkout (see docs/STAGE3-AIR-NIR-POC.md)" >&2
    exit 2
fi
if [ -z "$MESA_BUILD" ]; then
    MESA_BUILD="$MESA_DIR/build"
fi

OUT=${1:-"$root/build/tools/air_nir_live_probe"}
B="$MESA_BUILD"
CC=${CC:-cc}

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
        echo "build.sh: missing $lib" >&2
        echo "build.sh: build it first, e.g. ninja -C $MESA_BUILD src/compiler/nir/libnir.a ..." >&2
        exit 2
    fi
done

# The same include order, feature macros and link order tools/stage3_air_nir_poc/build.sh uses, so the AIR front
# end and compiler are compiled with the exact flags their host-only tests measured.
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
"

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

OBJDIR=$(dirname "$OUT")/air_nir_live_probe_objs
mkdir -p "$OBJDIR"

# The AIR front end and compiler: Mesa headers, the same suppressions the host-only harness uses.
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable -Wno-sign-compare \
    $INCLUDES $DEFINES \
    -c "$root/tools/stage3_air_nir_poc/air_nir_frontend.c" -o "$OBJDIR/air_nir_frontend.o"
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable -Wno-sign-compare \
    $INCLUDES $DEFINES \
    -c "$root/tools/stage3_air_nir_poc/air_nir_compiler.c" -o "$OBJDIR/air_nir_compiler.o"

# The PM4 encoder and the pure-C PhxBringup transport. No Mesa headers, no Mesa feature macros.
$CC -std=c11 -O2 -Wall -Wextra -Werror -I"$root/src/nmplugin" \
    -c "$root/src/nmplugin/nvmtl_pm4_compute.c" -o "$OBJDIR/nvmtl_pm4_compute.o"
$CC -std=c11 -O2 -Wall -Wextra -Werror -I"$root/src/nmplugin" \
    -c "$root/src/nmplugin/nvmtl_pm4_phxn_c.c" -o "$OBJDIR/nvmtl_pm4_phxn_c.o"

# The probe itself: host C, no Mesa headers. -ffp-contract=off keeps the CPU reference's float adds separate
# from any multiply so it matches the shader's independent fadd instructions.
$CC -std=c11 -O2 -g -ffp-contract=off -Wall -Wextra -Werror \
    -I"$root/tools/stage3_air_nir_poc" -I"$root/src/nmplugin" \
    -c "$here/air_nir_live_probe.c" -o "$OBJDIR/air_nir_live_probe.o"

# shellcheck disable=SC2086
$CC "$OBJDIR/air_nir_live_probe.o" "$OBJDIR/air_nir_frontend.o" "$OBJDIR/air_nir_compiler.o" \
    "$OBJDIR/nvmtl_pm4_compute.o" "$OBJDIR/nvmtl_pm4_phxn_c.o" \
    -framework IOKit -framework CoreFoundation \
    $LIBS -o "$OUT"

echo "build.sh: built $OUT"
