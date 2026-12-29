#!/bin/sh
# Builds the zero-dependency Native Metal production plugin (NVMTLDriver).
# Usage: ./build.sh -> ./NVMTLDriver.new
#
# Production builds compile with NVMTL_NATIVE_STANDALONE=1 and force-include
# tools/item328_native_standalone/strict_config.h so all legacy translator,
# Vulkan/RADV/Turnip/NVK loader, external bitcode-tool subprocess, and
# GPUCompiler/LLVM paths (all 21 legacy anchors + posix_spawn imports) are
# physically excluded from both intermediate objects and the final NVMTLDriver bundle.
#
# For historical offline comparison regressions only, use ./build_legacy.sh
# (non-production, emits NVMTLDriver.legacy).
#
# The selector-23 client (src/uapi) is C++ and cannot be #included into the C/ObjC umbrella, so it is compiled to
# objects here and linked beside it. nvmtl_surf_share.c is the C glue the plugin's IOSurface paths call.
set -eu
cd "$(dirname "$0")"
ROOT=$(CDPATH= cd -- "../.." && pwd)
STRICT_CFG="$ROOT/tools/item328_native_standalone/strict_config.h"
OUT=${OUT:-build}
OUTBIN=${DRIVER_OUT:-NVMTLDriver.new}
if [ ! -r "$STRICT_CFG" ]; then
  echo "build.sh: missing strict config $STRICT_CFG" >&2
  exit 2
fi
mkdir -p "$OUT" "$OUT/umbrella"

STRICT_FLAGS="-DNVMTL_NATIVE_STANDALONE=1 -include $STRICT_CFG"

# shellcheck disable=SC2086
xcrun clang -arch x86_64 -O1 -I.. $STRICT_FLAGS -c nvmtl_surf_share.c -o "$OUT/nvmtl_surf_share.o"
xcrun clang++ -arch x86_64 -std=c++17 -O1 -fno-rtti -fno-exceptions -c ../uapi/phx_surf_share_client.cpp -o "$OUT/phx_surf_share_client.o"
xcrun clang++ -arch x86_64 -std=c++17 -O1 -fno-rtti -fno-exceptions -c ../uapi/phx_surf_share_c.cpp -o "$OUT/phx_surf_share_c.o"

# shellcheck disable=SC2086
xcrun clang -std=c11 -arch x86_64 -Wall -Wextra -Werror -O1 -I../common $STRICT_FLAGS -c ../common/phx_ctx_recovery.c -o "$OUT/phx_ctx_recovery.o"

# Native Metal runtime, PM4, AIR decode/gateway/strict-compile, and G1/G2 translation units.
for u in nvmtl_ws_hotpath nvmtl_res2_guard nvmtl_native_telemetry nvmtl_present_drawable_pool nvmtl_pm4_compute nvmtl_pm4_gfx11_tex nvmtl_pm4_gfx11_blit nvmtl_pm4_gfx11_render nvmtl_pm4_gfx11_render_ext nvmtl_native_present_iosurface nvmtl_radv_binary nvmtl_native_compute nvmtl_native_compute_p3 nvmtl_native_runtime nvmtl_native_async nvmtl_pm4_phxn_c nvmtl_air_nir_loader nvmtl_air_nir_isa_cache nvmtl_native_isa_cache nvmtl_air_nir_gfx_layout nvmtl_air_nir_fc_encode nvmtl_air_decode nvmtl_air_gateway nvmtl_air_loader_strict nvmtl_air_strict_compile nvmtl_air_compute_capture nvmtl_air_render_capture nvmtl_g2_pipeline_shape nvmtl_g2_backend_ops nvmtl_g2_runtime_adapter nvmtl_g2_shape_fb_map nvmtl_native_iosurface_vmidb nvmtl_native_render_g1_plan nvmtl_native_render_g1_exec nvmtl_native_render_g1_shadow nvmtl_native_render_g1_runtime nvmtl_native_render_shadow_diff nvmtl_native_render_g2 nvmtl_native_render_g2_runtime nvmtl_native_render_multipass nvmtl_native_scratch nvmtl_native_heap nvmtl_native_sync nvmtl_native_device nvmtl_native_cmdsched nvmtl_native_blit nvmtl_native_icb nvmtl_native_query nvmtl_native_core_runtime nvmtl_native_argbuf nvmtl_native_funcconst nvmtl_native_metal_bus nvmtl_native_metal_bus_objc nvmtl_native_phx_transport; do
  # shellcheck disable=SC2086
  xcrun clang -std=c11 -arch x86_64 -Wall -Wextra -Werror -O1 -I. -I.. $STRICT_FLAGS \
    -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL \
    -DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL -DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL -c "$u.c" -o "$OUT/$u.o"
