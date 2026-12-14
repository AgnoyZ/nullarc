#!/bin/sh
# Builds the Metal plugin natively on the Mac (NVMTLDevice.m #includes every other source here).
# Usage: ./build.sh [Vulkan-Headers include dir]  ->  ./NVMTLDriver.new, installed by tools/phxctl/plugdeploy.sh
#
# The selector-23 client (src/uapi) is C++ and cannot be #included into the C/ObjC umbrella, so it is compiled to
# objects here and linked beside it. nvmtl_surf_share.c is the C glue the plugin's IOSurface paths call.
set -eu
cd "$(dirname "$0")"
VK=${1:-$HOME/gpu/Vulkan-Headers/include}
OUT=${OUT:-build}
mkdir -p "$OUT"

xcrun clang -arch x86_64 -O1 -I.. -c nvmtl_surf_share.c -o "$OUT/nvmtl_surf_share.o"
xcrun clang++ -arch x86_64 -std=c++17 -O1 -fno-rtti -fno-exceptions -c ../uapi/phx_surf_share_client.cpp -o "$OUT/phx_surf_share_client.o"
xcrun clang++ -arch x86_64 -std=c++17 -O1 -fno-rtti -fno-exceptions -c ../uapi/phx_surf_share_c.cpp -o "$OUT/phx_surf_share_c.o"

xcrun clang -arch x86_64 -bundle -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation -I"$VK" \
  -o NVMTLDriver.new NVMTLDevice.m \
  "$OUT/nvmtl_surf_share.o" "$OUT/phx_surf_share_c.o" "$OUT/phx_surf_share_client.o" \
  -framework CoreFoundation -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lc++
echo "built $(pwd)/NVMTLDriver.new"
