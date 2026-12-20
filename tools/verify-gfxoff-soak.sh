#!/bin/bash
# SPDX-License-Identifier: MIT
# tools/verify-gfxoff-soak.sh — Standalone live GFXOFF + SDMA0 soak verification script (Item #123).
#
# DO NOT RUN --live WITHOUT EXPLICIT OWNER APPROVAL!
# Default mode is --dry-run (100% offline: zero sysctl writes, zero MMIO, zero GPU submissions).
#
# What --live checks:
#   1. Pre-flight: PhxBringup build 36, WindowServer PID present, 5 Phx fault counters == 0
#      (compared by delta as well), SDMA0 unhalted (debug.phx_gfxoff_sdma_ok == 1 or optional
#      --unhalt-sdma via debug.phx_gfxoff_sdma_unhalt=1 on Wave 3 no-phxdebug boot), and
#      safe CPPC EPP (>= 96; default warns if != 128/160).
#   2. Baseline OFF phase (--baseline-sec, default 20s): records power/temp/gfxclk/busy.
#   3. Idle ON phase (--idle-sec, default 60s): arms debug.phx_gfxoff_ms and debug.phx_gfxoff=1,
#      records GFXOFF entries/wakes/state residency %, power/temp/gfxclk delta vs baseline.
#   4. Optional interleaved mixed workload phase (--with-mix, --mix-sec default 60s):
#      alternates idle residency with Wave32 Metal compute (NVMTL_COMPUTE_WAVE_SIZE=32,
#      RADV_PERFTEST=cswave32) and VCN decode probe bursts.
#   5. Automatic fail-fast: ANY fault counter increment, gfxoff_errors increment,
#      WindowServer PID change, or SIGINT/SIGTERM immediately runs `sysctl -w debug.phx_gfxoff=0`,
#      writes summary.json with pass=false and abort_reason, and exits non-zero.
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DRY_RUN=1
BASELINE_SEC=20
IDLE_SEC=60
MIX_SEC=60
IDLE_MS=500
SAMPLE_SEC=2
WITH_MIX=0
UNHALT_SDMA=0
OUT_DIR=""

SYSCTL_BIN="${PHX_VERIFY_SYSCTL_BIN:-sysctl}"
PGREP_BIN="${PHX_VERIFY_PGREP_BIN:-pgrep}"
IOREG_BIN="${PHX_VERIFY_IOREG_BIN:-ioreg}"
SLEEP_BIN="${PHX_VERIFY_SLEEP_BIN:-sleep}"
PYTHON_BIN="${PHX_VERIFY_PYTHON_BIN:-python3}"
METAL_BIN="${PHX_VERIFY_METAL_BIN:-$ROOT/build/ai/phx_mtl_audit}"
VCN_SCRIPT="${PHX_VERIFY_VCN_SCRIPT:-$ROOT/tools/vcn/vcn_media_e2e.sh}"
KILL_SWITCH="${PHX_VERIFY_KILL_SWITCH:-/Users/Shared/gpu/phxgfxoff-off}"
PENDING_MARK="${PHX_VERIFY_PENDING_MARK:-/var/db/phxgfxoff.pending}"

FAULT_COUNTERS="debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults"

usage() {
    cat <<'EOF'
Usage: tools/verify-gfxoff-soak.sh [--dry-run | --live] [options]

  --dry-run               Offline validation only; zero live calls (default)
  --live                  Run soak on live hardware (requires root + owner approval)
  --baseline-sec <sec>    GFXOFF-OFF baseline window in seconds (default 20)
  --idle-sec <sec>        GFXOFF-ON idle residency window in seconds (default 60)
  --mix-sec <sec>         Mixed desktop + VCN + Metal compute window (default 60)
  --idle-ms <ms>          debug.phx_gfxoff_ms threshold (default 500)
  --sample-sec <sec>      Telemetry poll interval in seconds (default 2)
  --with-mix              Enable interleaved VCN + Wave32 Metal compute phase
  --unhalt-sdma           Trigger in-kernel debug.phx_gfxoff_sdma_unhalt=1 if SDMA0 halted
  --out-dir <dir>         Output directory for samples.csv and summary.json
                          (default: build/verify-gfxoff-soak-<UTC-stamp>)
  -h, --help              Show this help
EOF
}

die_usage() { echo "ERROR: $*" >&2; usage >&2; exit 2; }
die_preflight() { echo "PREFLIGHT FAIL: $*" >&2; exit 1; }
log() { printf 'verify-gfxoff-soak: %s\n' "$*"; }

is_nonneg_int() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
    esac
    return 0
}

