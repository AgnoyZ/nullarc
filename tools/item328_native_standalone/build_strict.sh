#!/bin/sh
# NullArc Item 328 - dedicated strict native standalone artifact build.
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Builds the production Objective-C umbrella (NVMTLDevice.m) and the full
# production native backend object set from src/nmplugin/build.sh into an
# independent strict Mach-O bundle with tools/item328_native_standalone/
# strict_config.h force-included (NVMTL_NATIVE_STANDALONE=1).
#
# The strict artifact has no metal2vulkan translator, Vulkan/Turnip ICD/NVK
# loader, air-opt subprocess or libLLVM/GPUCompiler loader edges compiled in.
# It is built from production sources only; no stubs, renamed libraries, static
# bundling or legacy fallback are used.
#
# Usage:
#   sh tools/item328_native_standalone/build_strict.sh [Vulkan-Headers include dir] [output dir]
# Env:
#   VULKAN_HEADERS / VULKAN_HEADERS_INCLUDE  fallback include directory
#   ITEM328_OUT                              fallback output directory
#   MESA_DIR / MESA_BUILD                    optional: also build the production
#                                            libnullarc_air_nir.dylib via the
#                                            existing tools/stage3_air_nir_poc/build_dylib.sh
#   CC                                       compiler command (default: xcrun clang)
#
# This script is CPU-only: it compiles and links only. It never runs a GPU,
# opens IOKit, installs anything or writes outside the output directory.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)

VK=${1:-${VULKAN_HEADERS:-${VULKAN_HEADERS_INCLUDE:-${HOME}/gpu/Vulkan-Headers/include}}}
OUT=${2:-${ITEM328_OUT:-"$root/build/item328_native_standalone"}}
CC=${CC:-xcrun clang}

if [ ! -r "$VK/vulkan/vulkan_core.h" ]; then
    echo "build_strict.sh: Vulkan headers not found at $VK (set VULKAN_HEADERS)" >&2
    exit 2
fi
if [ ! -r "$here/strict_config.h" ]; then
    echo "build_strict.sh: missing $here/strict_config.h" >&2
    exit 2
fi