done

# shellcheck disable=SC2086
xcrun clang -std=c11 -arch x86_64 -Wall -Wextra -Werror -O1 -I. -I.. $STRICT_FLAGS \
  -DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL -DNVMTL_NATIVE_ISA_CACHE_EXTERNAL \
  -DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL -DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL -c nvmtl_native_resource_bridge.c -o "$OUT/nvmtl_native_resource_bridge.o"

# shellcheck disable=SC2086
xcrun clang -arch x86_64 -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation $STRICT_FLAGS \
  -c NVMTLDevice.m -o "$OUT/umbrella/NVMTLDevice.o"

xcrun clang -arch x86_64 -bundle -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation \
  -o "$OUTBIN" "$OUT/umbrella/NVMTLDevice.o" \
  "$OUT/nvmtl_surf_share.o" "$OUT/phx_surf_share_c.o" "$OUT/phx_surf_share_client.o" "$OUT/phx_ctx_recovery.o" "$OUT/nvmtl_ws_hotpath.o" "$OUT/nvmtl_res2_guard.o" \
  "$OUT/nvmtl_native_telemetry.o" "$OUT/nvmtl_present_drawable_pool.o" \
  "$OUT/nvmtl_pm4_compute.o" "$OUT/nvmtl_pm4_gfx11_tex.o" "$OUT/nvmtl_pm4_gfx11_blit.o" "$OUT/nvmtl_pm4_gfx11_render.o" "$OUT/nvmtl_radv_binary.o" "$OUT/nvmtl_native_compute.o" "$OUT/nvmtl_native_compute_p3.o" \
  "$OUT/nvmtl_native_runtime.o" "$OUT/nvmtl_native_async.o" "$OUT/nvmtl_pm4_phxn_c.o" \
  "$OUT/nvmtl_air_nir_loader.o" "$OUT/nvmtl_air_nir_isa_cache.o" "$OUT/nvmtl_native_isa_cache.o" \
  "$OUT/nvmtl_air_nir_gfx_layout.o" "$OUT/nvmtl_air_nir_fc_encode.o" "$OUT/nvmtl_air_decode.o" "$OUT/nvmtl_air_gateway.o" "$OUT/nvmtl_air_loader_strict.o" "$OUT/nvmtl_air_strict_compile.o" "$OUT/nvmtl_air_compute_capture.o" "$OUT/nvmtl_air_render_capture.o" \
  "$OUT/nvmtl_g2_pipeline_shape.o" "$OUT/nvmtl_g2_backend_ops.o" "$OUT/nvmtl_g2_runtime_adapter.o" "$OUT/nvmtl_g2_shape_fb_map.o" \
  "$OUT/nvmtl_native_iosurface_vmidb.o" \
  "$OUT/nvmtl_native_render_g1_plan.o" "$OUT/nvmtl_native_render_g1_exec.o" "$OUT/nvmtl_native_render_g1_shadow.o" "$OUT/nvmtl_native_render_g1_runtime.o" \
  "$OUT/nvmtl_native_render_shadow_diff.o" \
  "$OUT/nvmtl_native_render_g2.o" "$OUT/nvmtl_native_render_g2_runtime.o" \
  "$OUT/nvmtl_native_render_multipass.o" \
  "$OUT/nvmtl_native_scratch.o" "$OUT/nvmtl_native_heap.o" "$OUT/nvmtl_native_sync.o" \
  "$OUT/nvmtl_native_device.o" "$OUT/nvmtl_native_cmdsched.o" \
  "$OUT/nvmtl_native_blit.o" \
  "$OUT/nvmtl_pm4_gfx11_render_ext.o" "$OUT/nvmtl_native_present_iosurface.o" \
  "$OUT/nvmtl_native_icb.o" "$OUT/nvmtl_native_query.o" \
  "$OUT/nvmtl_native_core_runtime.o" \
  "$OUT/nvmtl_native_argbuf.o" "$OUT/nvmtl_native_funcconst.o" "$OUT/nvmtl_native_metal_bus.o" "$OUT/nvmtl_native_metal_bus_objc.o" "$OUT/nvmtl_native_phx_transport.o" "$OUT/nvmtl_native_resource_bridge.o" \
  -framework CoreFoundation -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lc++
echo "built $OUTBIN (zero-dep native standalone production)"
