#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Reproducible build of libnvmtl_translate.dylib from the pinned NullMoth
# driver 2.4.1 translator source, with the nullarc LGPL-3.0 patches under
# tools/translator/patches and the Item 35 imageblock patch applied.
#
# The translator is a Rust cdylib; its native emitter parses LLVM IR itself and
# does not link libLLVM. The resulting install name matches the deployed one
# (@rpath/libnvmtl_translate.dylib) and the exported C ABI is compared against
# the 18 symbols the live 2.4.1 library exports.
#
# Modes:
#   --dry-run   print the pinned source, patch list, tool and source state.
#               Never downloads, never writes.
#   --check     require the extracted source and verify every patch applies
#               with `git apply --check`. Never builds.
#   (default)   fetch (if needed), verify SHA-256, extract, apply patches,
#               build, set the install name, ad-hoc sign, verify ABI parity.
#
# Environment:
#   ITEM76_TRANSLATOR_SRC   directory holding the tarball and/or an extracted
#                           source root (default: /tmp/item76-translator-src)
#   ITEM76_TRANSLATOR_OUT   output directory (default: <repo>/build/translator)
#   ITEM76_WITH_ITEM35      1 (default) applies tools/item35-air-imageblock's
#                           LGPL patch first; 0 builds the translator without it
#   CARGO                   cargo binary (default: cargo)
#   SKIP_SIGN=1             skip the ad-hoc codesign step
#
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
SRC_DIR=${ITEM76_TRANSLATOR_SRC:-/tmp/item76-translator-src}
OUT_DIR=${ITEM76_TRANSLATOR_OUT:-"$REPO/build/translator"}
CARGO=${CARGO:-cargo}
if ! command -v "$CARGO" >/dev/null 2>&1 && [ -x "${HOME:-/nonexistent}/.cargo/bin/cargo" ]; then
    CARGO="$HOME/.cargo/bin/cargo"
fi
WITH_ITEM35=${ITEM76_WITH_ITEM35:-1}

TARBALL=nvmtl-translator-source.tar.gz
TARBALL_URL=https://github.com/luuumi-dev/nullarc/releases/download/v0.3.0-alpha/$TARBALL
# NullMoth driver 2.4.1 translator source: the exact tree of upstream tag
# v2.4.1 (05d277d37b4e07cda48ef4b7745226ee8c63df33) as attached to the
# nullarc 0.3.0-alpha release.
TARBALL_SHA256=1252d982578b19e18144266aab994bb354a757c7491dcb33c15518b6791c3f3c

PATCH_DIR="$REPO/tools/translator/patches"
ITEM35_PATCH="$REPO/tools/item35-air-imageblock/0001-imageblock-per-lane-coordinate-scale.patch"

# The C ABI the deployed libnvmtl_translate.dylib (SHA-256 adee7bf5...3b92e50a2)
# exports (18 symbols), plus the one setter added by patch 0003 (B-36):
# _nvmtl_translate_set_vertex_amplification_count. A candidate must match this
# 19-symbol set exactly.
EXPECTED_SYMBOLS='_nvmtl_link_externs
_nvmtl_link_runtime
_nvmtl_link_visible
_nvmtl_lower_buffer_addresses
_nvmtl_lower_buffer_addresses_ex
_nvmtl_lower_buffer_addresses_g2
_nvmtl_lower_mesh
_nvmtl_lower_mesh2
_nvmtl_reflect
_nvmtl_reflect_fc
_nvmtl_translate
_nvmtl_translate_fc
_nvmtl_translate_free
_nvmtl_translate_samplers
_nvmtl_translate_set_caps
_nvmtl_translate_set_raster_sample_count
_nvmtl_translate_set_threadgroup_lengths
_nvmtl_translate_set_vertex_amplification_count
_nvmtl_visible_refs'

usage() {
    sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'
}

find_source_root() {
    if [ -d "$SRC_DIR/nvmtl-translator-2.4.1/translator/translator" ]; then
        printf '%s\n' "$SRC_DIR/nvmtl-translator-2.4.1"
    elif [ -d "$SRC_DIR/translator/translator" ]; then
        printf '%s\n' "$SRC_DIR"
    else
        printf '\n'
    fi
}

