#!/bin/sh
# Copyright (c) 2026 NullArc Contributors
# SPDX-License-Identifier: MIT
#
# Item 334 reproducible real-module build, link and dependency audit for
# src/native/sync (3G native sync + G2 adapter adapter).
#
# CPU-only: compiles the production C module, links libnullarc_native_sync.dylib,
# links and runs the separate C ABI consumer, and audits Mach-O dependencies,
# exports and undefined imports with otool/nm. No GPU/Metal/Vulkan/IOKit work,
# no driver/Vulkan/Turnip/RADV/LLVM linkage, no network or package install.
#
# Usage: nice -n 15 sh tools/item334_native_sync_build_audit.sh [OUT_DIR]
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
OUT_DIR=${1:-"$REPO_ROOT/build/item334_native_sync"}
CC=${CC:-cc}

fail() {
    echo "item334 build/audit FAIL: $*" >&2
    exit 1
}

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

CFLAGS="-std=c11 -Wall -Wextra -Werror -O2 -g"
CORE_C="$REPO_ROOT/src/native/sync/nullarc_native_sync.c"
G2_C="$REPO_ROOT/src/native/sync/nullarc_native_sync_g2.c"
LINK_C="$REPO_ROOT/tests/test_item334_native_sync_link.c"
INCLUDE_DIR="$REPO_ROOT/src/native/sync"

# 1. Compile the real module translation units (single-threaded, no parallel jobs).
"$CC" $CFLAGS -fPIC -c "$CORE_C" -o "$OUT_DIR/nullarc_native_sync.o"
"$CC" $CFLAGS -fPIC -c "$G2_C" -o "$OUT_DIR/nullarc_native_sync_g2.o"

# 2. Real shared module link (only system libc/compiler runtime; no extra -l flags).
"$CC" -dynamiclib -install_name @rpath/libnullarc_native_sync.dylib \
    "$OUT_DIR/nullarc_native_sync.o" "$OUT_DIR/nullarc_native_sync_g2.o" \
    -o "$OUT_DIR/libnullarc_native_sync.dylib"

# 3. Separate C ABI consumer linked only against the dylib.
"$CC" $CFLAGS -I"$INCLUDE_DIR" "$LINK_C" \
    "$OUT_DIR/libnullarc_native_sync.dylib" -Wl,-rpath,"$OUT_DIR" \
    -o "$OUT_DIR/test_item334_native_sync_link"
env -i PATH="/usr/bin:/bin:/usr/sbin:/sbin" HOME="$OUT_DIR" \
    DYLD_LIBRARY_PATH="$OUT_DIR" "$OUT_DIR/test_item334_native_sync_link"

