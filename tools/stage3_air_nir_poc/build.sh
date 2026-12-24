#!/bin/sh
# build.sh - build the Stage 3 Phase 0 air_nir_poc harness against an external Mesa build tree.
#
# MESA_DIR must point at a Mesa checkout that already has these static libraries built:
#
#   $MESA_DIR/build/src/compiler/nir/libnir.a
#   $MESA_DIR/build/src/compiler/libcompiler.a
#   $MESA_DIR/build/src/amd/compiler/libaco.a
#   $MESA_DIR/build/src/amd/common/libamd_common.a
#   $MESA_DIR/build/src/amd/addrlib/libaddrlib.a
#   $MESA_DIR/build/src/util/libmesa_util.a
#   $MESA_DIR/build/src/util/blake3/libblake3.a
#   $MESA_DIR/build/src/c11/impl/libmesa_util_c11.a
#
# They are all `build_by_default : false` in Mesa, so they need an explicit ninja target list. See
# docs/STAGE3-AIR-NIR-POC.md for the exact commands, the meson configuration and the link boundary.
#
# Nothing here reads or writes the live driver, the trust list, the AuxKC, EFI or NVRAM, and the resulting binary
# opens no device: it is a static link against Mesa's compiler libraries only.
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -eu

here=$(cd "$(dirname "$0")" && pwd)
MESA_DIR=${MESA_DIR:-}
MESA_BUILD=${MESA_BUILD:-}

if [ -z "$MESA_DIR" ]; then
    echo "build.sh: set MESA_DIR to the Mesa checkout (see docs/STAGE3-AIR-NIR-POC.md)" >&2
    exit 2
fi
if [ -z "$MESA_BUILD" ]; then
    MESA_BUILD="$MESA_DIR/build"
fi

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

# Include order matters: the generated headers in the build tree (nir_opcodes.h, amdgfxregs.h, u_format_gen.h)
# must win over any stale copy in the source tree.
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

# The same feature macros Mesa's own build passes. They are read by detect.h / u_endian.h / u_thread.h; a
# mismatch here changes struct layout or picks a different C11-threads shim, so they are copied verbatim from
# `ninja -t commands` rather than guessed.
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

# -force_load keeps every ACO object: aco_compile_shader() is reached through a function pointer table the
# linker cannot see, and a partial link would drop the instruction-selection objects and fail at runtime.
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

# Link each harness into a private temp dir and publish it with an atomic rename so concurrent
# offline suites executing the shared binaries never see a truncated/partially written image.
TMP_DIR=$(mktemp -d "$here/.stage3_build.XXXXXX") || exit 2
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM

# -Wall -Wextra -Werror on this harness's own code, with the four suppressions Mesa's own build uses for its
# headers (they are not -Werror-clean when included from a translation unit outside libnir).
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable \
    $INCLUDES $DEFINES \
    "$here/air_nir_poc.c" -o "$TMP_DIR/air_nir_poc" $LIBS
mv -f "$TMP_DIR/air_nir_poc" "$here/air_nir_poc"

echo "build.sh: built $here/air_nir_poc"

# Stage 3 Phase 1: the AIR -> NIR -> ACO front end, its compiler half, and the fixture harness. Same Mesa
# libraries, same link boundary, same -Werror discipline. The two new translation units are compiled with the
# same suppressions because they include Mesa's NIR headers from outside Mesa's own build.
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable -Wno-sign-compare \
    $INCLUDES $DEFINES \
    "$here/air_nir_frontend.c" "$here/air_nir_compiler.c" "$here/air_nir_phase1.c" \
    -o "$TMP_DIR/air_nir_phase1" $LIBS
mv -f "$TMP_DIR/air_nir_phase1" "$here/air_nir_phase1"

echo "build.sh: built $here/air_nir_phase1"

# Stage 3 Phase 2: the real AIR cache coverage scanner. Same Mesa libraries, same link boundary, same -Werror
# discipline; it opens no device and never writes to the cache it reads.
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
    -Wno-unused-but-set-variable -Wno-sign-compare \
    $INCLUDES $DEFINES \
    "$here/air_nir_frontend.c" "$here/air_nir_compiler.c" "$here/air_nir_scan.c" \
    -o "$TMP_DIR/air_nir_scan" $LIBS
mv -f "$TMP_DIR/air_nir_scan" "$here/air_nir_scan"

echo "build.sh: built $here/air_nir_scan"

# Stage 3 Phase 2: the same-process SPIR-V -> NIR -> ACO baseline (deliverable B). It adds libvtn.a to the link,
# which is the SPIR-V front end only: no RADV driver object, no Vulkan loader, no IOKit.
if [ -f "$B/src/compiler/spirv/libvtn.a" ]; then
    # shellcheck disable=SC2086
    $CC -std=c11 -O1 -g -Wall -Wextra -Werror \
        -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-variable \
        -Wno-unused-but-set-variable -Wno-sign-compare \
        $INCLUDES $DEFINES -I$MESA_DIR/src/compiler/spirv \
        "$here/air_nir_frontend.c" "$here/air_nir_compiler.c" "$here/air_nir_spv_bench.c" \
        -o "$TMP_DIR/air_nir_spv_bench" \
        $B/src/compiler/spirv/libvtn.a $LIBS
    mv -f "$TMP_DIR/air_nir_spv_bench" "$here/air_nir_spv_bench"
    echo "build.sh: built $here/air_nir_spv_bench"
else
    echo "build.sh: $B/src/compiler/spirv/libvtn.a is absent; skipped air_nir_spv_bench" >&2
fi

# That is the whole build. air_nir_spv_bench (above) is the Phase 2 SPIR-V baseline: it links libvtn.a, the
# SPIR-V front end only -- no RADV driver object, no Vulkan loader, no IOKit -- and runs spirv_to_nir() followed
# by a hand-written RADV-ordered lowering chain and the same aco_compile_shader. What it deliberately does not
# reproduce (radv_nir_lower_descriptors, radv_optimize_nir) and why are recorded in
# docs/STAGE3-AIR-NIR-PHASE2.md §4.2; the omissions can only make the SPIR-V path longer, never shorter.
