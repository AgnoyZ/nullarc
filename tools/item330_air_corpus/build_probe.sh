#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
#
# Build the Item 330 AIR corpus probe and reuse the mainline strict standalone
# entries without modifying any shared compiler, Makefile or CI registration:
#   - tools/item317_air_cache_gateway/build_gateway.sh -> libnullarc_air_gateway.dylib
#   - tools/stage3_air_nir_poc/build_dylib.sh          -> libnullarc_air_nir.dylib
#     (only when MESA_DIR/MESA_BUILD point at a built external Mesa tree)
#   - probe binary <- read-only mainline sources + tools/item330_air_corpus/air_corpus_probe.c
#
# Sequential (single-threaded, -j1). Outputs stay under build/item330/ (ignored).
# No system state, driver bundle, kext, EFI, NVRAM or GPU device is touched.
#
# Usage: sh tools/item330_air_corpus/build_probe.sh [outdir] [probe-only]
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out=${1:-"$root/build/item330"}
mode=${2:-}
CC=${CC:-cc}

mkdir -p "$out/probe_obj"

build_gateway() {
    gw="$out/libnullarc_air_gateway.dylib"
    if [ -f "$gw" ] && [ "$gw" -nt "$root/src/nmplugin/nvmtl_air_gateway.c" ] && \
       [ "$gw" -nt "$root/src/nmplugin/nvmtl_air_decode.c" ] && \
       [ "$gw" -nt "$root/tools/item317_air_cache_gateway/build_gateway.sh" ]; then
        return 0
    fi
    nice -n 15 sh "$root/tools/item317_air_cache_gateway/build_gateway.sh" "$gw"
}

build_nir() {
    nir="$out/libnullarc_air_nir.dylib"
    if [ -z "${MESA_DIR:-}" ] || [ -z "${MESA_BUILD:-}" ]; then
        echo "build_probe.sh: MESA_DIR/MESA_BUILD unset; NIR/ACO dylib marked UNAVAILABLE" >&2
        return 0
    fi
    B="$MESA_BUILD"
    for lib in \
        "$B/src/compiler/nir/libnir.a" "$B/src/compiler/libcompiler.a" \
        "$B/src/amd/compiler/libaco.a" "$B/src/amd/common/libamd_common.a" \
        "$B/src/amd/addrlib/libaddrlib.a" "$B/src/util/libmesa_util.a" \
        "$B/src/util/blake3/libblake3.a" "$B/src/c11/impl/libmesa_util_c11.a"
    do
        if [ ! -f "$lib" ]; then
            echo "build_probe.sh: missing Mesa static library; NIR/ACO marked UNAVAILABLE: $lib" >&2
            return 0
        fi
    done
    if [ -f "$nir" ] && [ "$nir" -nt "$root/tools/stage3_air_nir_poc/build_dylib.sh" ] && \
       [ "$nir" -nt "$root/tools/stage3_air_nir_poc/air_nir_dylib.c" ] && \
       [ "$nir" -nt "$root/tools/stage3_air_nir_poc/air_nir_frontend.c" ] && \
       [ "$nir" -nt "$root/tools/stage3_air_nir_poc/air_nir_compiler.c" ]; then
        return 0
    fi
    nice -n 15 env MESA_DIR="$MESA_DIR" MESA_BUILD="$MESA_BUILD" \
        sh "$root/tools/stage3_air_nir_poc/build_dylib.sh" "$nir"
}

build_probe() {
    probe="$out/air_corpus_probe"
    obj="$out/probe_obj"
    inc="-I$root/src/nmplugin -I$root/tests"
    warn="-Wall -Wextra -Werror -O1 -g"
    changed=0
    if [ ! -f "$probe" ] || [ "$here/air_corpus_probe.c" -nt "$probe" ] || \
       [ "$here/build_probe.sh" -nt "$probe" ]; then
        changed=1
    fi

    compile_obj() {
        name=$1; src=$2; shift 2
        # shellcheck disable=SC2086
        $CC -std=c11 $warn $inc "$@" -c "$src" -o "$obj/$name.o"
    }

    if [ "$changed" = "1" ] || [ ! -f "$obj/probe.o" ]; then
        compile_obj probe "$here/air_corpus_probe.c"
        compile_obj gateway "$root/src/nmplugin/nvmtl_air_gateway.c" \
            -include "$root/tests/test_item318_forbidden_calls.h"
        compile_obj loader_strict "$root/src/nmplugin/nvmtl_air_loader_strict.c" \
            -include "$root/tests/test_item318_forbidden_calls.h"
        compile_obj strict_compile "$root/src/nmplugin/nvmtl_air_strict_compile.c" \
            -include "$root/tests/test_item318_forbidden_calls.h"
        compile_obj nir_loader "$root/src/nmplugin/nvmtl_air_nir_loader.c" \
            -Ddlopen=test_dlopen -Ddlsym=test_dlsym
        for src in \
            src/nmplugin/nvmtl_air_decode.c \
            src/nmplugin/nvmtl_pm4_compute.c \
            src/nmplugin/nvmtl_native_compute.c \
            src/nmplugin/nvmtl_native_render_g2_runtime.c \
            src/nmplugin/nvmtl_g2_pipeline_shape.c \
            src/nmplugin/nvmtl_g2_backend_ops.c \
            src/nmplugin/nvmtl_g2_runtime_adapter.c \
            src/nmplugin/nvmtl_g2_shape_fb_map.c
        do
            base=$(basename "$src" .c)
            compile_obj "$base" "$root/$src"
        done
        $CC -std=c11 $inc \
            "$obj/probe.o" "$obj/gateway.o" "$obj/loader_strict.o" \
            "$obj/strict_compile.o" "$obj/nir_loader.o" "$obj/nvmtl_air_decode.o" \
            "$obj/nvmtl_pm4_compute.o" "$obj/nvmtl_native_compute.o" \
            "$obj/nvmtl_native_render_g2_runtime.o" "$obj/nvmtl_g2_pipeline_shape.o" \
            "$obj/nvmtl_g2_backend_ops.o" "$obj/nvmtl_g2_runtime_adapter.o" \
            "$obj/nvmtl_g2_shape_fb_map.o" \
            -Wl,-dead_strip -o "$probe.tmp.$$"
        mv -f "$probe.tmp.$$" "$probe"
    fi
}

build_gateway
if [ "$mode" != "probe-only" ]; then
    build_nir
fi
build_probe
echo "build_probe.sh: probe ready at $out/air_corpus_probe"