# 4. Dependency audit: Mach-O dependencies must be system/sanitizer only and free
#    of metal2vulkan / Vulkan / Turnip / RADV / LLVM / translator / IOKit / Metal.
for artifact in "$OUT_DIR/libnullarc_native_sync.dylib" "$OUT_DIR/test_item334_native_sync_link"; do
    deps=$(otool -L "$artifact" | awk 'NR > 1 {print $1}')
    if [ -z "$deps" ]; then
        fail "otool -L produced no dependencies for $artifact"
    fi
    for dep in $deps; do
        case "$dep" in
            /usr/lib/*|/System/Library/*|@rpath/libnullarc_native_sync.dylib) ;;
            *) fail "unexpected dependency $dep in $artifact" ;;
        esac
        if printf '%s\n' "$dep" | grep -Eqi 'vulkan|llvm|turnip|radv|radeon|metal2vulkan|iokit|translate|air_nir'; then
            fail "forbidden dependency $dep in $artifact"
        fi
    done
done
# Object files have no dynamic dependencies; reject any accidental linked names.
for artifact in "$OUT_DIR/nullarc_native_sync.o" "$OUT_DIR/nullarc_native_sync_g2.o"; do
    if otool -L "$artifact" 2>/dev/null | awk 'NR > 1 {print $1}' | \
        grep -Eqi 'vulkan|llvm|turnip|radv|radeon|metal2vulkan|iokit|translate|air_nir'; then
        fail "forbidden object dependency in $artifact"
    fi
done

# 5. Dylib exports: only the nullarc_native_ ABI surface, with required entries.
EXPORTS="$OUT_DIR/exports.txt"
nm -gU "$OUT_DIR/libnullarc_native_sync.dylib" | awk '{print $NF}' | grep '^_' | sort > "$EXPORTS"
if [ ! -s "$EXPORTS" ]; then
    fail "dylib exports are empty"
fi
while IFS= read -r sym; do
    case "$sym" in
        _nullarc_native_*) ;;
        *) fail "unexpected exported symbol $sym" ;;
    esac
    if printf '%s\n' "$sym" | grep -Eqi 'vulkan|llvm|turnip|radv|radeon|metal2vulkan|iokit|translate|air_nir|nvmtl_vk'; then
        fail "forbidden exported symbol $sym"
    fi
done < "$EXPORTS"
for required in \
    _nullarc_native_sync_abi_version \
    _nullarc_native_sync_create \
    _nullarc_native_sync_destroy \
    _nullarc_native_sync_submit_begin \
    _nullarc_native_sync_submit_commit \
    _nullarc_native_sync_submit_refuse \
    _nullarc_native_sync_event_success \
    _nullarc_native_sync_event_failure \
    _nullarc_native_sync_event_timeout \
    _nullarc_native_sync_event_device_lost \
    _nullarc_native_sync_terminate_submission \
    _nullarc_native_sync_terminate_queue \
    _nullarc_native_sync_terminate_all \
    _nullarc_native_sync_submission_query \
    _nullarc_native_sync_fence_query \
    _nullarc_native_sync_queue_query \
    _nullarc_native_sync_get_stats \
    _nullarc_native_resource_handle_make \
    _nullarc_native_g2_adapter_create \
    _nullarc_native_g2_adapter_destroy \
    _nullarc_native_g2_adapter_submit \
    _nullarc_native_g2_adapter_note_fault \
    _nullarc_native_g2_adapter_note_metal_error \
    _nullarc_native_g2_adapter_note_device_lost; do
    if ! grep -qx "$required" "$EXPORTS"; then
        fail "missing required export $required"
    fi
done

# 6. Dylib/object imports: only libc/compiler-runtime symbols plus intra-module
#    nullarc_native references. No driver, Vulkan, LLVM, dlopen or GPU/system calls.
UNDEF="$OUT_DIR/undefined.txt"
nm -u "$OUT_DIR/nullarc_native_sync.o" "$OUT_DIR/nullarc_native_sync_g2.o" \
    "$OUT_DIR/libnullarc_native_sync.dylib" | awk '{print $NF}' | grep '^_' | sort -u > "$UNDEF"
while IFS= read -r sym; do
    case "$sym" in
        _calloc|_free|_memcpy|_memset|_bzero|___bzero|_sched_yield|\
        ___stack_chk_fail|___stack_chk_guard|_nullarc_native_*) ;;
        *) fail "unexpected undefined/imported symbol $sym" ;;
    esac
done < "$UNDEF"
if grep -Eqi 'dlopen|dlsym|vulkan|llvm|turnip|radv|radeon|metal2vulkan|iokit|ioctl|ioconnect|ioservice|objc_msgsend|nvm|translate|xlate|air_nir' "$UNDEF"; then
    fail "forbidden imported symbol present in undefined list"
fi

# 7. Static string audit of the linked module (no forbidden runtime/library names).
for art in "$OUT_DIR/nullarc_native_sync.o" "$OUT_DIR/nullarc_native_sync_g2.o" \
           "$OUT_DIR/libnullarc_native_sync.dylib"; do
    if strings "$art" | grep -Eqi 'libvulkan|libllvm|libturnip|metal2vulkan|libnvmtl_translate|air-opt|radeon|radv'; then
        fail "forbidden static string in $art"
    fi
done

echo "Item334 native sync build/audit: OK"
echo "  exports: $(wc -l < "$EXPORTS" | tr -d ' ')"
echo "  undefined: $(wc -l < "$UNDEF" | tr -d ' ')"
