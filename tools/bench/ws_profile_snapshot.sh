#!/bin/bash
# SPDX-License-Identifier: MIT
#
# ws_profile_snapshot.sh — read-only WindowServer profiling / A-B snapshot helper.
#
# Modes:
#   --dry-run            Offline only. Prints the exact commands and captured fields without
#                        invoking any external command (no sysctl, top, ps, sample, date, etc.).
#   (default, live)      Read-only snapshot: debug.phx*/debug.nvaccel* sysctl values, a one-shot
#                        `top` CPU sample and the WindowServer `ps` row. Never writes system
#                        state, never allocates a GPU workload, never changes boot-args/NVRAM.
#
# Options:
#   --duration <sec>     Top/sample observation duration in seconds (positive integer, default 5).
#   --with-sample        Also run `sample WindowServer <duration>`; live mode requires root
#                        (EUID 0). The sample is read-only and is emitted to stdout.
#   --help               Print this help.
#
# Safety:
#   The live mode is strictly observational. It does not load kexts, touch bundles/conf files,
#   call kmutil, mutate NVRAM or submit GPU work. Use it for baseline vs candidate A/B runs
#   (e.g. NVMTL_RP_LIGHT=1) with the same desktop workload.

set -euo pipefail

DRY_RUN=0
WITH_SAMPLE=0
DURATION=5

usage() {
    printf '%s\n' \
        'Usage: ws_profile_snapshot.sh [--dry-run] [--duration <sec>] [--with-sample] [--help]' \
        '' \
        'Read-only WindowServer profiling / A-B snapshot helper.' \
        '  --dry-run          Offline: print planned commands, execute nothing.' \
        '  --duration <sec>   Positive integer observation window (default 5).' \
        '  --with-sample      Also run `sample WindowServer <sec>` (live root only).' \
        '  --help             Show this help.'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run) DRY_RUN=1; shift ;;
        --with-sample) WITH_SAMPLE=1; shift ;;
        --duration)
            if [[ $# -lt 2 ]]; then
                echo "ws_profile_snapshot: --duration requires a value" >&2
                exit 2
            fi
            DURATION="$2"; shift 2 ;;
        --duration=*)
            DURATION="${1#--duration=}"; shift ;;
        --help|-h) usage; exit 0 ;;
        *)
            echo "ws_profile_snapshot: unknown argument: $1" >&2
            exit 2 ;;
    esac
done

if [[ ! "$DURATION" =~ ^[1-9][0-9]*$ ]]; then
    echo "ws_profile_snapshot: --duration must be a positive integer (got '$DURATION')" >&2
    exit 2
fi

emit_plan() {
    echo "# ws_profile_snapshot dry-run (offline; no external command executed)"
    echo "# duration=${DURATION}s with_sample=${WITH_SAMPLE}"
    echo "date -u '+%Y-%m-%dT%H:%M:%SZ'   # snapshot timestamp"
    echo "sysctl -a 2>/dev/null | grep -E '^(debug\\.phx|debug\\.nvaccel|debug\\.phxfb)'"
    echo "top -l 2 -s ${DURATION} -o cpu -n 15"
    echo "ps -axo pid,ppid,pcpu,time,comm | grep -i '[W]indowServer'"
    if [[ "$WITH_SAMPLE" -eq 1 ]]; then
        echo "sample WindowServer ${DURATION}   # root: read-only stack sample of WindowServer"
    else
        echo "# optional: sample WindowServer ${DURATION}   # pass --with-sample as root to include"
    fi
    echo "# Compare baseline vs candidate: kernel/user time from ps/top, WindowServer CPU share,"
    echo "# debug.phx* counters, and sample leaf frames (IOConnectCallMethod, ioctl, fences)."
}

if [[ "$DRY_RUN" -eq 1 ]]; then
    emit_plan
    exit 0
fi

if [[ "$WITH_SAMPLE" -eq 1 && "${EUID:-1}" -ne 0 ]]; then
    echo "ws_profile_snapshot: --with-sample requires root (EUID 0)" >&2
    exit 1
fi

echo "=== ws_profile_snapshot $(date -u '+%Y-%m-%dT%H:%M:%SZ') duration=${DURATION}s ==="
echo "--- sysctl debug.phx / debug.nvaccel ---"
sysctl -a 2>/dev/null | grep -E '^(debug\.phx|debug\.nvaccel|debug\.phxfb)' || true
echo "--- top (2 samples, ${DURATION}s sample interval, sorted by CPU) ---"
top -l 2 -s "$DURATION" -o cpu -n 15
echo "--- ps WindowServer ---"
ps -axo pid,ppid,pcpu,time,comm | grep -i '[W]indowServer' || true
if [[ "$WITH_SAMPLE" -eq 1 ]]; then
    echo "--- sample WindowServer ${DURATION}s ---"
    sample WindowServer "$DURATION"
fi
