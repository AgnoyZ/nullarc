#!/bin/sh
# pass-matrix.sh - measure exactly which NIR lowering steps ACO needs before it will compile a compute shader.
#
# docs/AIR-TO-NIR-FEASIBILITY.md §7.2 names the Phase 0 risk as "ACO expects NIR lowered to the driver ABI; if a
# hand-built NIR shader cannot be compiled without RADV's compute lowering, that is a stop signal ... Record the
# exact missing lowering steps."
#
# This script records them. It runs air_nir_poc once per configuration, in a subshell, and prints one line per
# configuration: PASS (ACO compiled, s_endpgm present) or the failure ACO reported. ACO aborts on an unhandled
# intrinsic and asserts on malformed NIR, so a non-zero exit IS the measurement - it is not a harness bug.
#
# Usage:  MESA_DIR=... MESA_BUILD=... ./pass-matrix.sh [path/to/air_nir_poc]
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -u

here=$(cd "$(dirname "$0")" && pwd)
BIN=${1:-$here/air_nir_poc}

if [ ! -x "$BIN" ]; then
    echo "pass-matrix.sh: $BIN not built; run ./build.sh first" >&2
    exit 2
fi

run() {
    label=$1
    shift
    # 2>&1: ACO writes its diagnostics to stderr; we want the first line of them.
    out=$("$BIN" "$@" 2>&1)
    status=$?
    if [ $status -eq 0 ]; then
        isa=$(printf '%s\n' "$out" | sed -n 's/^G2 real_instructions=\([0-9]*\).*/\1/p')
        rsrc1=$(printf '%s\n' "$out" | sed -n 's/^G2 RSRC1=\(0x[0-9A-F]*\).*/\1/p')
        printf '%-46s PASS  isa_dw=%-3s rsrc1=%s\n' "$label" "${isa:-?}" "${rsrc1:-?}"
    else
        # The useful line is ACO's own diagnostic, not the 60-line assertion backtrace. ACO prints
        # "ACO ERROR:" then the file:line then the message, so take the first non-empty line after it.
        why=$(printf '%s\n' "$out" | awk '
            /ACO ERROR/ { hit=1; n=0; next }
            hit && NF { n++; if (n == 2) { print; exit } }
            /Assertion failed/ { print; exit }
        ' | sed 's/^[[:space:]]*//' | cut -c1-110)
        if [ -z "$why" ]; then
            # A release Mesa turns assert() into nothing and unreachable into UB, so the same unhandled
            # case can die as a signal instead of printing. Name the signal: it is still a refusal.
            case $status in
                134) why="SIGABRT (ACO assert / unreachable)" ;;
                139) why="SIGSEGV (ACO __builtin_unreachable in NDEBUG)" ;;
                *)   why="exit $status" ;;
            esac
        fi
        printf '%-46s FAIL  %s\n' "$label" "$why"
    fi
}

echo "== full pipeline (the Phase 0 result) =="
run "all passes"
run "all passes (--split-pack)" --split-pack

# The two "all passes" rows above are the Phase 0 exit gate. Everything below them is measurement, and is
# EXPECTED to fail: that is the point. So the script's own exit status depends only on those two rows, which
# makes `make stage3-air-nir-poc` a real gate rather than a report that always succeeds.
if ! "$BIN" >/dev/null 2>&1; then
    echo
    echo "pass-matrix.sh: the full pipeline FAILED; see the 'all passes' row above" >&2
    exit 1
fi
if ! "$BIN" --split-pack >/dev/null 2>&1; then
    echo
    echo "pass-matrix.sh: the full pipeline FAILED with --split-pack; see the row above" >&2
    exit 1
fi

echo
echo "== one pass omitted at a time =="
for pass in sysval args global int64 cleanup pack const; do
    run "omit $pass" "--omit=$pass"
done

echo
echo "== stop after each stage (how far ACO gets with a prefix) =="
for stage in built sysval args global int64 cleanup pack const; do
    run "stop after $stage" "--upto=$stage"
done

echo
echo "== the same, with the split pack form RADV's SPIR-V path emits =="
for stage in built sysval args global int64 cleanup const; do
    run "split-pack, stop after $stage" --split-pack "--upto=$stage"
done
run "split-pack, omit cleanup" --split-pack "--omit=cleanup"
run "split-pack, cleanup = DCE+shrink" --split-pack "--cleanup-min"
run "pack_64_2x32, cleanup = DCE+shrink" --cleanup-min