is_pos_int() {
    is_nonneg_int "$1" && [ "$1" -gt 0 ]
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY_RUN=1; shift ;;
        --live) DRY_RUN=0; shift ;;
        --baseline-sec) [ $# -ge 2 ] || die_usage "--baseline-sec needs a value"; BASELINE_SEC="$2"; shift 2 ;;
        --baseline-sec=*) BASELINE_SEC="${1#--baseline-sec=}"; shift ;;
        --idle-sec) [ $# -ge 2 ] || die_usage "--idle-sec needs a value"; IDLE_SEC="$2"; shift 2 ;;
        --idle-sec=*) IDLE_SEC="${1#--idle-sec=}"; shift ;;
        --mix-sec) [ $# -ge 2 ] || die_usage "--mix-sec needs a value"; MIX_SEC="$2"; shift 2 ;;
        --mix-sec=*) MIX_SEC="${1#--mix-sec=}"; shift ;;
        --idle-ms) [ $# -ge 2 ] || die_usage "--idle-ms needs a value"; IDLE_MS="$2"; shift 2 ;;
        --idle-ms=*) IDLE_MS="${1#--idle-ms=}"; shift ;;
        --sample-sec) [ $# -ge 2 ] || die_usage "--sample-sec needs a value"; SAMPLE_SEC="$2"; shift 2 ;;
        --sample-sec=*) SAMPLE_SEC="${1#--sample-sec=}"; shift ;;
        --with-mix) WITH_MIX=1; shift ;;
        --unhalt-sdma) UNHALT_SDMA=1; shift ;;
        --out-dir) [ $# -ge 2 ] || die_usage "--out-dir needs a value"; OUT_DIR="$2"; shift 2 ;;
        --out-dir=*) OUT_DIR="${1#--out-dir=}"; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die_usage "unknown argument: $1" ;;
    esac
done

is_nonneg_int "$BASELINE_SEC" || die_usage "--baseline-sec must be >= 0"
is_pos_int "$IDLE_SEC" || die_usage "--idle-sec must be > 0"
is_nonneg_int "$MIX_SEC" || die_usage "--mix-sec must be >= 0"
is_nonneg_int "$IDLE_MS" || die_usage "--idle-ms must be >= 0"
is_pos_int "$SAMPLE_SEC" || die_usage "--sample-sec must be > 0"

if [ "$DRY_RUN" = "1" ]; then
    echo "verify-gfxoff-soak: DRY-RUN (offline; zero sysctl/GPU/MMIO calls)"
    echo "  baseline_s=$BASELINE_SEC idle_s=$IDLE_SEC mix_s=$MIX_SEC idle_ms=$IDLE_MS sample_s=$SAMPLE_SEC with_mix=$WITH_MIX unhalt_sdma=$UNHALT_SDMA"
    echo "  guards: kill_switch=$KILL_SWITCH pending_mark=$PENDING_MARK"
    echo "  preflight: PhxBringup build 36, WindowServer PID, 5 fault counters == 0, SDMA0 unhalted"
    if [ "$WITH_MIX" = "1" ]; then
        echo "  mix: Wave32 Metal compute (NVMTL_COMPUTE_WAVE_SIZE=32, RADV_PERFTEST=cswave32) + VCN decode"
    fi
    echo "  fail_fast: fault delta > 0, gfxoff_errors delta > 0, WindowServer PID change, SIGINT/SIGTERM -> sysctl -w debug.phx_gfxoff=0"
    echo "verify-gfxoff-soak: dry-run OK"
    exit 0
fi

have_cmd() {
    if [ "${1#/}" != "$1" ]; then
        [ -x "$1" ]
    else
        command -v "$1" >/dev/null 2>&1
    fi
}

sget() {
    "$SYSCTL_BIN" -n "$1" 2>/dev/null | head -n1 | tr -d '[:space:]'
}

sset() {
    "$SYSCTL_BIN" -w "$1=$2" >/dev/null 2>&1
}

ws_pid() {
    "$PGREP_BIN" -x WindowServer 2>/dev/null | head -n1 | tr -d '[:space:]'
}

# ---- Guards & preflight ----
if [ -e "$KILL_SWITCH" ]; then
    die_preflight "kill switch present: $KILL_SWITCH"
fi
if [ -e "$PENDING_MARK" ]; then
    die_preflight "pending boot-loop marker present: $PENDING_MARK (inspect before clearing)"
fi
for tool in "$SYSCTL_BIN" "$PGREP_BIN" "$IOREG_BIN" "$PYTHON_BIN"; do
    have_cmd "$tool" || die_preflight "missing required command: $tool"
done

