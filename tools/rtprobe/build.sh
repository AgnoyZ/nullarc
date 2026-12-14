#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds tools/rtprobe: compiles rayquery.comp to SPIR-V, regenerates the
# committed rayquery_spv.h, and links the host against the live RADV loader.
#
# Usage: tools/rtprobe/build.sh [Vulkan-Headers include dir] [loader dylib]
# Defaults: ~/gpu/Vulkan-Headers/include and
#           /Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib
# Output:   tools/rtprobe/rtprobe (and build/rtprobe when OUT=... is kept)
set -eu
cd "$(dirname "$0")"
VK_INC=${1:-$HOME/gpu/Vulkan-Headers/include}
VK_LIB=${2:-/Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib}
GLSLANG=${GLSLANG:-glslangValidator}
OUT=${OUT:-rtprobe}

"$GLSLANG" -V --target-env vulkan1.2 -S comp rayquery.comp -o rayquery.spv
python3 - <<'EOF'
import struct, pathlib
data = pathlib.Path('rayquery.spv').read_bytes()
assert len(data) % 4 == 0
words = struct.unpack('<%dI' % (len(data) // 4), data)
assert words[0] == 0x07230203, hex(words[0])
lines = ['/* SPDX-License-Identifier: MIT */',
         '/* Generated from rayquery.comp by tools/rtprobe/build.sh; do not edit. */',
         '#pragma once', '#include <stdint.h>',
         'static const uint32_t rayquery_spv[] = {']
for i in range(0, len(words), 8):
    lines.append('    ' + ', '.join('0x%08x' % w for w in words[i:i + 8]) + ',')
lines.append('};')
lines.append('static const size_t rayquery_spv_len = sizeof(rayquery_spv);')
pathlib.Path('rayquery_spv.h').write_text('\n'.join(lines) + '\n')
EOF

xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -I"$VK_INC" -I. \
    rtprobe.c "$VK_LIB" -Wl,-rpath,/Library/GPUBundles/nvmtl -lm -o "$OUT"
rm -f rayquery.spv

# The Metal end-to-end probe needs only the macOS SDK (Metal + Foundation);
# it does not use the Vulkan loader. It is refused at run time unless the
# Wave32 interlock is set (see the file header).
xcrun clang -O1 -g -fobjc-arc -Wall -Wextra -Werror -I. \
    mtl_rt_probe.m -framework Foundation -framework Metal -o mtl_rt_probe

echo "built $(pwd)/$OUT"
echo "built $(pwd)/mtl_rt_probe"