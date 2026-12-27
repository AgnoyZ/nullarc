#!/bin/sh
# NullArc Item 338 (stage 3I) - independent production image build.
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Builds the independent production NVMTLDriver.frontend bundle from the
# production Objective-C umbrella (NVMTLDevice.m), the stage 3I frontend
# adapter + strict ObjC bridge, stage 3H integration, 3D/3E/3F/3G and the
# full production native backend object set with the Item 328 strict config
# (item328/286) plus NVMTL_NATIVE_FRONTEND=1.
#
# This image is NOT the shipped NVMTLDriver.bundle and is not deployed. It
# exists to audit symbol ownership and execute the strict ObjC frontend path
# offline with injected test transport/completion events. No GPU, IOKit device
# open, install, deployment or real submission is performed.
#
# Usage: sh tools/item338_native_frontend/build_image.sh [Vulkan-Headers include] [output dir]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
VK=${1:-${VULKAN_HEADERS:-${VULKAN_HEADERS_INCLUDE:-${HOME}/gpu/Vulkan-Headers/include}}}
OUT=${2:-${ITEM338_OUT:-"$root/build/item338_native_frontend"}}
CC=${CC:-xcrun clang}
if [ "${ITEM338_SANITIZE:-0}" = "1" ]; then
    SANFLAGS="-g -fsanitize=address,undefined -fno-sanitize-recover=all"
else
    SANFLAGS=""
fi

STRICT_DIR="$root/tools/item328_native_standalone"
if [ ! -r "$VK/vulkan/vulkan_core.h" ]; then
    echo "build_image.sh: Vulkan headers not found at $VK (set VULKAN_HEADERS)" >&2
    exit 2
fi
if [ ! -r "$STRICT_DIR/strict_config.h" ]; then
    echo "MISSING PREREQUISITE item328/286: tools/item328_native_standalone/strict_config.h absent" >&2
    exit 2
fi
if [ ! -r "$root/src/native/integration/nullarc_native_integration.c" ]; then
    echo "MISSING PREREQUISITE item337/292: src/native/integration absent" >&2
    exit 2
fi
if [ ! -r "$root/src/native/runtime/nvmtl_n3d_runtime.c" ] || \
   [ ! -r "$root/src/native/resources/nullarc_native_resources.c" ] || \
   [ ! -r "$root/src/native/plan/nvmtl_native_plan.c" ] || \
   [ ! -r "$root/src/native/sync/nullarc_native_sync.c" ]; then
    echo "MISSING PREREQUISITE 3D/3E/3F/3G native layers absent" >&2
    exit 2
fi