bringup_ioreg="$("$IOREG_BIN" -r -w0 -c PhxBringup 2>/dev/null)"
if ! printf '%s\n' "$bringup_ioreg" | grep -Eq '"phx-build" = 36([^0-9]|$)'; then
    die_preflight "PhxBringup build 36 not found in ioreg"
fi

WS_BASE="$(ws_pid)"
is_pos_int "$WS_BASE" || die_preflight "WindowServer PID not found"

for c in $FAULT_COUNTERS; do
    v="$(sget "$c")"
    [ "$v" = "0" ] || die_preflight "$c='${v:-missing}' (must be 0)"
done

BASE_GF_ERR="$(sget debug.phx_gfxoff_errors)"; BASE_GF_ERR="${BASE_GF_ERR:-0}"
[ "$BASE_GF_ERR" = "0" ] || die_preflight "debug.phx_gfxoff_errors=$BASE_GF_ERR (must be 0)"

EPP_VAL="$(sget debug.phx_cppc_epp)"
if [ -n "$EPP_VAL" ]; then
    if ! is_nonneg_int "$EPP_VAL" || [ "$EPP_VAL" -lt 96 ] || [ "$EPP_VAL" -gt 255 ]; then
        die_preflight "debug.phx_cppc_epp=$EPP_VAL (unsafe: must be in [96, 255]; <96 such as 64 trips throttler)"
    fi
fi
STAPM_CUR_W="$(sget debug.phx_pm_stapm_cur_mw)"
if [ -n "$STAPM_CUR_W" ] && is_nonneg_int "$STAPM_CUR_W" && [ "$STAPM_CUR_W" -gt 0 ] && [ "$STAPM_CUR_W" -lt 25 ]; then
    die_preflight "debug.phx_pm_stapm_cur_mw=${STAPM_CUR_W}W (< 25W; EC STAPM cliff active)"
fi

if [ "$WITH_MIX" = "1" ]; then
    have_cmd "$METAL_BIN" || die_preflight "--with-mix requires executable $METAL_BIN"
    have_cmd "$VCN_SCRIPT" || die_preflight "--with-mix requires executable $VCN_SCRIPT"
fi

if [ -z "$OUT_DIR" ]; then
    OUT_DIR="$ROOT/build/verify-gfxoff-soak-$(date -u '+%Y%m%d-%H%M%SZ')"
fi
mkdir -p "$OUT_DIR" || die_preflight "cannot create $OUT_DIR"
CSV_OUT="$OUT_DIR/samples.csv"
JSON_OUT="$OUT_DIR/summary.json"
MIX_LOG="$OUT_DIR/mix.log"

printf 'timestamp,phase,elapsed_s,gfxoff_state,gfxoff_entries,gfxoff_wakes,gfxoff_errors,gfxoff_reason,sdma_ok,socket_mw,apu_mw,gfxclk_mhz,busy_pct,gfx_temp_cc,zc_flips,ws_pid,pm_errors,hang_kills,soft_resets,uma_faults,zc_faults\n' > "$CSV_OUT"

ARMED=0
ABORT_REASON=""
FINALIZED=0
BASE_ENTRIES="$(sget debug.phx_gfxoff_entries)"; BASE_ENTRIES="${BASE_ENTRIES:-0}"
BASE_WAKES="$(sget debug.phx_gfxoff_wakes)"; BASE_WAKES="${BASE_WAKES:-0}"
START_EPOCH="$(date +%s)"