mkdir -p "$OUT"
TMP=$(mktemp -d "$OUT/.item328_strict_build.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT INT TERM

SRC="$root/src/nmplugin"
MANIFEST="$TMP/manifest.tsv"
printf 'kind\tname\torigin\tsha256\tsource_sha256\n' > "$MANIFEST"

hash_file() {
    shasum -a 256 "$1" | awk '{print $1}'
}

display_src() {
    case "$1" in
        ../*) printf 'src/%s' "${1#../}" ;;
        *)    printf 'src/nmplugin/%s' "$1" ;;
    esac
}

record_object() {
    # $1 = object path, $2 = repo-relative source path
    src_abs="$root/$2"
    printf 'object\t%s\t%s\t%s\t%s\n' "$(basename "$1")" "$2" \
        "$(hash_file "$1")" "$(hash_file "$src_abs")" >> "$MANIFEST"
}

compile_c() {
    # $1 = source path relative to src/nmplugin, $2 = extra include flags
    rel=$1
    extra=$2
    obj="$TMP/$(basename "$rel" .c).o"
    # shellcheck disable=SC2086
    $CC -std=c11 -arch x86_64 -Wall -Wextra -Werror -O1 \
        -I"$SRC" -I"$root/src" $extra \
        -DNVMTL_NATIVE_STANDALONE=1 -include "$here/strict_config.h" \
        -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL \
        -DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL -DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL \
        -c "$SRC/$rel" -o "$obj"
    record_object "$obj" "$(display_src "$rel")"
    OBJECTS="$OBJECTS $obj"
}
compile_cpp() {
    rel=$1
    obj="$TMP/$(basename "$rel" .cpp).o"
    $CC -arch x86_64 -std=c++17 -O1 -fno-rtti -fno-exceptions \
        -c "$SRC/$rel" -o "$obj"
    record_object "$obj" "$(display_src "$rel")"
    OBJECTS="$OBJECTS $obj"
}

OBJECTS=""

# The three non-C glue translation units exactly as in src/nmplugin/build.sh.
compile_c "nvmtl_surf_share.c" ""
compile_cpp "../uapi/phx_surf_share_client.cpp"
compile_cpp "../uapi/phx_surf_share_c.cpp"
compile_c "../common/phx_ctx_recovery.c" ""

# Full production native backend TU list, mirrored from src/nmplugin/build.sh.
for u in \
    nvmtl_ws_hotpath nvmtl_res2_guard nvmtl_native_telemetry nvmtl_present_drawable_pool \
    nvmtl_pm4_compute nvmtl_pm4_gfx11_tex nvmtl_pm4_gfx11_blit nvmtl_pm4_gfx11_render \
    nvmtl_pm4_gfx11_render_ext nvmtl_native_present_iosurface nvmtl_radv_binary \
    nvmtl_native_compute nvmtl_native_compute_p3 nvmtl_native_runtime nvmtl_native_async \
    nvmtl_pm4_phxn_c nvmtl_air_nir_loader nvmtl_air_nir_isa_cache nvmtl_native_isa_cache \
    nvmtl_air_nir_gfx_layout nvmtl_air_nir_fc_encode nvmtl_air_decode nvmtl_air_gateway \
    nvmtl_air_loader_strict nvmtl_air_strict_compile nvmtl_air_compute_capture \
    nvmtl_air_render_capture nvmtl_g2_pipeline_shape nvmtl_g2_backend_ops \
    nvmtl_g2_runtime_adapter nvmtl_g2_shape_fb_map nvmtl_native_iosurface_vmidb \
    nvmtl_native_render_g1_plan nvmtl_native_render_g1_exec nvmtl_native_render_g1_shadow \
    nvmtl_native_render_g1_runtime nvmtl_native_render_shadow_diff nvmtl_native_render_g2 \
    nvmtl_native_render_g2_runtime nvmtl_native_render_multipass nvmtl_native_scratch \
    nvmtl_native_heap nvmtl_native_sync nvmtl_native_device nvmtl_native_cmdsched \
    nvmtl_native_blit nvmtl_native_icb nvmtl_native_query nvmtl_native_core_runtime \
    nvmtl_native_argbuf nvmtl_native_funcconst nvmtl_native_metal_bus \
    nvmtl_native_metal_bus_objc nvmtl_native_phx_transport; do
    compile_c "$u.c" ""
done

# Production Objective-C umbrella, compiled with the dedicated strict config.
DEV_OBJ="$TMP/NVMTLDevice.o"
$CC -arch x86_64 -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation \
    -I"$VK" -I"$SRC" -I"$root/src" \
    -DNVMTL_NATIVE_STANDALONE=1 -include "$here/strict_config.h" \
    -c "$SRC/NVMTLDevice.m" -o "$DEV_OBJ"
record_object "$DEV_OBJ" "src/nmplugin/NVMTLDevice.m"

OUTBIN="$TMP/NVMTLDriver.strict"
# shellcheck disable=SC2086
$CC -arch x86_64 -bundle -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation \
    -o "$OUTBIN" "$DEV_OBJ" $OBJECTS \
    -framework CoreFoundation -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lc++

printf 'artifact\t%s\t%s\t%s\t-\n' "NVMTLDriver.strict" "production-objc+native-bundle" \
    "$(hash_file "$OUTBIN")" >> "$MANIFEST"

# Optional production native backend dylib (Mesa NIR/ACO static archives).
if [ -n "${MESA_DIR:-}" ]; then
    MESA_BUILD_ABS=${MESA_BUILD:-$MESA_DIR/build}
    NATIVE_OUT="$TMP/libnullarc_air_nir.dylib"
    MESA_DIR="$MESA_DIR" MESA_BUILD="$MESA_BUILD_ABS" \
        sh "$root/tools/stage3_air_nir_poc/build_dylib.sh" "$NATIVE_OUT"
    printf 'artifact\t%s\t%s\t%s\t-\n' "libnullarc_air_nir.dylib" \
        "tools/stage3_air_nir_poc/build_dylib.sh" "$(hash_file "$NATIVE_OUT")" >> "$MANIFEST"
    for lib in \
        src/compiler/nir/libnir.a \
        src/compiler/libcompiler.a \
        src/amd/compiler/libaco.a \
        src/amd/common/libamd_common.a \
        src/amd/addrlib/libaddrlib.a \
        src/util/libmesa_util.a \
        src/util/blake3/libblake3.a \
        src/c11/impl/libmesa_util_c11.a; do
        if [ -f "$MESA_BUILD_ABS/$lib" ]; then
            printf 'archive\t%s\tmesa-build/%s\t%s\t-\n' "$(basename "$lib")" \
                "$lib" "$(hash_file "$MESA_BUILD_ABS/$lib")" >> "$MANIFEST"
        fi
    done
fi

# Publish atomically into the dedicated output directory.
rm -rf "$OUT/objects"
mkdir -p "$OUT/objects"
for o in "$DEV_OBJ" $OBJECTS; do
    mv "$o" "$OUT/objects/$(basename "$o")"
done
mv -f "$OUTBIN" "$OUT/NVMTLDriver.strict"
if [ -f "$TMP/libnullarc_air_nir.dylib" ]; then
    mv -f "$TMP/libnullarc_air_nir.dylib" "$OUT/libnullarc_air_nir.dylib"
fi
mv -f "$MANIFEST" "$OUT/manifest.tsv"
echo "build_strict.sh: built $OUT/NVMTLDriver.strict"
if [ -f "$OUT/libnullarc_air_nir.dylib" ]; then
    echo "build_strict.sh: built $OUT/libnullarc_air_nir.dylib (native backend)"
fi