mkdir -p "$OUT"
TMP=$(mktemp -d "$OUT/.item338_image_build.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT INT TERM

SRC="$root/src/nmplugin"
MANIFEST="$TMP/manifest.tsv"
printf 'kind\tname\torigin\tsha256\tsource_sha256\n' > "$MANIFEST"
hash_file() { shasum -a 256 "$1" | awk '{print $1}'; }
record_object() {
    printf 'object\t%s\t%s\t%s\t%s\n' "$(basename "$1")" "$2" \
        "$(hash_file "$1")" "$(hash_file "$root/$2")" >> "$MANIFEST"
}
OBJECTS=""
compile_c() {
    rel=$1
    inc=$2
    macro=${3:-}
    obj="$TMP/$(basename "$rel" .c).o"
    # shellcheck disable=SC2086
    $CC -std=c11 -arch x86_64 -Wall -Wextra -Werror -O1 $SANFLAGS \
        -I"$SRC" -I"$root/src" -I"$root/src/native/frontend" \
        -I"$root/src/native/integration" -I"$root/src/native/plan" \
        -I"$root/src/native/resources" -I"$root/src/native/runtime" \
        -I"$root/src/native/sync" $inc \
        -DNVMTL_NATIVE_STANDALONE=1 -include "$STRICT_DIR/strict_config.h" $macro \
        -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL \
        -DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL -DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL \
        -c "$root/$rel" -o "$obj"
    record_object "$obj" "$rel"
    OBJECTS="$OBJECTS $obj"
}
compile_cpp() {
    rel=$1
    obj="$TMP/$(basename "$rel" .cpp).o"
    $CC -arch x86_64 -std=c++17 -O1 $SANFLAGS -fno-rtti -fno-exceptions -c "$root/$rel" -o "$obj"
    record_object "$obj" "$rel"
    OBJECTS="$OBJECTS $obj"
}

compile_c src/nmplugin/nvmtl_surf_share.c ""
compile_cpp src/uapi/phx_surf_share_client.cpp
compile_cpp src/uapi/phx_surf_share_c.cpp
compile_c src/common/phx_ctx_recovery.c ""

# Full production native backend TU list mirrored from src/nmplugin/build.sh.
for u in nvmtl_ws_hotpath nvmtl_res2_guard nvmtl_native_telemetry nvmtl_present_drawable_pool \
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
    compile_c "src/nmplugin/$u.c" ""
done

# Stage 3D/3E/3F/3G + 3H integration + 3I frontend adapter C modules.
for rel in \
    src/native/sync/nullarc_native_sync.c \
    src/native/runtime/nvmtl_n3d_runtime.c \
    src/native/resources/nullarc_native_resources.c \
    src/native/resources/nullarc_native_resources_device.c \
    src/native/plan/nvmtl_native_plan.c \
    src/native/plan/nvmtl_native_plan_capture.c \
    src/native/integration/nullarc_native_integration.c \
    src/native/frontend/nvmtl_native_frontend.c \
    src/native/frontend/nvmtl_native_frontend_bridge.c; do
    compile_c "$rel" ""
done

# Production Objective-C umbrella, strict standalone + strict frontend hook.
DEV_OBJ="$TMP/NVMTLDevice.o"
# shellcheck disable=SC2086
$CC -arch x86_64 -fobjc-arc -O1 $SANFLAGS -Wno-protocol -Wno-incomplete-implementation \
    -I"$VK" -I"$SRC" -I"$root/src" -I"$root/src/native/frontend" \
    -DNVMTL_NATIVE_STANDALONE=1 -DNVMTL_NATIVE_FRONTEND=1 \
    -include "$STRICT_DIR/strict_config.h" \
    -c "$SRC/NVMTLDevice.m" -o "$DEV_OBJ"
record_object "$DEV_OBJ" "src/nmplugin/NVMTLDevice.m"

# Strict ObjC bridge translation unit (separate from the umbrella to avoid the
# pre-existing native enum-name collision with NVMTLObjects.h).
BRIDGE_OBJ="$TMP/nvmtl_native_frontend_objc.o"
# shellcheck disable=SC2086
$CC -arch x86_64 -fobjc-arc -O1 $SANFLAGS -Wno-protocol -Wno-incomplete-implementation \
    -I"$VK" -I"$SRC" -I"$root/src" -I"$root/src/native/frontend" \
    -DNVMTL_NATIVE_STANDALONE=1 -DNVMTL_NATIVE_FRONTEND=1 \
    -include "$STRICT_DIR/strict_config.h" \
    -c "$root/src/native/frontend/nvmtl_native_frontend_objc.m" -o "$BRIDGE_OBJ"
record_object "$BRIDGE_OBJ" "src/native/frontend/nvmtl_native_frontend_objc.m"

OUTBIN="$TMP/NVMTLDriver.frontend"
# shellcheck disable=SC2086
$CC -arch x86_64 -bundle -fobjc-arc -O1 $SANFLAGS -Wno-protocol -Wno-incomplete-implementation \
    -o "$OUTBIN" "$DEV_OBJ" "$BRIDGE_OBJ" $OBJECTS \
    -framework CoreFoundation -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lc++

printf 'artifact\t%s\t%s\t%s\t-\n' "NVMTLDriver.frontend" "item338-independent-production-image" \
    "$(hash_file "$OUTBIN")" >> "$MANIFEST"

rm -rf "$OUT/objects"
mkdir -p "$OUT/objects"
for o in "$DEV_OBJ" "$BRIDGE_OBJ" $OBJECTS; do
    mv "$o" "$OUT/objects/$(basename "$o")"
done
mv -f "$OUTBIN" "$OUT/NVMTLDriver.frontend"
mv -f "$MANIFEST" "$OUT/manifest.tsv"
echo "build_image.sh: built $OUT/NVMTLDriver.frontend"