finalize() {
    local rc="${1:-0}"
    [ "$FINALIZED" = "1" ] && return 0
    FINALIZED=1
    if [ "$ARMED" = "1" ]; then
        sset debug.phx_gfxoff 0 || true
        ARMED=0
    fi
    if [ -f "$CSV_OUT" ]; then
        V_ABORT="$ABORT_REASON" V_RC="$rc" V_WS="$WS_BASE" \
        V_BASE_ENT="$BASE_ENTRIES" V_BASE_WAK="$BASE_WAKES" \
        "$PYTHON_BIN" - "$CSV_OUT" "$JSON_OUT" <<'PY'
import csv, json, os, sys
csv_p, json_p = sys.argv[1], sys.argv[2]
with open(csv_p, newline="") as f:
    rows = list(csv.DictReader(f))
def vals(phase, key):
    out = []
    for r in rows:
        if phase and r.get("phase") != phase:
            continue
        v = (r.get(key) or "").strip()
        try:
            out.append(float(v))
        except ValueError:
            pass
    return out
def avg(xs):
    return round(sum(xs) / len(xs), 2) if xs else None
off_sock = avg(vals("baseline_off", "socket_mw"))
on_sock = avg(vals("idle_on", "socket_mw"))
off_apu = avg(vals("baseline_off", "apu_mw"))
on_apu = avg(vals("idle_on", "apu_mw"))
off_temp = avg(vals("baseline_off", "gfx_temp_cc"))
on_temp = avg(vals("idle_on", "gfx_temp_cc"))
idle_rows = [r for r in rows if r.get("phase") == "idle_on"]
allowed_idle = sum(1 for r in idle_rows if r.get("gfxoff_state") == "2")
residency_pct = round(100.0 * allowed_idle / len(idle_rows), 2) if idle_rows else 0.0
ents = vals(None, "gfxoff_entries")
waks = vals(None, "gfxoff_wakes")
base_ent = int(os.environ.get("V_BASE_ENT", "0") or 0)
base_wak = int(os.environ.get("V_BASE_WAK", "0") or 0)
ws_ok = bool(rows) and all(r.get("ws_pid") == os.environ.get("V_WS") for r in rows)
fault_cols = ("pm_errors", "hang_kills", "soft_resets", "uma_faults", "zc_faults")
faults_zero = all(all(v == 0 for v in vals(None, c)) for c in fault_cols) and bool(rows)
abort = os.environ.get("V_ABORT", "")
rc = int(os.environ.get("V_RC", "1"))
summary = {
    "tool": "verify-gfxoff-soak",
    "pass": rc == 0 and not abort and ws_ok and faults_zero and (ents[-1] - base_ent > 0 if ents else False),
    "abort_reason": abort or None,
    "samples_total": len(rows),
    "idle_residency_pct": residency_pct,
    "entries_delta": int(ents[-1] - base_ent) if ents else 0,
    "wakes_delta": int(waks[-1] - base_wak) if waks else 0,
    "windowserver_pid_stable": ws_ok,
    "faults_zero": faults_zero,
    "baseline_off_avg": {"socket_mw": off_sock, "apu_mw": off_apu, "gfx_temp_cc": off_temp},
    "idle_on_avg": {"socket_mw": on_sock, "apu_mw": on_apu, "gfx_temp_cc": on_temp},
    "delta_idle_minus_off": {
        "socket_mw": round(on_sock - off_sock, 2) if (on_sock is not None and off_sock is not None) else None,
        "apu_mw": round(on_apu - off_apu, 2) if (on_apu is not None and off_apu is not None) else None,
        "gfx_temp_cc": round(on_temp - off_temp, 2) if (on_temp is not None and off_temp is not None) else None,
    },
}
with open(json_p, "w") as f:
    json.dump(summary, f, indent=2)
    f.write("\n")
PY
    fi
    if [ -n "$ABORT_REASON" ]; then
        echo "verify-gfxoff-soak: ABORTED: $ABORT_REASON (debug.phx_gfxoff forced to 0)" >&2
    fi
}

trap 'ABORT_REASON="${ABORT_REASON:-signal}"; finalize 130; exit 130' INT TERM
trap 'finalize $?' EXIT

abort_now() {
    ABORT_REASON="$1"
    finalize 1
    exit 1
}

sample_once() {
    local phase="$1"
    if [ -e "$KILL_SWITCH" ]; then
        abort_now "kill switch appeared: $KILL_SWITCH"
    fi
    local ts elapsed st ent wak err rsn sdma sock apu clk busy temp zc ws
    local fe_pm fe_hk fe_sr fe_uma fe_zc
    ts="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
    elapsed=$(( $(date +%s) - START_EPOCH ))
    st="$(sget debug.phx_gfxoff_state)"
    ent="$(sget debug.phx_gfxoff_entries)"
    wak="$(sget debug.phx_gfxoff_wakes)"
    err="$(sget debug.phx_gfxoff_errors)"
    rsn="$(sget debug.phx_gfxoff_reason)"
    sdma="$(sget debug.phx_gfxoff_sdma_ok)"
    sock="$(sget debug.phx_pm_socket_mw)"
    apu="$(sget debug.phx_pm_apu_mw)"
    clk="$(sget debug.phx_pm_gfxclk)"
    busy="$(sget debug.phx_pm_busy)"
    temp="$(sget debug.phx_pm_gfx_temp)"
    zc="$(sget debug.phxfb_zc_flips)"
    ws="$(ws_pid)"
    fe_pm="$(sget debug.phx_pm_errors)"; fe_pm="${fe_pm:-0}"
    fe_hk="$(sget debug.phx_hang_kills)"; fe_hk="${fe_hk:-0}"
    fe_sr="$(sget debug.phx_soft_resets)"; fe_sr="${fe_sr:-0}"
    fe_uma="$(sget debug.phx_uma_vram_faults)"; fe_uma="${fe_uma:-0}"
    fe_zc="$(sget debug.phxfb_zc_faults)"; fe_zc="${fe_zc:-0}"

    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$ts" "$phase" "$elapsed" "$st" "$ent" "$wak" "$err" "$rsn" "$sdma" \
        "$sock" "$apu" "$clk" "$busy" "$temp" "$zc" "$ws" \
        "$fe_pm" "$fe_hk" "$fe_sr" "$fe_uma" "$fe_zc" >> "$CSV_OUT"

    [ "$ws" = "$WS_BASE" ] || abort_now "WindowServer PID changed $WS_BASE -> $ws"
    [ "$fe_pm" = "0" ] || abort_now "debug.phx_pm_errors=$fe_pm"
    [ "$fe_hk" = "0" ] || abort_now "debug.phx_hang_kills=$fe_hk"
    [ "$fe_sr" = "0" ] || abort_now "debug.phx_soft_resets=$fe_sr"
    [ "$fe_uma" = "0" ] || abort_now "debug.phx_uma_vram_faults=$fe_uma"
    [ "$fe_zc" = "0" ] || abort_now "debug.phxfb_zc_faults=$fe_zc"
    [ "${err:-0}" = "0" ] || abort_now "debug.phx_gfxoff_errors=$err (reason=$rsn)"
}