list_patches() {
    if [ "$WITH_ITEM35" != 0 ] && [ -f "$ITEM35_PATCH" ]; then
        printf '%s\n' "$ITEM35_PATCH"
    fi
    for patch in "$PATCH_DIR"/*.patch; do
        [ -f "$patch" ] && printf '%s\n' "$patch"
    done
}

dry_run() {
    echo "item76 translator build plan"
    echo "pinned source: NullMoth macOS driver 2.4.1 (upstream tag v2.4.1, 05d277d37b4e07cda48ef4b7745226ee8c63df33)"
    echo "pinned tarball: $TARBALL_URL"
    echo "pinned tarball sha256: $TARBALL_SHA256"
    echo "source directory: $SRC_DIR"
    echo "output directory: $OUT_DIR"
    root=$(find_source_root)
    if [ -n "$root" ]; then
        echo "source: ready ($root)"
    else
        echo "source: missing (the default mode downloads and verifies the pinned tarball)"
    fi
    echo "patches:"
    list_patches | while IFS= read -r patch; do
        echo "  patch: $(basename "$patch")"
    done
    echo "expected exported symbols: $(printf '%s\n' "$EXPECTED_SYMBOLS" | wc -l | tr -d ' ')"
    if command -v "$CARGO" >/dev/null 2>&1; then
        echo "cargo: $("$CARGO" --version 2>/dev/null || echo present)"
    else
        echo "cargo: missing (only a build needs it; --check and patches do not)"
    fi
    echo "PASS dry run"
}

check_patches() {
    root=$(find_source_root)
    if [ -z "$root" ]; then
        echo "SKIP: no extracted translator source under $SRC_DIR" >&2
        echo "      set ITEM76_TRANSLATOR_SRC or run without --check to fetch the pinned tarball" >&2
        return 3
    fi
    list_patches | while IFS= read -r patch; do
        name=$(basename "$patch")
        ( cd "$root" && git apply --check "$patch" ) || {
            echo "FAIL: $name does not apply to $root" >&2
            exit 1
        }
        echo "patch applies: $name"
    done
    echo "PASS patch check"
}

fetch_source() {
    root=$(find_source_root)
    if [ -n "$root" ]; then
        printf '%s\n' "$root"
        return 0
    fi
    mkdir -p "$SRC_DIR"
    if [ ! -f "$SRC_DIR/$TARBALL" ]; then
        echo "fetching $TARBALL_URL" >&2
        curl -sSfL --max-time 300 -o "$SRC_DIR/$TARBALL" "$TARBALL_URL"
    fi
    actual=$(shasum -a 256 "$SRC_DIR/$TARBALL" | awk '{print $1}')
    if [ "$actual" != "$TARBALL_SHA256" ]; then
        echo "FAIL: $TARBALL sha256 $actual, expected $TARBALL_SHA256" >&2
        return 1
    fi
    echo "tarball sha256: $actual" >&2
    tar -xzf "$SRC_DIR/$TARBALL" -C "$SRC_DIR"
    find_source_root
}

nice_run() {
    if command -v taskpolicy >/dev/null 2>&1; then
        taskpolicy -b nice -n 15 "$@"
    else
        nice -n 15 "$@"
    fi
}

apply_patches() {
    root=$1
    list_patches | while IFS= read -r patch; do
        name=$(basename "$patch")
        ( cd "$root" && git apply "$patch" )
        echo "applied: $name"
    done
}

verify_abi() {
    lib=$1
    actual_file=$(mktemp "${TMPDIR:-/tmp}/item76-symbols.XXXXXX")
    expected_file=$(mktemp "${TMPDIR:-/tmp}/item76-expected.XXXXXX")
    nm -gU "$lib" | awk '{print $3}' | sort > "$actual_file"
    printf '%s\n' "$EXPECTED_SYMBOLS" | sort > "$expected_file"
    if ! diff -u "$expected_file" "$actual_file"; then
        echo "FAIL: exported symbol set differs from the live 2.4.1 library" >&2
        rm -f "$actual_file" "$expected_file"
        return 1
    fi
    rm -f "$actual_file" "$expected_file"
    echo "ABI parity: $(printf '%s\n' "$EXPECTED_SYMBOLS" | wc -l | tr -d ' ') exported symbols match"
}

# --- entry point -----------------------------------------------------------
mode=${1:-build}
case "$mode" in
    --dry-run|-n) dry_run ;;
    --check|-c) check_patches ;;
    --help|-h) usage ;;
    build|--build) ;;
    *) echo "unknown argument: $mode" >&2; usage >&2; exit 2 ;;
esac

if [ "$mode" = build ] || [ "$mode" = --build ]; then
    root=$(fetch_source)
    if [ -z "$root" ] || [ ! -d "$root/translator/translator" ]; then
        echo "FAIL: could not prepare a translator source tree" >&2
        exit 1
    fi
    echo "source root: $root"
    mkdir -p "$SRC_DIR"
    work=$(mktemp -d "$SRC_DIR/item76-build.XXXXXX")
    trap 'rm -rf -- "$work"' EXIT INT TERM
    # Build in a throwaway copy so patch application is repeatable and the
    # extracted pinned tree stays pristine.
    cp -R "$root/translator" "$work/translator"
    apply_patches "$work"
    mkdir -p "$OUT_DIR"
    echo "building (release, -j2)"
    ( cd "$work/translator/wrapper" && nice_run "$CARGO" build --release -j2 )
    cp "$work/translator/wrapper/target/release/libnvmtl_translate.dylib" "$OUT_DIR/libnvmtl_translate.dylib"
    install_name_tool -id '@rpath/libnvmtl_translate.dylib' "$OUT_DIR/libnvmtl_translate.dylib"
    if [ "${SKIP_SIGN:-0}" != 1 ] && command -v codesign >/dev/null 2>&1; then
        codesign --force --sign - "$OUT_DIR/libnvmtl_translate.dylib"
    fi
    verify_abi "$OUT_DIR/libnvmtl_translate.dylib"
    sha=$(shasum -a 256 "$OUT_DIR/libnvmtl_translate.dylib" | awk '{print $1}')
    echo "built: $OUT_DIR/libnvmtl_translate.dylib"
    echo "sha256: $sha"
    echo "$sha  libnvmtl_translate.dylib" > "$OUT_DIR/SHA256SUMS"
    echo "PASS build"
fi