run_phase() {
    local phase="$1" dur="$2"
    [ "$dur" -gt 0 ] || return 0
    log "phase=$phase duration=${dur}s"
    local rem="$dur"
    while [ "$rem" -gt 0 ]; do
        sample_once "$phase"
        local step="$SAMPLE_SEC"
        [ "$rem" -lt "$step" ] && step="$rem"
        "$SLEEP_BIN" "$step"
        rem=$((rem - step))
    done
    sample_once "$phase"
}

# ---- Phase 1: Baseline OFF ----
sset debug.phx_gfxoff 0 || true
run_phase "baseline_off" "$BASELINE_SEC"

# ---- Optional in-kernel SDMA0 unhalt ----
SDMA_NOW="$(sget debug.phx_gfxoff_sdma_ok)"
if [ "$SDMA_NOW" != "1" ]; then
    if [ "$UNHALT_SDMA" = "1" ] && [ -n "$(sget debug.phx_gfxoff_sdma_unhalt)" ]; then
        log "requesting in-kernel SDMA0 unhalt via debug.phx_gfxoff_sdma_unhalt=1"
        sset debug.phx_gfxoff_sdma_unhalt 1 || abort_now "failed writing debug.phx_gfxoff_sdma_unhalt=1"
        w=0
        while [ "$w" -lt 5 ]; do
            [ "$(sget debug.phx_gfxoff_sdma_ok)" = "1" ] && break
            "$SLEEP_BIN" 1
            w=$((w + 1))
        done
        [ "$(sget debug.phx_gfxoff_sdma_ok)" = "1" ] || abort_now "in-kernel SDMA0 unhalt did not verify"
    else
        abort_now "SDMA0 not verified unhalted (debug.phx_gfxoff_sdma_ok=${SDMA_NOW:-missing}); pass --unhalt-sdma or boot with --sdma"
    fi
fi

# ---- Phase 2: Idle ON ----
sset debug.phx_gfxoff_ms "$IDLE_MS" || abort_now "failed setting debug.phx_gfxoff_ms=$IDLE_MS"
sset debug.phx_gfxoff 1 || abort_now "failed setting debug.phx_gfxoff=1"
ARMED=1
run_phase "idle_on" "$IDLE_SEC"

# ---- Phase 3: Optional interleaved mixed workload ----
if [ "$WITH_MIX" = "1" ] && [ "$MIX_SEC" -gt 0 ]; then
    log "phase=mix_on duration=${MIX_SEC}s (Wave32 Metal + VCN + idle interleaving)"
    rem="$MIX_SEC"
    iter=0
    while [ "$rem" -gt 0 ]; do
        iter=$((iter + 1))
        if [ $((iter % 2)) -eq 1 ]; then
            NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 "$METAL_BIN" >> "$MIX_LOG" 2>&1 || true
        else
            "$VCN_SCRIPT" >> "$MIX_LOG" 2>&1 || true
        fi
        sample_once "mix_on"
        step="$SAMPLE_SEC"
        [ "$rem" -lt "$step" ] && step="$rem"
        "$SLEEP_BIN" "$step"
        rem=$((rem - step))
    done
    sample_once "mix_on"
fi

# ---- Restore OFF ----
sset debug.phx_gfxoff 0 || true
ARMED=0
finalize 0
log "PASS (out=$OUT_DIR)"
exit 0
